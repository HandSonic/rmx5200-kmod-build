// SPDX-License-Identifier: GPL-2.0-only
/* Temporary RMX5200 telemetry projection. No process injection or kernel hooks. */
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

#define OP "/sys/devices/virtual/oplus_chg/battery/"
#define PS "/sys/class/power_supply/battery/"
#define MODEL "/sys/kernel/batsoh/"
#define WORK "/dev/.batsoh-serve"
#define PAGE 4096
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define SYSFS_TYPE 0x62656572
#define FUSE_TYPE 0x65735546
#define GROUPS 2
#define FILES 9
enum index_id { SOH, FCC, QMAX, RM, LOG, BCC, COUNTER, FULL, EVENT };
static const char *const names[FILES] = {
    "battery_soh", "battery_fcc", "battery_qmax", "battery_rm",
    "battery_log_content", "bcc_parms", "charge_counter", "charge_full", "uevent"
};
struct endpoint {
    char path[PATH_MAX], context[160];
    struct stat st;
    int origin;
};
struct channel {
    int fd;
    char dir[128], source[80], context[160];
};
static struct endpoint files[FILES];
static struct channel channels[GROUPS];
static bool fixture;
static volatile sig_atomic_t stop;
static int refs[3];

static int group_for(int id) { return id >= COUNTER; }
static bool control(int id) { return id == EVENT || id == BCC; }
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

static int payload(int id, char *buf) {
    if (fixture) return snprintf(buf, PAGE, "test-%s\n", names[id]);
    char path[128];
    snprintf(path, sizeof(path), MODEL "%s", names[id]);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    int n = read_text(fd, buf, PAGE);
    int save = errno;
    close(fd);
    errno = save;
    return n;
}

static int feed(void) {
    if (fixture) return 0;
    int fields[] = { refs[0], files[QMAX].origin, refs[1], files[LOG].origin,
                     files[BCC].origin, files[EVENT].origin };
    char frame[PAGE];
    size_t used = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(fields); i++) {
        if (used >= PAGE - 2) { errno = EOVERFLOW; return -1; }
        int fd = reopen_origin(fields[i], O_RDONLY);
        if (fd == -1) return -1;
        int n = read_text(fd, frame + used, PAGE - used - 1);
        int save = errno;
        close(fd);
        if (n < 0) { errno = save; return -1; }
        used += (size_t)n;
        if (frame[used-1] != '\n') frame[used++] = '\n';
    }
    int fd = reopen_origin(refs[2], O_WRONLY);
    if (fd < 0) return -1;
    ssize_t sent = write(fd, frame, used);
    int save = errno;
    close(fd);
    if (sent != (ssize_t)used) { errno = sent < 0 ? save : EIO; return -1; }
    return 0;
}

static int forward_write(int id, uid_t uid, const void *data, size_t count) {
    if (!control(id) || (uid && uid != files[id].st.st_uid)) return -EACCES;
    if (count >= PAGE) return -E2BIG;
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
    a->size = PAGE;
    a->blksize = PAGE;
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
    if (id >= 0 && group_for(id) != g) { ERROR(ENOENT); }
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
            if (g != group_for(i) || strcmp(body, names[i])) continue;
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
    struct pollfd queue[GROUPS];
    for (int i = 0; i < GROUPS; ++i)
        queue[i] = (struct pollfd){ .fd = channels[i].fd, .events = POLLIN };
    int64_t next = 0;
    while (!stop && getppid() == supervisor) {
        if (clock_ms() >= next) {
            if (feed() || one_frame(heartbeat)) return fail("refresh");
            next = clock_ms() + 2000;
        }
        int ready = poll(queue, GROUPS, 500);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return fail("poll fuse");
        for (int i = 0; i < GROUPS; i++) {
            if (queue[i].revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
            if ((queue[i].revents & POLLIN) && serve(i)) return fail("serve");
        }
    }
    return 0;
}

static int prepare(void) {
    for (int i = 0; i < FILES; ++i) {
        struct endpoint *f = &files[i];
        int g = group_for(i);
        char path[128];
        snprintf(path, sizeof(path), "%s%s", g ? PS : OP, names[i]);
        if (!realpath(path, f->path)) return fail(path);
        f->origin = open(f->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        struct statfs fs;
        if (f->origin < 0 || fstat(f->origin, &f->st) || fstatfs(f->origin, &fs)
            || label(f->path, f->context, sizeof(f->context))) return fail(path);
        if (fs.f_type != SYSFS_TYPE || !S_ISREG(f->st.st_mode) ||
            (f->st.st_mode & 0777) != (control(i) ? 0644 : 0444) ||
            (control(i) && f->st.st_uid != (i == BCC ? 1000U : 0U))) {
            errno = EBUSY;
            return fail(path);
        }
        if (!*channels[g].context)
            strcpy(channels[g].context, f->context);
        if (strcmp(channels[g].context, f->context)) {
            errno = EACCES;
            return fail("mismatched labels");
        }
        if (fixture) {
            /* In fixture mode target regular files only. Never open a
             * physical control for writing, even for a positive test. */
            close(f->origin);
            snprintf(f->path, sizeof(f->path), WORK "/fixture-%s", names[i]);
            f->origin = open(f->path, O_CREAT|O_EXCL|O_RDWR|O_NOFOLLOW|O_CLOEXEC, 0600);
            if (f->origin < 0 || fchown(f->origin, f->st.st_uid, f->st.st_gid) ||
                fchmod(f->origin, f->st.st_mode & 0777) ||
                fstat(f->origin, &f->st)) return fail("fixture");
        }
    }
    if (fixture) return 0;
    refs[0] = open(OP "design_capacity", O_RDONLY | O_CLOEXEC);
    refs[1] = open(OP "battery_log_head", O_RDONLY | O_CLOEXEC);
    refs[2] = open(MODEL "sample", O_WRONLY | O_CLOEXEC);
    for (size_t i = 0; i < ARRAY_SIZE(refs); ++i)
        if (refs[i] < 0) return fail("model inputs");
    if (feed()) return fail("initial frame");
    for (int i = 0; i < FILES; ++i) {
        char buf[PAGE];
        if (payload(i, buf) <= 0) return fail(names[i]);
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
        if (!control(i)) continue;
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
        if (detach(files[i].path, channels[group_for(i)].source)) rc = -1;
    }
    for (int i = GROUPS-1; i >= 0; --i) {
        if (detach(channels[i].dir, channels[i].source)) rc = -1;
    }
    return rc;
}

static void remove_work(void) {
    unlink(WORK "/ready");
    unlink(WORK "/stop");
    for (int g = 0; g < GROUPS; ++g)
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
        int fd = open(WORK "/ready", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return fail("ready");
        dprintf(fd, "%d %d\n", (int)getpid(), (int)child);
        close(fd);
        fprintf(stderr, "batsoh: nine files active\n");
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
    if (argc != 2 || (strcmp(argv[1], "run") && strcmp(argv[1], "fixture"))) {
        fprintf(stderr, "usage: %s fixture|run\n", argv[0]);
        return 2;
    }
    fixture = !strcmp(argv[1], "fixture");
    if (getuid() || geteuid()) return 1;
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
    for (int i = 0; i < GROUPS; ++i)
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
    for (int i = 0; i < GROUPS; ++i) close(channels[i].fd);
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
