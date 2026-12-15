// SPDX-License-Identifier: GPL-2.0-only
/* Unit-test detection and data rendering on ordinary temporary files. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>

static const char *map_path(const char *path) {
    return !strncmp(path, "/sys/", 5) ? path + 1 : path;
}

static int mock_open(const char *path, int flags, ...) {
    if (!(flags & O_CREAT)) return open(map_path(path), flags);
    va_list ap;
    va_start(ap, flags);
    int mode = va_arg(ap, int);
    va_end(ap);
    return open(map_path(path), flags, mode);
}

static char *mock_realpath(const char *path, char *out) {
    if (access(map_path(path), F_OK)) return NULL;
    return strcpy(out, path);
}

static int mock_statfs(int fd, struct statfs *fs) {
    int rc = fstatfs(fd, fs);
    if (!rc) fs->f_type = 0x62656572;
    return rc;
}

static ssize_t mock_xattr(const char *path, const char *key, void *dst, size_t n) {
    assert(!strcmp(key, "security.selinux"));
    const char *s = strstr(path, "oplus") ? "u:object_r:sysfs_op:s0" : "u:object_r:sysfs:s0";
    assert(strlen(s) < n);
    strcpy(dst, s);
    return strlen(s);
}

#define main bridge_entry
#define open mock_open
#define realpath mock_realpath
#define access(p,f) access(map_path(p), f)
#define fstatfs mock_statfs
#define getxattr mock_xattr
#include "../batsoh_bridge.c"
#undef open
#undef access
#undef realpath
#undef fstatfs
#undef getxattr
#undef main

static void node(const char *dir, const char *name, const char *value) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", map_path(dir), name);
    for (char *p = path; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(path, 0755)) assert(errno == EEXIST);
        *p = '/';
    }
    int fd = open(path, O_CREAT|O_TRUNC|O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    assert(!fchmod(fd, 0444));
    close(fd);
}

static void check_cycles(int scenario, const char *base, const char *vendor) {
    bool combined = scenario == 9;
    use_cycles = scenario != 8;
    cycles = scenario == 10 ? 0 : 321;
    percent = combined || !use_cycles ? 75 : 0;
    node(base, "capacity", "38\n");
    if (percent) node(base, "charge_full_design", "7000000\n");
    node(base, "charge_full", "6800000\n");
    if (scenario != 13)
        node(base, "uevent", "POWER_SUPPLY_CYCLE_COUNT=600\nPOWER_SUPPLY_CHARGE_FULL=6800000\n");
    if (scenario != 12 && scenario != 13) {
        node(base, "cycle_count", "600\n");
        node(vendor, "battery_cc", "600\n");
        node(vendor, "aging_ffc_data", scenario == 11 ?
             "0,2,0,0,99,4520,4475,4500,4460\n" : "0,2,0,0,600,4520,4475,4500,4460\n");
        node(vendor, "battery_log_head", ",batt_soh,chg_cycle,batt_rm,batt_fcc,batt_qmax\n");
        node(vendor, "battery_log_content", scenario == 10 ?
             ",92,0,2100,6000,6519\n" : ",92,600,2100,6000,6519\n");
    }
    if (scenario == 13) { assert(prepare() < 0); return; }
    assert(!prepare());
    struct frame *f = &frames[current];
    if (scenario == 8) {
        assert(!files[CYCLE_PS].enabled && !files[CYCLE_OP].enabled && !files[AGING].enabled);
        assert(strstr(f->text[EVENT], "CYCLE_COUNT=600\n"));
        assert(strstr(f->text[LOG], ",75,600,"));
        return;
    }
    assert(strstr(f->text[EVENT], cycles ? "CYCLE_COUNT=321\n" : "CYCLE_COUNT=0\n"));
    assert(strstr(f->text[EVENT], combined ? "CHARGE_FULL=5250000\n" : "CHARGE_FULL=6800000\n"));
    assert(files[FULL].enabled == combined);
    if (scenario == 12) { assert(active == 1); return; }
    assert(!strcmp(f->text[CYCLE_PS], cycles ? "321\n" : "0\n"));
    assert(!strcmp(f->text[CYCLE_OP], f->text[CYCLE_PS]));
    if (scenario == 11) assert(!files[AGING].enabled);
    else assert(!strcmp(f->text[AGING], cycles ?
        "0,2,0,0,321,4520,4475,4500,4460\n" : "0,2,0,0,0,4520,4475,4500,4460\n"));
    if (scenario == 10) assert(!files[LOG].enabled);
    else assert(!strcmp(f->text[LOG], combined ?
        ",75,321,1995,5250,5475\n" : ",92,321,2100,6000,6519\n"));
}

static void check(int scenario) {
    char dir[] = "mockXXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    const char *base = ps_dirs[scenario % ARRAY_SIZE(ps_dirs)];
    const char *vendor = op_dirs[scenario % ARRAY_SIZE(op_dirs)];
    percent = 75;
    page_size = scenario % 2 ? 16384 : 4096;
    if (scenario >= 8) { check_cycles(scenario, base, vendor); return; }
    node(base, "capacity", "38\n");
    if (scenario != 4 && scenario != 6) node(base, "charge_full_design", "7000000\n");
    if (scenario != 7) node(base, "charge_full", "6800000\n");
    if (scenario != 2) node(base, "charge_counter", "2000000\n");
    node(base, "uevent", scenario == 2 ? "POWER_SUPPLY_CHARGE_FULL=6800000\n" :
         "POWER_SUPPLY_CHARGE_FULL_DESIGN=7000000\nPOWER_SUPPLY_CHARGE_COUNTER=2000000\nPOWER_SUPPLY_CHARGE_FULL=6800000\n");
    if (scenario >= 3 && scenario <= 5) {
        node(vendor, "battery_soh", "92\n");
        node(vendor, "design_capacity", "7000\n");
        node(vendor, "battery_fcc", "6014\n");
        node(vendor, "battery_qmax", "6519\n");
        node(vendor, "battery_rm", "2200\n");
        if (scenario != 4) {
            node(vendor, "battery_log_head", ",batt_soh,other,batt_fcc,batt_qmax,batt_rm\n");
            node(vendor, "battery_log_content", ",92,777,6014,6519,2200\n");
        }
        node(vendor, "bcc_parms", scenario == 5 ? "0,1,2" :
             "8,9,0,3257,3262,-1,0,0,0,0,0,0,0,0,0,0,0,0,0");
    }
    if (scenario == 1) node(base, "soh", "95\n");
    if (scenario == 6 || scenario == 7) { assert(prepare() < 0); return; }
    assert(prepare() == 0);
    const int counts[] = {3, 4, 2, 9, 8, 8};
    assert(active == counts[scenario]);
    assert(!strcmp(frames[current].text[FULL], "5250000\n"));
    assert(strstr(frames[current].text[EVENT], "POWER_SUPPLY_CHARGE_FULL=5250000\n"));
    if (scenario == 1) assert(!strcmp(frames[current].text[PS_SOH], "75\n"));
    if (scenario == 3) {
        assert(!strcmp(frames[current].text[LOG], ",75,777,5250,5475,1995\n"));
        assert(strstr(frames[current].text[BCC], ",2735,2740,"));
    }
    if (scenario == 5) assert(!files[BCC].enabled);
    if (scenario != 2) {
        assert(!strcmp(frames[current].text[COUNTER], "1995000\n"));
        char current_path[PATH_MAX];
        snprintf(current_path, sizeof(current_path), "%s/capacity", map_path(base));
        assert(!chmod(current_path, 0600));
        node(base, "capacity", "0\n");
        assert(!feed() && !strcmp(frames[current].text[COUNTER], "0\n"));
        assert(!chmod(current_path, 0600));
        node(base, "capacity", "101\n");
        assert(feed() < 0 && !strcmp(frames[current].text[COUNTER], "0\n"));
    }
}

int main(void) {
    for (int i = 0; i < 14; i++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) { check(i); _exit(0); }
        int status;
        assert(waitpid(pid, &status, 0) == pid);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "profile %d failed\n", i);
            return 1;
        }
    }
    puts("PASS: 14 profiles including health-only, combined, zero, cycle-only, unsupported and event-only");
    return 0;
}
