// SPDX-License-Identifier: GPL-2.0-only
/* Portable ARM64 battery test view. Uses existing sysfs and FUSE only. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fuse.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "batsoh_model.h"

#define WORK "/dev/.batsoh-serve"
#define PAGE 16384
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define SYSFS_TYPE 0x62656572
enum index_id { SOH, FCC, QMAX, RM, LOG, BCC, CYCLE_OP, AGING,
                COUNTER, FULL, EVENT, PS_SOH, CYCLE_PS, FILES };
static const char *const names[FILES] = {
    "battery_soh", "battery_fcc", "battery_qmax", "battery_rm",
    "battery_log_content", "bcc_parms", "battery_cc", "aging_ffc_data",
    "charge_counter", "charge_full", "uevent", "soh", "cycle_count"
};
static const char *const op_dirs[] = {
    "/sys/devices/virtual/oplus_chg/battery", "/sys/class/oplus_chg/battery"
};
static const char *const ps_dirs[] = {
    "/sys/class/power_supply/battery", "/sys/class/power_supply/Battery",
    "/sys/class/power_supply/BAT0"
};
static const char *ps, *op;
static unsigned int percent, design, event_keys;
static bool use_cycles, cycle_log;
static unsigned int cycles;
static struct bsm_columns columns;
static int capacity_fd = -1;
static int page_size;
static int active, groups;
struct endpoint {
    char path[PATH_MAX], context[160];
    struct stat st;
    int origin, group;
    bool enabled, mounted;
};
struct channel {
    int fd;
    char dir[128], source[80], context[160];
    bool mounted;
};
static struct endpoint files[FILES];
static struct channel channels[FILES];
static bool fixture;
static volatile sig_atomic_t stop;

static int group_for(int id) { return files[id].group; }
static bool control(int id) { return id == EVENT || id == BCC || id == AGING; }
static void stopping(int sig) { (void)sig; stop = 1; }
static int fail(const char *where) {
    fprintf(stderr, "batsoh: %s: %s\n", where, strerror(errno));
    return -1;
}

static int64_t clock_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int label(const char *name, char *dst, size_t size) {
    ssize_t n = getxattr(name, "security.selinux", dst, size - 1);
    if (n <= 0) return -1;
    dst[n] = 0;
    if (strncmp(dst, "u:object_r:", 11) || strpbrk(dst, ", \n")) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int check_file(int fd, const struct stat *expected) {
    struct stat st;
    if (fstat(fd, &st)) return -1;
    if (st.st_dev != expected->st_dev || st.st_ino != expected->st_ino) {
        errno = ESTALE;
        return -1;
    }
    return 0;
}

/* The FD is opened before any mounts. No client-supplied path is ever opened. */
static int reopen_origin(int fd, int flags) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    return open(path, flags | O_CLOEXEC);
}

static int read_text(int fd, char *buf, size_t size) {
    ssize_t n = read(fd, buf, size);
    if (n < 0) return -1;
    if (!n || (size_t)n == size) { errno = EOVERFLOW; return -1; }
    buf[n] = 0;
    return (int)n;
}

static int original(int fd, char *buf, size_t cap) {
    int f = reopen_origin(fd, O_RDONLY);
    if (f < 0) return -1;
    int n = read_text(f, buf, cap);
    int saved = errno;
    close(f);
    errno = saved;
    return n;
}

static void chomp(char *s) {
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) s[--n] = 0;
}
static int uint_fd(int fd, unsigned *res) {
    char text[48];
    if (original(fd, text, sizeof(text)) < 0) return -1;
    chomp(text);
    if (bsm_number(text, res)) { errno = EINVAL; return -1; }
    return 0;
}

static int read_from(const char *dir, const char *name, char *buf, size_t cap) {
    if (!dir) { errno = ENOENT; return -1; }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd < 0) return -1;
    int ret = read_text(fd, buf, cap);
    int saved = errno;
    close(fd);
    errno = saved;
    if (ret > 0) chomp(buf);
    return ret;
}

static int uint_from(const char *dir, const char *name, unsigned *out) {
    char text[64];
    if (read_from(dir, name, text, sizeof(text)) < 0) return -1;
    if (bsm_number(text, out)) { errno = EINVAL; return -1; }
    return 0;
}

static int find_inputs(void) {
    char text[64];
    for (unsigned j = 0; j < ARRAY_SIZE(ps_dirs); ++j) {
        if (read_from(ps_dirs[j], "capacity", text, sizeof(text)) >= 0) {
            ps = ps_dirs[j];
            break;
        }
    }
    for (unsigned j = 0; j < ARRAY_SIZE(op_dirs); ++j) {
        if (!access(op_dirs[j], F_OK)) { op = op_dirs[j]; break; }
    }
    if (!percent && use_cycles) {
        if (!op && !ps) { errno = ENODEV; return fail("battery"); }
        return 0;
    }
    if (!ps) { errno = ENODEV; return fail("battery capacity"); }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/capacity", ps);
    capacity_fd = open(path, O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    unsigned soc;
    if (capacity_fd < 0 || uint_fd(capacity_fd, &soc) || soc > 100) {
        errno = EINVAL;
        return fail("battery capacity");
    }
    unsigned mah = 0, uah = 0;
    bool has_op = !uint_from(op, "design_capacity", &mah) && mah >= 100 && mah <= 100000;
    bool has_ps = !uint_from(ps, "charge_full_design", &uah) && uah >= 100000 && uah <= 100000000;
    if (!has_op && !has_ps) { errno = EINVAL; return fail("design_capacity or charge_full_design"); }
    if (has_op && has_ps && mah != uah / 1000)
        fprintf(stderr, "design_capacity=%u mAh, charge_full_design=%u uAh; using power_supply\n", mah, uah);
    design = has_ps ? uah / 1000 : mah;
    fprintf(stderr, "power_supply=%s design=%u mAh capacity=%u%%\n", ps, design, soc);
    return 0;
}

/* Render one complete snapshot so the model and both compound files use
 * the same SOC. A failed acquisition is never published as a partial row. */
struct frame {
    char text[FILES][PAGE];
    int size[FILES];
};
static struct frame frames[2];
static int current;
static int actual_cycles(unsigned *ref) {
    int id = files[CYCLE_OP].enabled ? CYCLE_OP : CYCLE_PS;
    return files[id].enabled ? uint_fd(files[id].origin, ref) : -1;
}

static int render(int id, const struct bsm_values *v, char *dst, bool probe) {
    char raw[PAGE];
    unsigned value = 0;
    switch (id) {
    case SOH: case PS_SOH: value = v->pct; break;
    case FCC: value = v->fcc; break;
    case QMAX: value = v->qmax; break;
    case RM: value = v->rm; break;
    case COUNTER: value = v->counter; break;
    case FULL: value = v->full; break;
    case CYCLE_OP: case CYCLE_PS: value = v->cycles; break;
    case AGING: {
        unsigned real;
        if (actual_cycles(&real) || original(files[AGING].origin, raw, PAGE) < 0)
            return -EINVAL;
        return bsm_cycle_column(raw, 9, 5, real, v->cycles, dst, PAGE);
    }
    case LOG: {
        if (original(files[LOG].origin, raw, PAGE) < 0) return -EIO;
        if (use_cycles && columns.cycle && (probe || cycle_log)) {
            unsigned real;
            char copy[PAGE];
            strcpy(copy, raw);
            int n = -EINVAL;
            if (!actual_cycles(&real) && (!probe || real != 0))
                n = bsm_cycle_column(copy, columns.count, columns.cycle,
                                     real, v->cycles, dst, PAGE);
            if (probe) cycle_log = n > 0;
            if (cycle_log) {
                if (!percent || n < 0) return n;
                strcpy(raw, dst);
            }
        }
        if (!percent) return -ENODATA;
        return bsm_csv(raw, v, &columns, 0, dst, PAGE);
    }
    case BCC: {
        unsigned raw_qmax;
        if (!files[QMAX].enabled || uint_fd(files[QMAX].origin, &raw_qmax) ||
            original(files[BCC].origin, raw, PAGE) < 0) return -EINVAL;
        return bsm_csv(raw, v, NULL, raw_qmax, dst, PAGE);
    }
    case EVENT: {
        if (original(files[EVENT].origin, raw, PAGE) < 0) return -EIO;
        unsigned keys = (files[COUNTER].enabled ? 1u : 0u) |
                        (files[FULL].enabled ? 2u : 0u) |
                        (files[PS_SOH].enabled ? 4u : 0u) |
                        (use_cycles ? 8u : 0u);
        return bsm_event_select(raw, v, dst, PAGE, probe ? keys : event_keys,
                                probe ? &event_keys : NULL);
    }
    default: return -EINVAL;
    }
    return snprintf(dst, PAGE, "%u\n", value);
}

static int feed(void) {
    if (fixture) return 0;
    struct frame *next = &frames[1-current];
    unsigned soc;
    struct bsm_values v = { .cycles = cycles };
    if (percent && (uint_fd(capacity_fd, &soc) || bsm_calc(design, percent, soc, &v))) {
        errno = ERANGE;
        return -1;
    }
    v.cycles = cycles;
    for (int id = 0; id < FILES; ++id) {
        if (!files[id].enabled) continue;
        int n = render(id, &v, next->text[id], false);
        if (n <= 0 || n >= page_size) {
            errno = n < 0 ? -n : EOVERFLOW;
            return fail(names[id]);
        }
        next->size[id] = n;
    }
    current = 1-current;
    return 0;
}

static int payload(int id, char *buf) {
    if (fixture) return snprintf(buf, PAGE, "test-%s\n", names[id]);
    const struct frame *last = &frames[current];
    int n = last->size[id];
    memcpy(buf, last->text[id], (size_t)n);
    return n;
}

static int forward_write(int id, uid_t uid, const void *data, size_t count) {
    if (!control(id) || !(files[id].st.st_mode & 0200) || (uid && uid != files[id].st.st_uid)) return -EACCES;
    if (count >= (size_t)page_size) return -E2BIG;
    int fd = reopen_origin(files[id].origin, O_WRONLY);
    if (fd < 0) return -errno;
    int result;
    if (check_file(fd, &files[id].st))
        result = -errno;
    else {
        ssize_t n = write(fd, data, count);
        result = n < 0 ? -errno : (int)n;
    }
    close(fd);
    return result;
}

static int reply(int fd, uint64_t unique, int err, const void *bytes, size_t len) {
    struct fuse_out_header h = { .unique = unique, .error = err,
                                 .len = (uint32_t)(sizeof(h) + len) };
    struct iovec v[] = { { &h, sizeof(h) }, { (void *)bytes, len } };
    ssize_t n = writev(fd, v, len ? 2 : 1);
    if (n == (ssize_t)h.len || (n < 0 && errno == ENOENT)) return 0;
    return -1;
}

static void attr(struct fuse_attr *a, int id) {
    if (id < 0) {
        a->ino = FUSE_ROOT_ID;
        a->mode = S_IFDIR | 0700;
        a->nlink = 2;
        return;
    }
    a->ino = (uint64_t)id + 2;
    a->mode = files[id].st.st_mode;
    a->nlink = 1;
    a->uid = files[id].st.st_uid;
    a->gid = files[id].st.st_gid;
    a->size = files[id].st.st_size;
    a->blksize = (uint32_t)page_size;
}

static int serve(int g) {
    static union { struct fuse_in_header hdr; char b[131072 + PAGE]; } in;
    int fd = channels[g].fd;
    ssize_t n = read(fd, in.b, sizeof(in.b));
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    if (n < (ssize_t)sizeof(in.hdr)) return -1;
    const struct fuse_in_header *h = &in.hdr;
    const char *body = in.b + sizeof(*h);
    const size_t size = n - sizeof(*h);
    int id = h->nodeid >= 2 && h->nodeid < FILES + 2 ? (int)h->nodeid - 2 : -1;
#define SEND(x) return reply(fd, h->unique, 0, &(x), sizeof(x))
#define ERROR(x) return reply(fd, h->unique, -(x), NULL, 0)
#define NEED(t) if (size < sizeof(struct t)) { ERROR(EINVAL); }
    if (id >= 0 && (!files[id].enabled || group_for(id) != g)) { ERROR(ENOENT); }
    switch (h->opcode) {
    case FUSE_INIT: {
        NEED(fuse_init_in);
        const struct fuse_init_in *p = (const void *)body;
        if (p->major != 7 || p->minor < 23) { ERROR(EPROTO); }
        struct fuse_init_out o = { .major = 7, .minor = 23, .max_write = PAGE,
                                    .flags = p->flags & FUSE_ATOMIC_O_TRUNC,
                                    .time_gran = 1 };
        SEND(o);
    }
    case FUSE_FORGET:
    case FUSE_BATCH_FORGET:
        return 0;
    case FUSE_LOOKUP: {
        if (h->nodeid != FUSE_ROOT_ID || !size || body[size-1]) { ERROR(EINVAL); }
        for (int i = 0; i < FILES; ++i) {
            if (!files[i].enabled || g != group_for(i) || strcmp(body, names[i])) continue;
            struct fuse_entry_out o = { .nodeid = (uint64_t)i + 2,
                                        .generation = 1, .entry_valid = 60, .attr_valid = 1 };
            attr(&o.attr, i);
            SEND(o);
        }
        ERROR(ENOENT);
    }
    case FUSE_SETATTR: {
        NEED(fuse_setattr_in);
        const struct fuse_setattr_in *p = (const void *)body;
        if (id < 0 || !control(id) || p->size || !(p->valid & FATTR_SIZE) ||
            (p->valid & (FATTR_MODE | FATTR_UID | FATTR_GID))) { ERROR(EPERM); }
        /* A sysfs O_TRUNC never truncates persistent data. */
        struct fuse_attr_out o = {0};
        attr(&o.attr, id);
        SEND(o);
    }
    case FUSE_GETATTR: {
        struct fuse_attr_out o = { .attr_valid = 1 };
        attr(&o.attr, id);
        SEND(o);
    }
    case FUSE_OPEN: {
        NEED(fuse_open_in);
        const struct fuse_open_in *p = (const void *)body;
        if (id < 0) { ERROR(EISDIR); }
        if ((p->flags & O_ACCMODE) != O_RDONLY &&
            (!control(id) || (h->uid && h->uid != files[id].st.st_uid))) { ERROR(EACCES); }
        struct fuse_open_out o = { .fh = h->nodeid, .open_flags = FOPEN_DIRECT_IO };
        SEND(o);
    }
    case FUSE_READ: {
        NEED(fuse_read_in);
        const struct fuse_read_in *p = (const void *)body;
        if (id < 0 || p->fh != h->nodeid) { ERROR(EBADF); }
        if (p->offset >= PAGE) { ERROR(0); }
        char val[PAGE];
        int len = payload(id, val);
        if (len < 0) { ERROR(errno); }
        if (p->offset >= (uint64_t)len) { ERROR(0); }
        size_t count = len - p->offset;
        if (count > p->size) count = p->size;
        return reply(fd, h->unique, 0, val + p->offset, count);
    }
    case FUSE_WRITE: {
        NEED(fuse_write_in);
        const struct fuse_write_in *p = (const void *)body;
        if (id < 0 || p->fh != h->nodeid || p->offset ||
            p->size > size - sizeof(*p)) { ERROR(EINVAL); }
        int wrote = forward_write(id, h->uid, body + sizeof(*p), p->size);
        if (wrote < 0) { ERROR(-wrote); }
        struct fuse_write_out o = { .size = (uint32_t)wrote };
        SEND(o);
    }
    case FUSE_FLUSH:
    case FUSE_RELEASE:
    case FUSE_FSYNC:
    case FUSE_DESTROY:
        ERROR(0);
    default:
        ERROR(ENOSYS);
    }
#undef NEED
#undef ERROR
#undef SEND
}

static int one_frame(int fd) {
    char c = 'A';
    return write(fd, &c, 1) == 1 ? 0 : -1;
}

static int service(int heartbeat, pid_t supervisor) {
    struct pollfd queue[FILES];
    for (int i = 0; i < groups; ++i)
        queue[i] = (struct pollfd){ .fd = channels[i].fd, .events = POLLIN };
    int64_t next = 0;
    while (!stop && getppid() == supervisor) {
        if (clock_ms() >= next) {
            if (feed() || one_frame(heartbeat)) return fail("refresh");
            next = clock_ms() + 2000;
        }
        int ready = poll(queue, groups, 500);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return fail("poll fuse");
        for (int i = 0; i < groups; i++) {
            if (queue[i].revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
            if ((queue[i].revents & POLLIN) && serve(i)) return fail("serve");
        }
    }
    return 0;
}

static int ownership(const char *, const char *);

static int prepare_endpoint(int id, const struct bsm_values *v) {
    char candidate[PATH_MAX], text[PAGE];
    const char *parent = id >= COUNTER ? ps : op;
    struct endpoint *f = &files[id];
    struct statfs fs;
    if (!parent) return 0;
    snprintf(candidate, sizeof(candidate), "%s/%s", parent, names[id]);
    if (!realpath(candidate, f->path)) {
        if (errno == ENOENT || errno == ENOTDIR) return 0;
        return fail(candidate);
    }
    if (strncmp(f->path, "/sys/", 5) || strpbrk(f->path, " \t\n|\\") ||
        ownership(f->path, "") != 0) {
        errno = EBUSY;
        return fail(candidate);
    }
    f->origin = open(f->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (f->origin < 0 || fstat(f->origin, &f->st) || fstatfs(f->origin, &fs) ||
        fs.f_type != SYSFS_TYPE || !S_ISREG(f->st.st_mode) ||
        !(f->st.st_mode & 0400) || label(f->path, f->context, sizeof(f->context)))
        goto unsupported;
    /* Never expose writes on scalar cycle counters. */
    if ((f->st.st_mode & 0222) && (!control(id) ||
        (f->st.st_mode & 0777) != 0644 ||
        (f->st.st_uid && !((id == BCC || id == AGING) && f->st.st_uid == 1000))))
        goto unsupported;
    if (id == LOG && (read_from(op, "battery_log_head", text, PAGE) < 0 ||
                      bsm_columns_from_header(text, &columns)))
        goto unsupported;
    if (id != LOG && id != EVENT && id != BCC && id != AGING) {
        unsigned val;
        if (uint_fd(f->origin, &val) || ((id == SOH || id == PS_SOH) && (!val || val > 100)) ||
            ((id == FCC || id == QMAX || id == RM) && val > 200000))
            goto unsupported;
    }
    int n = render(id, v, text, true);
    if (n <= 0 || n >= page_size) goto unsupported;
    int g = 0;
    while (g < groups && strcmp(channels[g].context, f->context)) ++g;
    if (g == groups) {
        strcpy(channels[g].context, f->context);
        groups++;
    }
    f->group = g;
    f->enabled = true;
    ++active;
    return 1;
unsupported:
    if (f->origin >= 0) close(f->origin);
    f->origin = -1;
    fprintf(stderr, "skip %s: unsupported format, units or permissions\n", names[id]);
    return 0;
}

static int prepare(void) {
    struct bsm_values v = { .cycles = cycles };
    if (find_inputs() || (percent && bsm_calc(design, percent, 50, &v))) return -1;
    v.cycles = cycles;
    /* Detect scalar attributes before compound views. */
    const int order[] = {CYCLE_OP, CYCLE_PS, SOH, FCC, QMAX, RM, COUNTER, FULL,
                         PS_SOH, LOG, EVENT, BCC, AGING};
    for (unsigned i = 0; i < ARRAY_SIZE(order); ++i) {
        int id = order[i];
        bool cycle_node = id == CYCLE_OP || id == CYCLE_PS || id == AGING;
        if (cycle_node && !use_cycles) continue;
        if (!percent && !cycle_node && id != EVENT && id != LOG) continue;
        if (prepare_endpoint(id, &v) < 0) return -1;
    }
    if (use_cycles && !files[CYCLE_OP].enabled && !files[CYCLE_PS].enabled &&
        !(files[EVENT].enabled && (event_keys & 8))) {
        errno = ENOTSUP;
        return fail("no usable cycle counter");
    }
    if (percent && !files[SOH].enabled && !files[PS_SOH].enabled &&
        !files[FCC].enabled && !files[FULL].enabled) {
        errno = ENOTSUP;
        return fail("no supported health or full-capacity node");
    }
    if (fixture) {
        for (int id = 0; id < FILES; id++) {
            struct endpoint *f = &files[id];
            if (!f->enabled) continue;
            close(f->origin);
            snprintf(f->path, sizeof(f->path), WORK "/fixture-%s", names[id]);
            f->origin = open(f->path, O_CREAT|O_EXCL|O_RDWR|O_NOFOLLOW|O_CLOEXEC, 0600);
            if (f->origin < 0 || fchown(f->origin, f->st.st_uid, f->st.st_gid) ||
                fchmod(f->origin, f->st.st_mode & 0777) ||
                fstat(f->origin, &f->st)) return fail("fixture");
        }
    }
    if (feed()) return fail("initial sample");
    return 0;
}

static int report_targets(FILE *fp) {
    for (int i = 0; i < FILES; ++i) {
        if (!files[i].enabled) continue;
        if (fprintf(fp, "%s|%s|%d\n", names[i], files[i].path, group_for(i)) < 0)
            return -1;
    }
    return 0;
}

static int setup_channel(int g) {
    struct channel *ch = &channels[g];
    snprintf(ch->dir, sizeof(ch->dir), WORK "/fs%d", g);
    snprintf(ch->source, sizeof(ch->source), "batsoh-%d-%d", (int)getpid(), g);
    if (mkdir(ch->dir, 0700)) return fail("mkdir");
    ch->fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (ch->fd < 0) return fail("/dev/fuse");
    char opts[512];
    snprintf(opts, sizeof(opts),
        "fd=%d,rootmode=40000,user_id=0,group_id=0,default_permissions,allow_other,context=%s",
        ch->fd, ch->context);
    if (mount(ch->source, ch->dir, "fuse", MS_NODEV|MS_NOSUID|MS_NOEXEC, opts))
        return fail("mount fuse");
    ch->mounted = true;
    return 0;
}

/* Only detach a single mount matching our own source and destination. */
static int ownership(const char *path, const char *source) {
    FILE *fp = fopen("/proc/self/mounts", "re");
    if (!fp) return -1;
    char *line = NULL;
    size_t cap = 0;
    int matches = 0, ours = 0;
    while (getline(&line, &cap, fp) > 0) {
        char *p = line, *src = strsep(&p, " "), *mp = strsep(&p, " ");
        if (!src || !mp || strcmp(mp, path)) continue;
        ++matches;
        if (!strcmp(src, source)) ++ours;
    }
    bool bad = ferror(fp) || !feof(fp);
    free(line);
    fclose(fp);
    if (bad || matches > 1 || matches != ours) return -1;
    return ours;
}

static int install_files(void) {
    for (int i = 0; i < FILES; ++i) {
        if (!files[i].enabled) continue;
        const struct channel *ch = &channels[group_for(i)];
        const struct endpoint *target = &files[i];
        char path[256], context[160];
        struct stat observed;
        snprintf(path, sizeof(path), "%s/%s", ch->dir, names[i]);
        if (stat(path, &observed) || label(path, context, sizeof(context)))
            return fail(path);
        if (observed.st_mode != target->st.st_mode || observed.st_uid != target->st.st_uid ||
            observed.st_gid != target->st.st_gid || strcmp(context, target->context)) {
            fprintf(stderr, "batsoh: metadata mismatch for %s: %s\n", names[i], context);
            return -1;
        }
        if (ownership(target->path, ch->source) != 0) {
            fprintf(stderr, "batsoh: target already mounted: %s\n", target->path);
            return -1;
        }
        if (mount(path, target->path, NULL, MS_BIND, NULL)) return fail(target->path);
        files[i].mounted = true;
        if (ownership(target->path, ch->source) != 1) return fail("unconfirmed bind");
        char buf[PAGE];
        int fd = open(target->path, O_RDONLY | O_CLOEXEC);
        if (fd < 0 || read_text(fd, buf, sizeof(buf)) <= 0) return fail(target->path);
        close(fd);
    }
    return 0;
}

static int verify_fixtures(void) {
    for (int i = 0; i < FILES; ++i) {
        if (!files[i].enabled || !control(i) || !(files[i].st.st_mode & 0200)) continue;
        struct statfs fs;
        if (fstatfs(files[i].origin, &fs) || fs.f_type == SYSFS_TYPE ||
            strncmp(files[i].path, WORK "/fixture-", strlen(WORK "/fixture-"))) return -1;
        int fd = open(files[i].path, O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (fd < 0 || write(fd, "fixture\n", 8) != 8) return fail("test write");
        close(fd);
        char data[16];
        if (pread(files[i].origin, data, sizeof(data), 0) != 8 ||
            memcmp(data, "fixture\n", 8)) return fail("forwarded data");
        fprintf(stderr, "PASS mock %s write-through\n", names[i]);
    }
    return 0;
}

static int detach(const char *path, const char *source) {
    if (!*path || !*source) return 0;
    int own = ownership(path, source);
    if (own == 0) return 0;
    if (own < 0) {
        fprintf(stderr, "batsoh: refusing to detach unknown mount %s\n", path);
        return -1;
    }
    if (umount2(path, MNT_DETACH)) return fail(path);
    return ownership(path, source) == 0 ? 0 : -1;
}

static int cleanup(void) {
    int rc = 0;
    for (int i = FILES-1; i >= 0; --i) {
        if (files[i].mounted && detach(files[i].path, channels[group_for(i)].source)) rc = -1;
    }
    for (int i = groups-1; i >= 0; --i) {
        if (channels[i].mounted && detach(channels[i].dir, channels[i].source)) rc = -1;
    }
    return rc;
}

static void remove_work(void) {
    unlink(WORK "/ready");
    unlink(WORK "/targets");
    unlink(WORK "/stop");
    for (int g = 0; g < groups; ++g)
        if (*channels[g].dir) rmdir(channels[g].dir);
    if (fixture) {
        for (int i = 0; i < FILES; ++i) {
            if (!strncmp(files[i].path, WORK "/fixture-", strlen(WORK "/fixture-")))
                unlink(files[i].path);
        }
    }
    rmdir(WORK);
}

static int supervise(int heartbeat, pid_t child) {
    int rc = install_files();
    if (!rc && fixture) rc = verify_fixtures();
    if (!rc) {
        FILE *list = fopen(WORK "/targets", "wxe");
        if (!list || report_targets(list) || fclose(list)) return fail("targets");
        int fd = open(WORK "/ready", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return fail("ready");
        dprintf(fd, "%d %d %d\n", (int)getpid(), (int)child, active);
        close(fd);
        fprintf(stderr, "batsoh: %d files active\n", active);
    }
    int64_t last = clock_ms();
    if (rc) return rc;
    while (!stop && access(WORK "/stop", F_OK) != 0) {
        struct pollfd p = { .fd = heartbeat, .events = POLLIN };
        int n = poll(&p, 1, 250);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fail("heartbeat poll");
        if (n > 0) {
            char c[64];
            if (read(heartbeat, c, sizeof(c)) <= 0) {
                fprintf(stderr, "batsoh: reader stopped; detaching\n");
                return -1;
            }
            last = clock_ms();
        }
        if (clock_ms() - last > 8000) {
            fprintf(stderr, "batsoh: reader timed out; detaching\n");
            return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 4 || (strcmp(argv[1], "run") && strcmp(argv[1], "fixture") && strcmp(argv[1], "probe"))) {
        fprintf(stderr, "usage: %s run <1..100|-> [cycles] | fixture | probe [percent|-] [cycles]\n", argv[0]);
        return 2;
    }
    page_size = (int)sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || page_size > PAGE) return fail("page size");
    fixture = !strcmp(argv[1], "fixture");
    percent = 75;
    if (!strcmp(argv[1], "run") && argc < 3) return 2;
    if (argc >= 3) {
        if (!strcmp(argv[2], "-")) percent = 0;
        else if (bsm_number(argv[2], &percent) || !percent || percent > 100) return 2;
    }
    use_cycles = argc == 4;
    if (use_cycles && bsm_number(argv[3], &cycles)) return 2;
    if (!percent && !use_cycles) return 2;
    if (getuid() || geteuid()) return 1;
    if (!strcmp(argv[1], "probe")) {
        if (prepare()) return 1;
        if (report_targets(stdout)) return 1;
        fprintf(stderr, "available=%d labels=%d fuse=%s\n", active, groups,
                access("/dev/fuse", R_OK|W_OK) ? "unavailable" : "available");
        return access("/dev/fuse", R_OK|W_OK) ? 1 : 0;
    }
    umask(077);
    if (mkdir(WORK, 0700)) return fail(WORK);
    signal(SIGINT, stopping);
    signal(SIGTERM, stopping);
    signal(SIGHUP, stopping);
    signal(SIGPIPE, SIG_IGN);
    int rc = 1;
    int pipefd[2];
    pid_t child = -1;
    if (prepare()) goto out;
    if (pipe2(pipefd, O_CLOEXEC)) goto out;
    for (int i = 0; i < groups; ++i)
        if (setup_channel(i)) goto out;
    pid_t parent = getpid();
    child = fork();
    if (child < 0) goto out;
    if (!child) {
        close(pipefd[0]);
        int failcode = service(pipefd[1], parent);
        if (getppid() != parent && cleanup() == 0) remove_work();
        _exit(failcode ? 1 : 0);
    }
    close(pipefd[1]);
    for (int i = 0; i < groups; ++i) close(channels[i].fd);
    rc = supervise(pipefd[0], child) ? 1 : 0;
out:
    if (!cleanup()) remove_work();
    else rc = 1;
    if (child > 0) {
        /* This is our unreaped child, never a PID restored from a file. */
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    return rc;
}
