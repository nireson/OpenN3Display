/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host execution test of the recorder and guard state machines in n3_dvr.h
 * (issue #29 item 2). The real header is compiled, not a copy of it.
 *
 * Every OS call n3_dvr.h makes for these paths goes through a function-like
 * macro to a deterministic test double, so the same code runs with MinGW gcc on
 * Windows and with gcc/clang + ASan/UBSan on Linux, with nothing skipped:
 *   - files under DVR_DIR (avc.status, avc.request, dvr.request, analog-on,
 *     analog-ack, guard_handoff) live in an in-memory file system with inodes,
 *     mtimes and shared flock counts;
 *   - now_us() and time() read one fake clock that only the test advances;
 *   - posix_spawn / waitpid / kill drive a fake MP4 worker that can exit, crash,
 *     hang, ignore SIGTERM or honour it;
 *   - pthread_create is refused, so the DVR service runs its existing no-thread
 *     fallback (svc_post runs the work inline, dvr_poll collects it next poll).
 * Nothing from AnalG3N is included (n3_dvr.h -> n3_avc.h, n3_mp4.h). Built and run by tests/test_wave3_dvr.py and test_analog_native.py
 * with -I test_shim (a <sys/file.h> for MinGW) and -I ../pc-display/include. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#else
#include <spawn.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#endif

/* ---- What MinGW lacks. Only names; every call goes to a double below. ---- */
#ifdef _WIN32
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100
#endif
#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef WNOHANG
#define WNOHANG 1
#endif
#ifndef WIFEXITED
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#endif
#ifndef WEXITSTATUS
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#endif
#ifndef PRIO_PROCESS
#define PRIO_PROCESS 0
#endif
#ifndef SYS_gettid
#define SYS_gettid 0
#endif
#define id_t unsigned
#ifndef CPU_ZERO
typedef struct {
    unsigned long bits;
} cpu_set_t;
#define CPU_ZERO(s) ((s)->bits = 0)
#define CPU_SET(i, s) ((s)->bits |= 1ul << (i))
#endif
#endif
#ifndef SCHED_OTHER
#define SCHED_OTHER 0
#endif
#ifndef SCHED_FIFO
#define SCHED_FIFO 1
#endif

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

/* ---- Clock: monotonic microseconds and wall seconds move together, unless the
 * test steps the wall clock (wall_offset: NTP, the RTC set late in boot) ---- */
#define WALL_BASE 1800000000LL
static uint64_t mono_us;
static long long wall_offset;
static uint64_t now_us(void) {
    return mono_us;
}
static time_t fake_time(time_t *t) {
    time_t v = (time_t)(WALL_BASE + wall_offset + (long long)(mono_us / 1000000u));
    if (t)
        *t = v;
    return v;
}
static void advance_ms(unsigned ms) {
    mono_us += (uint64_t)ms * 1000u;
}

/* ---- In-memory file system for DVR_DIR ---- */
#define TEST_DVR_DIR "/data/local/tmp/odji/"
enum { NODES = 256, NAMES = 16, FDS = 16, FD_BASE = 1000 };
static struct {
    int used, locks;
    unsigned ino;
    time_t mtime;
    size_t len;
    char data[512];
} node[NODES];
static struct {
    char path[96];
    int node; /* -1: no such name */
} name[NAMES];
static struct {
    int node, locked;
    size_t pos;
} fdt[FDS];
static unsigned next_ino;
static int full;          /* no new file */
static int fail_write;    /* 1: an error, 2: only the first half is taken */
static int fail_close, fail_rename;
static int flock_refused; /* another process holds LOCK_EX */

static void fs_reset(void) {
    memset(node, 0, sizeof node);
    memset(name, 0, sizeof name);
    memset(fdt, 0, sizeof fdt);
    for (int i = 0; i < NAMES; i++)
        name[i].node = -1;
    for (int i = 0; i < FDS; i++)
        fdt[i].node = -1;
    next_ino = 100;
    flock_refused = full = fail_write = fail_close = fail_rename = 0;
}
static int fs_ours(const char *path) {
    return path && !strncmp(path, TEST_DVR_DIR, sizeof TEST_DVR_DIR - 1);
}
static int fs_find(const char *path) {
    for (int i = 0; i < NAMES; i++)
        if (name[i].node >= 0 && !strcmp(name[i].path, path))
            return i;
    return -1;
}
static int fs_node(const char *path) {
    int i = fs_find(path);
    return i < 0 ? -1 : name[i].node;
}
static int fs_create(const char *path) {
    int n = -1;
    for (int i = 0; i < NODES && n < 0; i++)
        if (!node[i].used)
            n = i;
    CHECK(n >= 0);
    memset(&node[n], 0, sizeof node[n]);
    node[n].used = 1;
    node[n].ino = ++next_ino;
    node[n].mtime = fake_time(NULL);
    for (int i = 0; i < NAMES; i++)
        if (name[i].node < 0) {
            snprintf(name[i].path, sizeof name[i].path, "%s", path);
            name[i].node = n;
            return n;
        }
    CHECK(0);
    return -1;
}
static int fd_slot(int fd) {
    int i = fd - FD_BASE;
    return i >= 0 && i < FDS && fdt[i].node >= 0 ? i : -1;
}
static void fs_fill(int n, struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFREG | 0600;
    st->st_ino = node[n].ino;
    st->st_dev = 1;
    st->st_size = node[n].len;
    st->st_mtime = node[n].mtime;
}

static int fake_open(const char *path, int flags, ...) {
    if (!fs_ours(path)) {
        errno = ENOENT;
        return -1;
    }
    int n = fs_node(path);
    if (n < 0) {
        if (!(flags & O_CREAT)) {
            errno = ENOENT;
            return -1;
        }
        if (full) {
            errno = ENOSPC;
            return -1;
        }
        n = fs_create(path);
    } else if (flags & O_TRUNC) {
        memset(node[n].data, 0, sizeof node[n].data);
        node[n].len = 0;
        node[n].mtime = fake_time(NULL);
    }
    for (int i = 0; i < FDS; i++)
        if (fdt[i].node < 0) {
            fdt[i].node = n;
            fdt[i].locked = 0;
            fdt[i].pos = 0;
            return FD_BASE + i;
        }
    errno = EMFILE;
    return -1;
}
static ssize_t fake_read(int fd, void *buf, size_t cap) {
    int i = fd_slot(fd);
    if (i < 0) {
        errno = EBADF;
        return -1;
    }
    size_t len = node[fdt[i].node].len, at = fdt[i].pos < len ? fdt[i].pos : len;
    size_t n = len - at < cap ? len - at : cap;
    memcpy(buf, node[fdt[i].node].data + at, n);
    fdt[i].pos = at + n;
    return (ssize_t)n;
}
static int fake_close(int fd) {
    int i = fd_slot(fd);
    if (i < 0) {
        errno = EBADF;
        return -1;
    }
    if (fdt[i].locked)
        node[fdt[i].node].locks--;
    fdt[i].node = -1;
    fdt[i].locked = 0;
    if (fail_close) {
        errno = EIO;
        return -1;
    }
    return 0;
}
static ssize_t fake_write(int fd, const void *buf, size_t n) {
    int i = fd_slot(fd);
    if (i < 0) {
        errno = EBADF;
        return -1;
    }
    if (fail_write == 1) {
        errno = ENOSPC;
        return -1;
    }
    if (fail_write)
        n /= 2;
    int k = fdt[i].node;
    CHECK(fdt[i].pos + n < sizeof node[k].data);
    memcpy(node[k].data + fdt[i].pos, buf, n);
    fdt[i].pos += n;
    if (node[k].len < fdt[i].pos)
        node[k].len = fdt[i].pos;
    node[k].mtime = fake_time(NULL);
    return (ssize_t)n;
}
static int fake_fstat(int fd, struct stat *st) {
    int i = fd_slot(fd);
    if (i < 0) {
        errno = EBADF;
        return -1;
    }
    fs_fill(fdt[i].node, st);
    return 0;
}
static int fake_stat(const char *path, struct stat *st) {
    int n = fs_ours(path) ? fs_node(path) : -1;
    if (n < 0) {
        errno = ENOENT;
        return -1;
    }
    fs_fill(n, st);
    return 0;
}
static int fake_unlink(const char *path) {
    int i = fs_ours(path) ? fs_find(path) : -1;
    if (i < 0) {
        errno = ENOENT;
        return -1;
    }
    name[i].node = -1; /* the inode lives on while an fd holds it */
    name[i].path[0] = 0;
    return 0;
}
static int fake_rename(const char *from, const char *to) {
    int i = fs_ours(from) && fs_ours(to) ? fs_find(from) : -1;
    if (i < 0 || fail_rename) {
        errno = i < 0 ? ENOENT : EIO;
        return -1;
    }
    (void)fake_unlink(to);
    snprintf(name[i].path, sizeof name[i].path, "%s", to);
    return 0;
}
static int fake_access(const char *path, int mode) {
    (void)mode;
    if (fs_ours(path) && fs_node(path) >= 0)
        return 0;
    errno = ENOENT;
    return -1;
}
static int fake_utimensat(int dir, const char *path, const void *times, int flags) {
    (void)dir;
    (void)flags;
    CHECK(times == NULL); /* "now" */
    int n = fs_ours(path) ? fs_node(path) : -1;
    if (n < 0) {
        errno = ENOENT;
        return -1;
    }
    node[n].mtime = fake_time(NULL);
    return 0;
}
static int fake_flock(int fd, int op) {
    int i = fd_slot(fd);
    if (i < 0) {
        errno = EBADF;
        return -1;
    }
    if (op & LOCK_UN) {
        if (fdt[i].locked)
            node[fdt[i].node].locks--;
        fdt[i].locked = 0;
        return 0;
    }
    CHECK((op & LOCK_SH) && (op & LOCK_NB)); /* never blocks the display thread */
    if (flock_refused) {
        errno = EAGAIN;
        return -1;
    }
    if (!fdt[i].locked)
        node[fdt[i].node].locks++;
    fdt[i].locked = 1;
    return 0;
}
/* The folders on the SD are not under test. */
static int fake_openat(int dir, const char *path) {
    (void)dir;
    (void)path;
    errno = ENOENT;
    return -1;
}
static int fake_fstatat(int dir, const char *path, struct stat *st, int flags) {
    (void)dir;
    (void)path;
    (void)st;
    (void)flags;
    errno = ENOENT;
    return -1;
}
static int fake_dirfd(DIR *d) {
    (void)d;
    return -1;
}

/* Test-side views of the file system (leaf names under DVR_DIR). */
static char leaf_path[128];
static const char *P(const char *leaf) {
    snprintf(leaf_path, sizeof leaf_path, TEST_DVR_DIR "%s", leaf);
    return leaf_path;
}
static void fs_write(const char *leaf, const char *text) {
    const char *p = P(leaf);
    int n = fs_node(p);
    if (n < 0)
        n = fs_create(p);
    size_t len = strlen(text);
    CHECK(len < sizeof node[n].data);
    memset(node[n].data, 0, sizeof node[n].data);
    memcpy(node[n].data, text, len);
    node[n].len = len;
    node[n].mtime = fake_time(NULL);
}
static void fs_replace(const char *leaf, const char *text) { /* a new file: new inode */
    (void)fake_unlink(P(leaf));
    fs_write(leaf, text);
}
static int fs_exists(const char *leaf) {
    return fs_node(P(leaf)) >= 0;
}
static int fs_holds(const char *leaf, const char *text) {
    int n = fs_node(P(leaf));
    return n >= 0 && node[n].len == strlen(text) && !memcmp(node[n].data, text, node[n].len);
}
static time_t fs_mtime(const char *leaf) {
    int n = fs_node(P(leaf));
    CHECK(n >= 0);
    return node[n].mtime;
}
static void fs_touch(const char *leaf) {
    int n = fs_node(P(leaf));
    CHECK(n >= 0);
    node[n].mtime = fake_time(NULL);
}
static int fs_locks(const char *leaf) {
    int n = fs_node(P(leaf));
    return n < 0 ? 0 : node[n].locks;
}
static int fs_total_locks(void) {
    int sum = 0;
    for (int i = 0; i < NODES; i++)
        sum += node[i].locks;
    return sum;
}
static int fs_open_fds(void) {
    int open_fds = 0;
    for (int i = 0; i < FDS; i++)
        open_fds += fdt[i].node >= 0;
    return open_fds;
}

/* ---- The MP4 worker process ---- */
static struct {
    int spawn_error; /* posix_spawn result to give; 0 starts the worker */
    int spawns, refused_threads;
    pid_t pid;
    int alive, reaped, status;
    int honours_term; /* SIGTERM ends it, 2: with exit code 0; otherwise only SIGKILL ends it (hung in SD I/O) */
    int terms, kills, stray_signals;
    char path[32], argv[5][24];
} proc;
static pid_t next_pid = 4242;
static void worker_exits(int code) {
    proc.alive = 0;
    proc.status = (code & 0xff) << 8; /* the wait status layout of Linux and bionic */
}
static void worker_dies(int sig) {
    proc.alive = 0;
    proc.status = sig & 0x7f;
}
/* What avc_status() in n3_avc.h writes (avc.status, renamed into place). */
static void worker_status(int active, const char *file, unsigned segment, const char *state) {
    char text[512];
    snprintf(text, sizeof text, "recording=%d\ndvr_frames=%u\ndvr_file=%s\nsegment=%u\nstate=%s\n", active,
             segment * 1000u, file, segment, state);
    fs_write("avc.status", text);
}
static int fake_posix_spawn(pid_t *pid, const char *path, const void *actions, const void *attr,
                            char *const argv[], char *const envp[]) {
    (void)actions;
    (void)attr;
    (void)envp;
    proc.spawns++;
    snprintf(proc.path, sizeof proc.path, "%s", path);
    memset(proc.argv, 0, sizeof proc.argv);
    for (int i = 0; i < 5 && argv[i]; i++)
        snprintf(proc.argv[i], sizeof proc.argv[i], "%s", argv[i]);
    if (proc.spawn_error)
        return proc.spawn_error;
    *pid = proc.pid = next_pid++;
    proc.alive = 1;
    proc.reaped = 0;
    proc.status = 0;
    return 0;
}
static pid_t fake_waitpid(pid_t pid, int *status, int options) {
    CHECK(options == WNOHANG); /* the display thread never blocks on the worker */
    if (pid != proc.pid || proc.reaped) {
        errno = ECHILD;
        return -1;
    }
    if (proc.alive)
        return 0;
    *status = proc.status;
    proc.reaped = 1;
    return pid;
}
static int fake_kill(pid_t pid, int sig) {
    if (pid != proc.pid || proc.reaped) {
        proc.stray_signals++;
        errno = ESRCH;
        return -1;
    }
    if (sig == SIGTERM) {
        proc.terms++;
        if (proc.honours_term && proc.alive) {
            if (proc.honours_term == 2)
                worker_exits(0);
            else
                worker_dies(SIGTERM);
        }
    } else if (sig == SIGKILL) {
        proc.kills++;
        if (proc.alive)
            worker_dies(SIGKILL);
    } else
        proc.stray_signals++;
    return 0;
}

/* ---- Threads and scheduling ---- */
static int fake_pthread_create(void *thread, const void *attr, void *(*fn)(void *), void *arg) {
    (void)thread;
    (void)attr;
    (void)fn;
    (void)arg;
    proc.refused_threads++;
    return EAGAIN;
}
static int sched_policy = -1;
static int fake_sched_setscheduler(int policy) {
    sched_policy = policy;
    return 0;
}

/* ---- What n3_analog_disp.c provides to n3_dvr.h ---- */
#define CMD_PATH TEST_DVR_DIR "analog.cmd"
static int g_stop;
static int sd_present = 1;
static int sd_card_present(void) {
    return sd_present;
}
enum { MP_CLOSED = 0, MP_MAIN = 1 };
typedef struct {
    int page;
} test_menu;
typedef struct {
    const char *cmd_path;
    int aspect_16_9;
    test_menu menu;
} input_ctl_t;
char **test_environ;

/* ---- Route n3_dvr.h's OS calls to the doubles ---- */
#undef open
#undef read
#undef write
#undef rename
#undef close
#undef unlink
#undef access
#undef utimensat
#undef flock
#undef openat
#undef fstatat
#undef dirfd
#undef time
#undef waitpid
#undef kill
#undef posix_spawn
#undef environ
#define open(...) fake_open(__VA_ARGS__)
#define read(fd, buf, n) fake_read(fd, buf, n)
#define write(fd, buf, n) fake_write(fd, buf, n)
#define rename(from, to) fake_rename(from, to)
#define close(fd) fake_close(fd)
#define stat(path, st) fake_stat(path, st)
#define fstat(fd, st) fake_fstat(fd, st)
#define unlink(path) fake_unlink(path)
#define access(path, mode) fake_access(path, mode)
#define utimensat(dir, path, times, flags) fake_utimensat(dir, path, times, flags)
#define flock(fd, op) fake_flock(fd, op)
#define openat(dir, path, ...) fake_openat(dir, path)
#define fstatat(dir, path, st, flags) fake_fstatat(dir, path, st, flags)
#define dirfd(d) fake_dirfd(d)
#define time(t) fake_time(t)
#define waitpid(pid, status, options) fake_waitpid(pid, status, options)
#define kill(pid, sig) fake_kill(pid, sig)
#define posix_spawn(...) fake_posix_spawn(__VA_ARGS__)
#define environ test_environ
#define pthread_create(t, a, f, x) fake_pthread_create((void *)(t), (a), (f), (x))
#define pthread_detach(t) ((void)(t), 0)
#define pthread_mutex_lock(m) ((void)(m), 0)
#define pthread_mutex_unlock(m) ((void)(m), 0)
#define pthread_cond_wait(c, m) ((void)(c), (void)(m), 0)
#define pthread_cond_signal(c) ((void)(c), 0)
#define sched_setscheduler(p, policy, sp) ((void)(p), (void)(sp), fake_sched_setscheduler(policy))
#define sched_setaffinity(p, n, set) ((void)(p), (void)(n), (void)(set), 0)
#define setpriority(which, who, prio) ((void)(which), (void)(who), (void)(prio), 0)
#define syscall(n) ((void)(n), 0L)

#define N3_AVC_TEST
#include "n3_dvr.h"

/* ---- Scenarios ---- */
#define CLIP1 "/mnt/media_rw/sdcard0/DCIM/100MEDIA/N3_0001.mp4"
#define CLIP2 "/mnt/media_rw/sdcard0/DCIM/100MEDIA/N3_0002.mp4"
static input_ctl_t ic;

static void reset(void) {
    fs_reset();
    memset(&proc, 0, sizeof proc);
    mono_us = 5000000000ULL; /* whole seconds, so wall-clock ages are exact */
    wall_offset = 0;
    memset(&status_watch, 0, sizeof status_watch);
    memset(&ack_watch, 0, sizeof ack_watch);
    sd_present = 1;
    g_stop = 0;
    sched_policy = -1;
    /* n3_dvr.h state, as at renderer start */
    worker = 0;
    user_stop = term_sent = 0;
    started = guard_check = watchdog_at = term_at = 0;
    seen_segment = 0;
    dvr_notice[0] = 0;
    dvr_notice_bad = 0;
    dvr_notice_until = 0;
    atomic_store(&svc.busy, 0);
    atomic_store(&svc.done, 0);
    svc.running = svc.request = svc.kind = 0;
    svc.spawn_pid = 0;
    svc.tool = TOOL_MP4;
    rec_from = 0;
    guard_on = 0;
    lease_lock_fd = -1;
    memset(&ic, 0, sizeof ic);
    ic.cmd_path = CMD_PATH;
    ic.aspect_16_9 = 1;
    ic.menu.page = MP_MAIN;
}
static void command(const char *text) { /* what n3_menu / the PC writes to dvr.request */
    fs_write("dvr.request", text);
}
static void poll_after(unsigned ms) {
    advance_ms(ms);
    dvr_poll(&ic);
}
static const char *notice(void) {
    const char *t = dvr_notice_text();
    return t ? t : "";
}
/* Our own recorder as it starts once DJI's has failed, and collect the worker. */
static void start_mp4(const char *aspect) {
    record_start(&ic, TOOL_MP4);
    CHECK(fs_exists("avc.request"));
    CHECK(proc.spawns == 1 && worker == 0 && svc_busy() && svc.kind == SVC_SPAWN);
    CHECK(proc.refused_threads >= 1 && svc.running < 0); /* inline service fallback */
    CHECK(sched_policy == -1); /* no background scheduling on the display thread */
    CHECK(!strcmp(proc.path, "/proc/self/exe") && !strcmp(proc.argv[0], "n3_avc") &&
          !strcmp(proc.argv[1], "--avc") && !strcmp(proc.argv[2], aspect) && !proc.argv[3][0]);
    poll_after(10);
    CHECK(worker == proc.pid && !svc_busy() && watchdog_at == started + 1000000ULL);
    advance_ms(3000);
    CHECK(rec_seconds(now_us()) == 3); /* the MP4 clock runs from the start, as it always did */
    mono_us -= 3000000u;
}

static void test_watchdog_rule_and_status_parser(void) {
    CHECK(!avc_watchdog_due(1, AVC_STATUS_STALE_S * 1000000ULL, 0) &&
          avc_watchdog_due(1, AVC_STATUS_STALE_S * 1000000ULL + 1, 0));
    CHECK(!avc_watchdog_due(0, 0, AVC_FIRST_STATUS_US) && avc_watchdog_due(0, 0, AVC_FIRST_STATUS_US + 1));
    CHECK(!avc_watchdog_due(1, 0, 3600000000ULL)); /* a fresh heartbeat counts, not the run time */
    char state[48] = "", file[40] = "";
    unsigned segment = 7;
    int active = 5;
    CHECK(!avc_status_read(&active, state, sizeof state, &segment, file, sizeof file) && segment == 7);
    worker_status(1, "/mnt/media_rw/sdcard0/DCIM/100MEDIA/N3_0042.mp4", 3, "error:storage full");
    CHECK(avc_status_read(&active, state, sizeof state, &segment, file, sizeof file));
    CHECK(!strcmp(state, "error:storage full") && segment == 3 && active == 1 && !strcmp(file, "N3_0042.mp4"));
    /* cut off, or something else: no answer, and what the caller had stays */
    static const char *const bad[] = {"", "recording=0\n", "recording=0\ndvr_file=" CLIP1 "\nsegment=5\n", "state=saved\n",
                                      "recording=0\ndvr_file=" CLIP1 "\nstate=sav", "recording=2\nstate=saved\n",
                                      "x\nrecording=0\nstate=saved\n", "recording=01\nstate=saved\n"};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        fs_write("avc.status", bad[i]);
        CHECK(!avc_status_read(&active, state, sizeof state, &segment, file, sizeof file));
        CHECK(!strcmp(state, "error:storage full") && segment == 3 && active == 1 && !strcmp(file, "N3_0042.mp4"));
    }
    CHECK(fs_open_fds() == 0);
}

/* Texts for avc.status, and what they say: {text, it counts, recording, state, file name}. tests/test_dvr_saved.py reads
 * this list and gives every text to the PC app too, so both sides always agree. One text a line, nothing but \n escaped. */
static const struct {
    const char *text;
    int valid, active;
    const char *state, *file;
} status_texts[] = {
    /* STATUS TEXTS */
    {"recording=0\ndvr_frames=600\ndvr_file=/x/DJI_0042.MOV\nsegment=0\nstate=saved\n", 1, 0, "saved", "DJI_0042.MOV"},
    {"recording=1\ndvr_frames=600\ndvr_file=/x/DJI_0042.MOV\nsegment=2\nstate=recording\n", 1, 1, "recording", "DJI_0042.MOV"},
    {"recording=1\ndvr_frames=600\ndvr_file=/x/DJI_0042.MOV\nsegment=2\nstate=saved\n", 1, 1, "saved", "DJI_0042.MOV"},
    {"recording=0\ndvr_frames=0\ndvr_file=\nsegment=0\nstate=unconfirmed\n", 1, 0, "unconfirmed", ""},
    {"recording=0\ndvr_frames=0\ndvr_file=\nsegment=0\nstate=stopped\n", 1, 0, "stopped", ""},
    {"recording=0\ndvr_frames=0\ndvr_file=\nsegment=0\nstate=error:no card\n", 1, 0, "error:no card", ""},
    {"recording=1\ndvr_file=/x/DJI_0042.MOV\nstate=error:write\n", 1, 1, "error:write", "DJI_0042.MOV"},
    {"recording=0\nstate=error:\n", 1, 0, "error:", ""},
    {"recording=0\nstate=unconfirmed\n", 1, 0, "unconfirmed", ""},
    {"recording=0\nstate=stopped\n", 1, 0, "stopped", ""},
    {"recording=0\nstate=saved\n", 1, 0, "saved", ""},
    {"recording=0\ndvr_file=/x/\nstate=saved\n", 1, 0, "saved", ""},
    {"recording=0\ndvr_file=DJI_0042.MOV\nstate=saved\n", 1, 0, "saved", "DJI_0042.MOV"},
    {"recording=0\ndvr_file=/x/a=b c.MOV\nstate=saved\n", 1, 0, "saved", "a=b c.MOV"},
    {"state=saved\nsegment=0\ndvr_file=/x/DJI_0042.MOV\ndvr_frames=600\nrecording=0\n", 1, 0, "saved", "DJI_0042.MOV"},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved \n", 1, 0, "saved ", "DJI_0042.MOV"},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate= saved\n", 1, 0, " saved", "DJI_0042.MOV"},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=Saved\n", 1, 0, "Saved", "DJI_0042.MOV"},
    {"", 0, 0, "", ""},
    {"\n", 0, 0, "", ""},
    {"state=saved\n", 0, 0, "", ""},
    {"state=stopped\n", 0, 0, "", ""},
    {"state=saved\nstate=error:no file\n", 0, 0, "", ""},
    {"recording=0\n", 0, 0, "", ""},
    {"recording=1\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=sav", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\nstate=error:no file\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=error:no file\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\nstate=saved\n", 0, 0, "", ""},
    {"recording=1\nrecording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\nrecording=0\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\ndvr_file=\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\nsegment=0\nsegment=1\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\nsize=5\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nx\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\n\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n\n", 0, 0, "", ""},
    {" recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"Recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=2\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=01\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=0 \ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_frames=\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_frames=6x\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_frames=-1\ndvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nsegment=+1\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nsegment= 1\nstate=saved\n", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\r", 0, 0, "", ""},
    {"recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved\r\n", 0, 0, "", ""},
    {"recording=1\r\ndvr_file=/x/DJI_0042.MOV\r\nstate=recording\r\n", 0, 0, "", ""},
    {"recording=1\ndvr_file=/x/DJI_0042.MOV\r\nstate=recording\n", 0, 0, "", ""},
    {"recording=0\rdvr_file=/x/DJI_0042.MOV\nstate=saved\n", 0, 0, "", ""},
    /* END */
};
/* The same for texts that need other escapes: {text, it counts, "Saved"}. tests/test_dvr_saved.py reads these as bytes and
 * sends them the way of a real answer. One text a line; no hex digit right behind a \x escape, C would take it as well. */
static const struct {
    const char *text;
    int valid, saved;
} status_bytes[] = {
    /* STATUS BYTES */
    {"recording=0\ndvr_file=/DCIM/TEST.MOV\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xc3\xa9.MOV\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xe2\x82\xac.MOV\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xf0\x9f\x8e\xa5\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xc2\x80\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xc2\xa0\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/\xe3\x80\x80\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/\xc2\x85\xe1\x9a\x80\xe2\x80\x89\xe2\x80\xa8\xe2\x80\xaf\xe2\x81\x9f\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/12345678901234567890123456789012345678\xc3\xa9.MOV\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xdf\xbf\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xe0\xa0\x80\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xed\x9f\xbf\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xee\x80\x80\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xef\xbf\xbf\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xf0\x90\x80\x80\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/\xf4\x8f\xbf\xbf\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/ a\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/...\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file=/DCIM/                                                X.MOV\nstate=saved\n", 1, 1},
    {"recording=0\ndvr_file= \nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/   \nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=.\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=..\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/.\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/..\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/\nstate=saved\n", 1, 0},
    {"recording=0\ndvr_file=/DCIM/\xff.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\x80.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xc0\xaf.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xc1\xbf.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xc3.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xc3\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xe0\x9f\xbf.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xe2\x82.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xed\xa0\x80.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xed\xbf\xbf.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xf0\x8f\xbf\xbf.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xf0\x9f\x8e.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xf4\x90\x80\x80.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\xf5\x80\x80\x80.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\x01.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\x1f.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\x7f.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/\t\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM\x01/TEST.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/TEST.MOV\r\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/TEST\r.MOV\nstate=saved\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/TEST.MOV\nstate=saved\x01\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/TEST.MOV\nstate=error:\xff\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/TEST.MOV\nstate=error:\x7f\n", 0, 0},
    {"recording=0\ndvr_file=/DCIM/TEST.MOV\nstate=saved\n\xc3", 0, 0},
    /* END */
};
#define UNCONFIRMED "recording=0\ndvr_frames=0\ndvr_file=\nsegment=0\nstate=unconfirmed\n"
static void test_status_texts_that_the_pc_app_reads_too(void) {
    char state[48], file[40];
    unsigned segment;
    int active;
    for (unsigned i = 0; i < sizeof status_texts / sizeof *status_texts; i++) {
        const char *text = status_texts[i].text, *says = status_texts[i].state, *clip = status_texts[i].file;
        const int valid = status_texts[i].valid;
        reset();
        fs_write("avc.status", text);
        strcpy(state, "as before"), strcpy(file, "as before"), segment = 77, active = 5;
        const int known = avc_status_read(&active, state, sizeof state, &segment, file, sizeof file);
        if (known != valid || strcmp(state, valid ? says : "as before") || active != (valid ? status_texts[i].active : 5) ||
            (valid ? strcmp(file, strstr(text, "dvr_file=") ? clip : "as before") : segment != 77 || strcmp(file, "as before"))) {
            fprintf(stderr, "text %u: known %d, recording %d, state '%s', file '%s'\n", i, known, active, state, file);
            CHECK(0);
        }
        /* and as the last word of a worker that ended with exit code 0 */
        char shown[80] = "Recording stopped. Save unconfirmed.";
        if (valid && !strncmp(says, "error:", 6))
            snprintf(shown, sizeof shown, "Recording stopped: %s", says + 6);
        else if (valid && !active && !strcmp(says, "saved") && *clip)
            snprintf(shown, sizeof shown, "Saved %s", clip);
        else if (valid && !active && !strcmp(says, "stopped"))
            strcpy(shown, "Recording stopped");
        record_start(&ic, TOOL_MP4);
        poll_after(10);
        fs_write("avc.status", text);
        worker_exits(0);
        poll_after(200);
        if (strcmp(notice(), shown)) {
            fprintf(stderr, "text %u: notice '%s', expected '%s'\n", i, notice(), shown);
            CHECK(0);
        }
        CHECK(!avc_status_read(&active, state, sizeof state, &segment, file, sizeof file) || !active);
    }
    /* what a line in the list cannot say: a NUL, and more than the worker ever writes */
    reset();
    fs_write("avc.status", "recording=0\ndvr_file=" CLIP1 "\nstate=saved\n");
    CHECK(avc_status_read(&active, state, sizeof state, &segment, file, sizeof file));
    int n = fs_node(P("avc.status"));
    node[n].data[25] = 0;
    CHECK(!avc_status_read(&active, state, sizeof state, &segment, file, sizeof file));
    for (int len = 509; len <= 511; len++) {
        static const char head[] = "recording=0\ndvr_file=", tail[] = "\nstate=saved\n";
        char text[512];
        memset(text, 'a', sizeof text);
        memcpy(text, head, sizeof head - 1);
        memcpy(text + len - (sizeof tail - 1), tail, sizeof tail);
        fs_write("avc.status", text);
        CHECK(avc_status_read(&active, state, sizeof state, &segment, file, sizeof file) == (len < 511)); /* 511: maybe cut */
        memcpy(text + sizeof head - 1, "\xc3\xa9", 2); /* and with a character of two bytes, whole or not */
        fs_write("avc.status", text);
        CHECK(avc_status_read(&active, state, sizeof state, &segment, file, sizeof file) == (len < 511));
        text[sizeof head] = 'a';
        fs_write("avc.status", text);
        CHECK(!avc_status_read(&active, state, sizeof state, &segment, file, sizeof file));
    }
    CHECK(fs_open_fds() == 0);
}
static void test_status_bytes_that_the_pc_app_reads_too(void) {
    static const char lost[] = "Recording stopped. Save unconfirmed.";
    for (unsigned i = 0; i < sizeof status_bytes / sizeof *status_bytes; i++) {
        char state[48] = "", file[40] = "as before";
        unsigned segment = 0;
        int active = 0;
        reset();
        fs_write("avc.status", status_bytes[i].text);
        const int known = avc_status_read(&active, state, sizeof state, &segment, file, sizeof file);
        record_start(&ic, TOOL_MP4);
        poll_after(10);
        fs_write("avc.status", status_bytes[i].text);
        worker_exits(0);
        poll_after(200);
        const int saved = !strncmp(notice(), "Saved ", 6), nameless = file[0] == 0;
        if (saved) {
            CHECK(avc_valid_utf8((const uint8_t *)notice(), strlen(notice())));
            CHECK(*avc_clip_start(notice() + 6));
            if (strstr(status_bytes[i].text, "      X.MOV"))
                CHECK(!strcmp(file, "X.MOV"));
            if (strstr(status_bytes[i].text, "12345678\xc3"))
                CHECK(strlen(file) == 38);
        }
        if (known != status_bytes[i].valid || saved != status_bytes[i].saved || (!saved && strcmp(notice(), lost)) ||
            nameless != (known && !saved)) {
            fprintf(stderr, "bytes %u: known %d, file '%s', notice '%s'\n", i, known, file, notice());
            CHECK(0);
        }
    }
    /* every string of one and of two bytes, by the table of RFC 3629 */
    for (unsigned a = 0; a < 256; a++) {
        const uint8_t one = (uint8_t)a;
        CHECK(avc_valid_utf8(&one, 1) == (a < 0x80));
        for (unsigned b = 0; b < 256; b++) {
            const uint8_t two[] = {(uint8_t)a, (uint8_t)b};
            CHECK(avc_valid_utf8(two, 2) == ((a < 0x80 && b < 0x80) || (a >= 0xc2 && a <= 0xdf && b >= 0x80 && b <= 0xbf)));
        }
    }
    CHECK(avc_valid_utf8((const uint8_t *)"", 0) && !*avc_clip_start("") && fs_open_fds() == 0);
}

/* The worker ended well and its last word is missing: nobody may see "recording" from then on. */
static void test_an_unconfirmed_end_leaves_no_recording_behind(void) {
    for (int tool = TOOL_MP4; tool <= TOOL_DJI; tool++)
        for (int how = 0; how < 6; how++) { /* 0: /data takes the new text, else it fails there */
            reset();
            record_start(&ic, tool);
            poll_after(10);
            worker_status(1, CLIP1, 0, "recording");
            poll_after(1000);
            command("stop\n");
            poll_after(100);
            full = how == 1;
            fail_write = how == 2 ? 1 : how == 3 ? 2 : 0;
            fail_close = how == 4;
            fail_rename = how == 5;
            worker_exits(0);
            poll_after(200);
            CHECK(!worker && !strcmp(notice(), "Recording stopped. Save unconfirmed.") && dvr_notice_bad);
            CHECK(how ? !fs_exists("avc.status") : fs_holds("avc.status", UNCONFIRMED));
            CHECK(!fs_exists("avc.status.tmp") && fs_open_fds() == 0);
            /* the next recording starts as always */
            full = fail_write = fail_close = fail_rename = 0;
            command("start\n");
            poll_after(100);
            CHECK(proc.spawns == 2 && fs_exists("avc.request") && !fs_exists("avc.status"));
            poll_after(10);
            CHECK(worker == proc.pid);
            worker_status(1, CLIP2, 0, "recording");
            poll_after(1000);
            CHECK(rec_seconds(now_us()) == 0 && !proc.terms);
        }
}

/* "Saved" needs all of it: exit code 0, recording=0, state=saved and a file. */
static void test_saved_is_only_what_the_worker_said_last(void) {
    static const struct {
        const char *text, *shown;
        int bad;
    } cases[] = {
        {"recording=0\ndvr_file=" CLIP2 "\nstate=saved\n", "Saved N3_0002.mp4", 0},
        {"recording=0\ndvr_file=\nstate=stopped\n", "Recording stopped", 0},
        {"recording=0\ndvr_file=" CLIP2 "\nstate=stopped\n", "Recording stopped", 0},
        /* the worker's last word did not reach a full /data */
        {"recording=1\ndvr_file=" CLIP2 "\nstate=recording\n", NULL, 1},
        {"recording=1\ndvr_file=" CLIP2 "\nsegment=1\nstate=rollover\n", NULL, 1},
        {"recording=0\ndvr_file=" CLIP2 "\nstate=recording\n", NULL, 1},
        {"recording=1\ndvr_file=" CLIP2 "\nstate=saved\n", NULL, 1},
        {"recording=0\ndvr_file=\nstate=starting\n", NULL, 1},
        {"recording=0\ndvr_file=\nstate=saved\n", NULL, 1},
        {"recording=0\ndvr_file=" CLIP2 "\n", NULL, 1},
        {"recording=0\ndvr_file=" CLIP2 "\nstate=\n", NULL, 1},
        {"", NULL, 1},
        {NULL, NULL, 1}, /* no file at all */
        {"recording=0\ndvr_file=" CLIP2 "\nstate=error:no file\n", "Recording stopped: no file", 1},
        {"recording=0\ndvr_file=" CLIP2 "\nstate=error:bad file\n", "Recording stopped: bad file", 1},
        {"recording=1\ndvr_file=" CLIP2 "\nstate=error:write\n", "Recording stopped: write", 1},
    };
    for (int tool = TOOL_MP4; tool <= TOOL_DJI; tool++)
        for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
            const char *shown = cases[i].shown ? cases[i].shown : "Recording stopped. Save unconfirmed.";
            reset();
            record_start(&ic, tool);
            poll_after(10);
            CHECK(worker == proc.pid);
            command("stop\n");
            poll_after(100);
            if (cases[i].text)
                fs_write("avc.status", cases[i].text);
            else
                (void)fake_unlink(P("avc.status"));
            worker_exits(0);
            poll_after(200);
            if (strcmp(notice(), shown) || dvr_notice_bad != cases[i].bad) {
                fprintf(stderr, "tool %d case %u: notice '%s'\n", tool, i, notice());
                CHECK(0);
            }
            CHECK(strlen(notice()) <= 40);
            /* what the PC app reads after it: the same, and never that a recording still runs */
            if (!cases[i].shown)
                CHECK(fs_holds("avc.status", UNCONFIRMED));
            else if (!strncmp(cases[i].text, "recording=1", 11))
                CHECK(!fs_exists("avc.status"));
            else
                CHECK(fs_holds("avc.status", cases[i].text));
            poll_after(1000);
            CHECK(!worker && !svc_busy() && proc.spawns == 1 && !fs_exists("avc.request")); /* nothing follows */
        }
}

/* The name in avc.status after a file was closed (n3_avc.h): never that of a file that was removed. */
static void test_status_names_only_files_that_stay(void) {
    memset(&enc, 0, sizeof enc);
    strcpy(enc.path, CLIP1); /* no picture at all */
    avc_path_closed(0);
    CHECK(!enc.path[0] && !enc.last_kept[0]);
    strcpy(enc.path, CLIP1);
    avc_path_closed(1);
    CHECK(!strcmp(enc.path, CLIP1) && !strcmp(enc.last_kept, CLIP1));
    strcpy(enc.path, CLIP2); /* the next file stayed empty */
    avc_path_closed(0);
    CHECK(!strcmp(enc.path, CLIP1) && !strcmp(enc.last_kept, CLIP1));
    strcpy(enc.path, CLIP2);
    avc_path_closed(1);
    CHECK(!strcmp(enc.path, CLIP2) && !strcmp(enc.last_kept, CLIP2));
    memset(&enc, 0, sizeof enc);
}

static void test_mp4_start_record_rollover_stop(void) {
    start_mp4("1");
    worker_status(1, CLIP1, 0, "recording");
    for (int s = 0; s < 20; s++) { /* heartbeat every second */
        advance_ms(1000);
        worker_status(1, CLIP1, 0, "recording");
        dvr_poll(&ic);
    }
    CHECK(worker == proc.pid && !term_sent && proc.terms == 0 && proc.kills == 0 && !notice()[0]);
    /* Rollover to the next file is shown once. */
    advance_ms(1000);
    worker_status(1, CLIP2, 1, "rollover");
    dvr_poll(&ic);
    CHECK(!strcmp(notice(), "New file N3_0002.mp4") && !dvr_notice_bad && seen_segment == 1);
    for (int s = 0; s < 5; s++) {
        advance_ms(1000);
        worker_status(1, CLIP2, 1, "recording");
        dvr_poll(&ic);
    }
    CHECK(!notice()[0]); /* shown for 4 s, not repeated */
    /* The pilot stops: the request goes, the worker finishes the file and exits 0. */
    command("stop\n");
    poll_after(100);
    CHECK(user_stop && !fs_exists("avc.request") && !fs_exists("dvr.request"));
    CHECK(worker == proc.pid);
    worker_status(0, CLIP2, 1, "saved");
    worker_exits(0);
    poll_after(100);
    CHECK(worker == 0 && proc.reaped);
    CHECK(!strcmp(notice(), "Saved N3_0002.mp4") && !dvr_notice_bad);
    CHECK(proc.terms == 0 && proc.kills == 0 && proc.spawns == 1);
    poll_after(3000);
    CHECK(proc.stray_signals == 0 && proc.spawns == 1 && fs_open_fds() == 0);
}

static void test_worker_crash_is_shown_and_nothing_follows(void) {
    start_mp4("1");
    for (int s = 0; s < 3; s++) {
        advance_ms(1000);
        worker_status(1, CLIP1, 0, "recording");
        dvr_poll(&ic);
    }
    worker_dies(SIGSEGV); /* avc.status still says state=recording */
    poll_after(500);
    CHECK(worker == 0 && proc.reaped && !fs_exists("avc.status") && !fs_exists("avc.request"));
    CHECK(!strcmp(notice(), "Recording stopped") && dvr_notice_bad);
    poll_after(300);
    CHECK(proc.spawns == 1 && !worker && !svc_busy() && proc.terms == 0 && proc.kills == 0);
    command("start\n"); /* the pilot can start again */
    poll_after(100);
    CHECK(proc.spawns == 2);
}

/* avc.status still has the reason the worker ended with: the PC app reads it a little later than we do. */
static int status_says(const char *want) {
    char state[48] = "", file[40] = "";
    unsigned segment = 0;
    int active = 1;
    return avc_status_read(&active, state, sizeof state, &segment, file, sizeof file) && !active && !strcmp(state, want);
}
static void test_worker_failure_causes(void) {
    static const struct {
        int code, sig, active;
        const char *state, *shown;
        int kept; /* its avc.status */
    } cases[] = {
        {1, 0, 0, "error:storage", "Recording failed: storage", 1},
        {1, 0, 0, "error:encoder", "Recording failed: encoder", 1},
        {1, 0, 0, "error:no access", "Restart the goggles to record", 1},
        {0, 0, 0, "error:storage full", "Recording stopped: storage full", 1},
        {1, 0, 1, "error:storage", "Recording failed: storage", 0}, /* not its last word: it still says that it records */
        {1, 0, 0, "recording", "Recording stopped", 0},
        {0, SIGSEGV, 0, "recording", "Recording stopped", 0},
        {0, SIGSEGV, 1, "recording", "Recording stopped", 0},
        {0, SIGKILL, 1, "recording", "Recording stopped", 0}, /* kill -9 by someone else */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        reset();
        start_mp4("1");
        advance_ms(1000);
        worker_status(1, CLIP1, 0, "recording");
        dvr_poll(&ic);
        worker_status(cases[i].active, CLIP1, 0, cases[i].state);
        if (cases[i].sig)
            worker_dies(cases[i].sig);
        else
            worker_exits(cases[i].code);
        poll_after(300);
        if (strcmp(notice(), cases[i].shown)) {
            fprintf(stderr, "case %u: notice '%s', expected '%s'\n", i, notice(), cases[i].shown);
            CHECK(0);
        }
        CHECK(worker == 0 && dvr_notice_bad && proc.spawns == 1 && !svc_busy());
        CHECK(!fs_exists("avc.request") && fs_exists("avc.status") == cases[i].kept);
        CHECK(!cases[i].kept || status_says(cases[i].state));
        CHECK(proc.terms == 0 && proc.kills == 0);
    }
    /* ended by the watchdog: whatever it says after that is not kept */
    reset();
    start_mp4("1");
    worker_status(1, CLIP1, 0, "recording");
    for (int k = 0; k < 30 && !proc.terms; k++)
        poll_after(1000);
    CHECK(proc.terms == 1 && worker == proc.pid);
    worker_status(0, CLIP1, 0, "error:write");
    worker_exits(1);
    poll_after(300);
    CHECK(!worker && !strcmp(notice(), "Recording stalled") && !fs_exists("avc.status"));
}

static void test_spawn_failure_is_shown(void) {
    proc.spawn_error = EAGAIN;
    record_start(&ic, TOOL_MP4);
    CHECK(proc.spawns == 1 && svc_busy() && worker == 0);
    poll_after(10);
    CHECK(worker == 0 && !svc_busy() && !fs_exists("avc.request"));
    CHECK(!strcmp(notice(), "Recording failed") && dvr_notice_bad);
    /* the same for DJI's recorder: our own is tried once */
    reset();
    proc.spawn_error = EAGAIN;
    command("start\n");
    dvr_poll(&ic);
    poll_after(10);
    CHECK(proc.spawns == 2 && !strcmp(proc.argv[1], "--avc") && !strcmp(notice(), "Using our own recorder"));
    poll_after(10);
    CHECK(proc.spawns == 2 && !worker && !svc_busy() && !strcmp(notice(), "Recording failed"));
}

static void test_stop_while_the_worker_spawns(void) {
    record_start(&ic, TOOL_MP4);
    CHECK(proc.spawns == 1 && svc_busy() && worker == 0);
    record_control(&ic, 0); /* stopped before the spawn result is collected */
    CHECK(user_stop && !fs_exists("avc.request"));
    poll_after(10);
    CHECK(worker == proc.pid && !svc_busy()); /* adopted only so it can be reaped */
    worker_status(0, CLIP1, 0, "stopped");
    worker_exits(0);
    poll_after(200);
    CHECK(worker == 0 && proc.reaped && proc.spawns == 1 && proc.terms == 0);
}

static void test_user_stop_then_crash_is_not_restarted(void) {
    start_mp4("1");
    command("stop\n");
    poll_after(200);
    worker_dies(SIGSEGV);
    poll_after(200);
    CHECK(worker == 0 && !strcmp(notice(), "Recording stopped") && proc.spawns == 1);
}

static void test_frozen_worker_is_killed(void) {
    ic.aspect_16_9 = 0;
    start_mp4("0");
    worker_status(1, CLIP1, 0, "recording"); /* one heartbeat, then it hangs in SD I/O */
    int term_k = 0, kill_k = 0, k;
    for (k = 1; k <= 30 && worker; k++) {
        advance_ms(1000);
        dvr_poll(&ic);
        if (proc.terms && !term_k) {
            term_k = k;
            CHECK(term_sent && !strcmp(notice(), "Recording stalled") && dvr_notice_bad);
        }
        if (proc.kills && !kill_k)
            kill_k = k;
    }
    /* The heartbeat is first seen at the first 1 s check; 7 s later it has kept its mtime
     * for more than 6 s of monotonic time. */
    CHECK(term_k == AVC_STATUS_STALE_S + 2);
    CHECK(kill_k == term_k + 4);             /* SIGTERM ignored: SIGKILL once more than 3 s passed */
    CHECK(proc.terms == 1 && proc.kills == 1 && proc.stray_signals == 0);
    CHECK(worker == 0 && proc.reaped && k - 1 == kill_k + 1);
    CHECK(!strcmp(notice(), "Recording stalled") && dvr_notice_bad);
    CHECK(proc.spawns == 1 && !fs_exists("avc.status") && !fs_exists("avc.request"));
}

static void test_silent_worker_is_stopped_after_the_first_status_wait(void) {
    proc.honours_term = 1;
    start_mp4("1");
    int term_k = 0, k;
    for (k = 1; k <= 30 && worker; k++) { /* never writes avc.status (encoder start hangs) */
        advance_ms(1000);
        dvr_poll(&ic);
        if (proc.terms && !term_k)
            term_k = k;
    }
    CHECK(term_k == (int)(AVC_FIRST_STATUS_US / 1000000ULL) + 1); /* more than 8 s without a first status */
    CHECK(proc.kills == 0 && worker == 0 && k - 1 == term_k + 1);
    CHECK(!strcmp(notice(), "Recording stalled") && proc.spawns == 1);
}

static void test_capture_gap_up_to_the_limit_is_tolerated(void) {
    start_mp4("1");
    worker_status(1, CLIP1, 0, "recording");
    for (int k = 1; k <= AVC_STATUS_STALE_S; k++) { /* 6 s without a fresh heartbeat */
        advance_ms(1000);
        dvr_poll(&ic);
    }
    CHECK(proc.terms == 0);
    for (int k = 0; k < 15; k++) { /* the heartbeat returns just in time */
        advance_ms(1000);
        worker_status(1, CLIP1, 0, "recording");
        dvr_poll(&ic);
    }
    CHECK(proc.terms == 0 && proc.kills == 0 && worker == proc.pid && !term_sent);
}

static void test_no_sd_card(void) {
    sd_present = 0;
    command("start\n");
    dvr_poll(&ic);
    CHECK(!strcmp(notice(), "No SD card, not recording") && dvr_notice_bad);
    CHECK(proc.spawns == 0 && !fs_exists("avc.request") && !fs_exists("dvr.request"));
    sd_present = 1;
}

/* ---- DJI's recorder first, then our own ---- */
#define CLIP_DJI "/mnt/media_rw/sdcard0/DCIM/100MEDIA/DJI_0042.MOV"
static int spawned(int n, const char *tool) { /* the n-th process is this program */
    return proc.spawns == n && !strcmp(proc.argv[0], "n3_avc") && !strcmp(proc.argv[1], tool);
}
static void start_dji(void) {
    command("start\n");
    dvr_poll(&ic);
    CHECK(spawned(1, "--djirec") && fs_exists("avc.request") && !strcmp(notice(), "Starting the recorder"));
    poll_after(10);
    CHECK(worker == proc.pid && rec_seconds(now_us()) == -2);
}
static void dji_records(int seconds) {
    worker_status(0, "", 0, "starting");
    poll_after(1000);
    CHECK(rec_seconds(now_us()) == -2);
    worker_status(1, CLIP_DJI, 0, "recording");
    poll_after(200); /* asked five times a second until it records */
    CHECK(rec_seconds(now_us()) == 0);
    for (int i = 0; i < seconds; i++) {
        advance_ms(1000);
        worker_status(1, CLIP_DJI, 0, "recording");
        dvr_poll(&ic);
    }
    CHECK(rec_seconds(now_us()) == seconds && !proc.terms);
}
static void own_mp4_runs(int n, const char *shown) {
    CHECK(spawned(n, "--avc") && fs_exists("avc.request") && !strcmp(notice(), shown) && dvr_notice_bad);
    CHECK(!fs_exists("avc.status")); /* what DJI's worker said is not the state of this one */
    poll_after(10);
    CHECK(worker == proc.pid && rec_seconds(now_us()) == 0);
    /* and nothing after that */
    worker_status(0, CLIP1, 0, "error:encoder");
    worker_exits(1);
    poll_after(300);
    CHECK(!strcmp(notice(), "Recording failed: encoder") && !svc_busy() && proc.spawns == n);
    CHECK(status_says("error:encoder"));
}

static void test_dji_record_and_stop(void) {
    start_dji();
    dji_records(5);
    /* DJI's file split: said, and the clock goes on */
    worker_status(1, "/mnt/media_rw/sdcard0/DCIM/100MEDIA/DJI_0043.MOV", 1, "recording");
    poll_after(1000);
    CHECK(!strcmp(notice(), "New file DJI_0043.MOV") && rec_seconds(now_us()) == 6);
    command("stop\n");
    poll_after(100);
    CHECK(!fs_exists("avc.request"));
    worker_status(0, "/mnt/media_rw/sdcard0/DCIM/100MEDIA/DJI_0043.MOV", 1, "saved");
    worker_exits(0);
    poll_after(700);
    CHECK(worker == 0 && !strcmp(notice(), "Saved DJI_0043.MOV") && !dvr_notice_bad && proc.spawns == 1);
    CHECK(rec_seconds(now_us()) == -1 && fs_open_fds() == 0);
}

static void test_dji_exit_codes(void) {
    static const struct {
        int code;
        const char *state, *shown;
        int own; /* our MP4 recorder follows */
    } cases[] = {
        {0, "error:no card", "Recording stopped: no card", 0},
        {0, "error:storage full", "Recording stopped: storage full", 0},
        {1, "error:stopped", "Using our own recorder", 1},
        {0, "stopped", "Recording stopped", 0},
        {3, "error:no answer", "Using our own recorder", 1},
        {3, "error:not allowed", "Using our own recorder", 1},
        {3, "error:service off", "Using our own recorder", 1},
        {1, "error:recorder lost", "Using our own recorder", 1},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        reset();
        start_dji();
        worker_status(0, "", 0, cases[i].state);
        worker_exits(cases[i].code);
        poll_after(300);
        if (strcmp(notice(), cases[i].shown)) {
            fprintf(stderr, "case %u: notice '%s', expected '%s'\n", i, notice(), cases[i].shown);
            CHECK(0);
        }
        CHECK(strlen(notice()) <= 40);
        if (cases[i].own)
            own_mp4_runs(2, cases[i].shown);
        else
            CHECK(!worker && proc.spawns == 1 && !fs_exists("avc.request"));
    }
    /* a session started by the PC may not use the card: our recorder finds that out */
    reset();
    start_dji();
    worker_status(0, "", 0, "error:not allowed");
    worker_exits(3);
    poll_after(300);
    poll_after(10);
    worker_status(0, "", 0, "error:no access");
    worker_exits(1);
    poll_after(300);
    CHECK(!worker && !strcmp(notice(), "Restart the goggles to record") && proc.spawns == 2);
}

/* DJI's worker writes no avc.status any more, and ends properly when it is told to: our own recorder goes on. */
static void test_dji_stalled_worker_that_obeys_is_replaced(void) {
    for (int stop = 0; stop < 2; stop++) {
        reset();
        start_dji();
        dji_records(3);
        proc.honours_term = stop ? 0 : 2;
        for (int k = 0; k < 30 && !proc.terms; k++)
            poll_after(1000);
        CHECK(proc.terms == 1 && !strcmp(notice(), "Recording stalled, restarting"));
        if (stop) { /* the pilot's stop wins */
            command("stop\n");
            poll_after(10);
            worker_exits(0);
        }
        poll_after(300);
        if (stop) {
            poll_after(1000);
            CHECK(!worker && !svc_busy() && proc.spawns == 1);
        } else
            own_mp4_runs(2, "Using our own recorder");
    }
}

/* Nothing can take over: the pilot is told that nothing records. */
static void test_dji_failed_and_ours_does_not_start(void) {
    start_dji();
    worker_status(0, "", 0, "error:no answer");
    worker_exits(3);
    full = 1;
    poll_after(300);
    CHECK(!worker && !svc_busy() && proc.spawns == 1 && dvr_notice_bad && !strcmp(notice(), "Recording failed"));
}

/* Up to the moment where --djirec-stop runs. how: 0 exit 1, 1 killed by someone, 2 it froze */
static void dji_lost(int how) {
    start_dji();
    dji_records(3);
    fs_write("djirec.active", "boot\n" CLIP_DJI "\n");
    if (how == 2) {
        for (int k = 0; k < 30 && proc.spawns == 1; k++)
            poll_after(1000);
        CHECK(proc.terms == 1 && proc.kills == 1);
    } else {
        if (how)
            worker_dies(SIGKILL);
        else
            worker_exits(1);
        poll_after(300);
    }
    CHECK(!worker && spawned(2, "--djirec-stop") && !fs_exists("avc.request") && !fs_exists("avc.status"));
    CHECK(!strcmp(notice(), "Recording stopped, restarting"));
    poll_after(10);
    CHECK(worker == proc.pid && rec_seconds(now_us()) == -2);
}

static void test_dji_lost_worker_is_ended_before_ours_starts(void) {
    for (int how = 0; how < 3; how++) {
        reset();
        dji_lost(how);
        for (int k = 0; k < 11; k++) /* it may take its 12 s: it has its own alarm and writes no avc.status */
            poll_after(1000);
        CHECK(worker == proc.pid && proc.spawns == 2 && proc.terms == (how == 2) && proc.kills == (how == 2));
        (void)fake_unlink(P("djirec.active"));
        worker_exits(0);
        poll_after(300);
        own_mp4_runs(3, "Using our own recorder");
    }
    /* DJI's recording could not be ended: never a second recorder beside it */
    reset();
    dji_lost(1);
    worker_dies(14);
    poll_after(300);
    CHECK(!worker && proc.spawns == 2 && !strcmp(notice(), "Recording failed, restart the goggles"));
    CHECK(rec_seconds(now_us()) == -1);
    /* DJI may still record, so the worker's own last word is not the end of it */
    for (int stop = 0; stop < 2; stop++) {
        reset();
        start_dji();
        dji_records(2);
        fs_write("djirec.active", "boot\n");
        if (stop) {
            command("stop\n");
            poll_after(100);
        }
        worker_status(0, CLIP_DJI, 0, "error:recorder lost");
        worker_exits(1);
        poll_after(300);
        CHECK(spawned(2, "--djirec-stop") && !fs_exists("avc.status"));
    }
    /* the same when it could not be started */
    reset();
    start_dji();
    fs_write("djirec.active", "boot\n");
    proc.spawn_error = EAGAIN;
    worker_exits(1);
    poll_after(300);
    poll_after(10);
    CHECK(!worker && proc.spawns == 2 && !strcmp(notice(), "Recording failed, restart the goggles"));
}

/* A recording of DJI's that could not be ended: its worker takes over the marker itself. */
static void test_dji_left_over_does_not_block_the_next(void) {
    fs_write("djirec.active", "boot\n");
    start_dji();
}

static void test_dji_user_stop_wins_at_every_step(void) {
    /* before the spawn result */
    command("start\n");
    dvr_poll(&ic);
    record_control(&ic, 0);
    poll_after(10);
    CHECK(worker == proc.pid && !fs_exists("avc.request"));
    worker_status(0, "", 0, "stopped");
    worker_exits(0);
    poll_after(300);
    CHECK(!worker && proc.spawns == 1 && !strcmp(notice(), "Recording stopped") && !dvr_notice_bad);
    /* while it starts: whatever the worker answers then */
    for (int code = 0; code <= 3; code++) {
        reset();
        start_dji();
        command("stop\n");
        poll_after(100);
        worker_status(0, "", 0, code ? "error:recorder lost" : "stopped");
        worker_exits(code);
        poll_after(300);
        CHECK(!worker && proc.spawns == 1 && !strcmp(notice(), code ? "Recording failed: recorder lost" : "Recording stopped"));
        CHECK(dvr_notice_bad == !!code && status_says(code ? "error:recorder lost" : "stopped"));
    }
    /* the worker is killed after the stop: DJI's recording is still ended, and nothing follows */
    reset();
    start_dji();
    dji_records(2);
    fs_write("djirec.active", "boot\n");
    command("stop\n");
    poll_after(100);
    worker_dies(SIGKILL);
    poll_after(300);
    CHECK(spawned(2, "--djirec-stop") && !strcmp(notice(), "Closing the recording"));
    poll_after(10);
    CHECK(worker == proc.pid && rec_seconds(now_us()) == -1);
    (void)fake_unlink(P("djirec.active"));
    worker_exits(0);
    poll_after(300);
    CHECK(!worker && proc.spawns == 2 && !strcmp(notice(), "Recording stopped"));
    /* while --djirec-stop is started, and while it runs */
    for (int late = 0; late < 2; late++) {
        reset();
        start_dji();
        fs_write("djirec.active", "boot\n");
        worker_exits(1);
        poll_after(300);
        if (late)
            poll_after(500);
        record_control(&ic, 0);
        poll_after(500);
        CHECK(worker == proc.pid && proc.spawns == 2 && !proc.terms); /* it goes on */
        (void)fake_unlink(P("djirec.active"));
        worker_exits(0);
        poll_after(300);
        CHECK(!worker && proc.spawns == 2 && !strcmp(notice(), "Recording stopped"));
    }
    /* while our own recorder is started, and while it records */
    for (int late = 0; late < 2; late++) {
        reset();
        start_dji();
        worker_exits(3);
        poll_after(300);
        CHECK(spawned(2, "--avc"));
        if (late)
            poll_after(500);
        command("stop\n");
        poll_after(500);
        if (!late)
            poll_after(100); /* read once the spawn is collected */
        CHECK(worker == proc.pid && !fs_exists("avc.request"));
        worker_status(0, CLIP1, 0, "error:encoder");
        worker_exits(1);
        poll_after(300);
        CHECK(!worker && proc.spawns == 2);
    }
}

/* DJI's recorder said that it recorded, and there is no clip (issue 81). */
static void test_dji_recorded_nothing(void) {
    static const char *const causes[] = {"no file", "empty file", "no data", "bad file", "stalled"};
    for (unsigned i = 0; i < sizeof causes / sizeof *causes; i++) {
        char state[48], shown[64];
        snprintf(state, sizeof state, "error:%s", causes[i]);
        snprintf(shown, sizeof shown, "Recording failed: %s", causes[i]);
        CHECK(strlen(shown) <= 40);
        /* seen while it records: ours goes on */
        reset();
        start_dji();
        dji_records(4);
        worker_status(0, CLIP_DJI, 0, state);
        worker_exits(1);
        poll_after(300);
        own_mp4_runs(2, "Using our own recorder");
        /* seen when the pilot has stopped it: said in red, never "Saved", and nothing starts */
        reset();
        start_dji();
        dji_records(2);
        command("stop\n");
        poll_after(100);
        worker_status(0, CLIP_DJI, 0, state);
        worker_exits(1);
        poll_after(300);
        CHECK(!worker && proc.spawns == 1 && !fs_exists("avc.request") && status_says(state));
        CHECK(!strcmp(notice(), shown) && dvr_notice_bad);
        poll_after(5000);
        CHECK(proc.spawns == 1 && !dvr_notice_text() && status_says(state));
        /* killed after the stop, with "recording" as its last word: that never stays */
        reset();
        start_dji();
        dji_records(2);
        command("stop\n");
        poll_after(100);
        worker_dies(i % 2 ? SIGKILL : SIGSEGV);
        poll_after(300);
        CHECK(!worker && proc.spawns == 1 && !fs_exists("avc.status"));
    }
    /* the worker was lost, and --djirec-stop finds no clip: exit code 2 */
    for (int stop = 0; stop < 2; stop++) {
        reset();
        dji_lost(1);
        if (stop)
            record_control(&ic, 0);
        (void)fake_unlink(P("djirec.active"));
        worker_exits(2);
        poll_after(300);
        if (stop)
            CHECK(!worker && proc.spawns == 2 && !strcmp(notice(), "Recording failed") && dvr_notice_bad);
        else
            own_mp4_runs(3, "Using our own recorder");
    }
    /* the end of Analog shows nothing red */
    reset();
    start_dji();
    dji_records(2);
    record_control(&ic, 0);
    g_stop = 1;
    worker_status(0, CLIP_DJI, 0, "error:no file");
    worker_exits(1);
    poll_after(300);
    CHECK(!worker && proc.spawns == 1 && !dvr_notice_bad);
}

static void test_dji_no_fallback_without_card_or_session(void) {
    start_dji();
    sd_present = 0;
    worker_status(0, "", 0, "error:recorder lost");
    worker_exits(1);
    poll_after(300);
    CHECK(!worker && proc.spawns == 1 && !strcmp(notice(), "Recording stopped: no card") && status_says("error:recorder lost"));
    reset();
    start_dji();
    g_stop = 1;
    worker_exits(3);
    poll_after(300);
    CHECK(!worker && proc.spawns == 1);
}

/* Nothing picks another recorder, also not the formats an older PC app names. */
static void test_every_start_is_djis_recorder(void) {
    static const char *const asked[] = {"start\n", "toggle\n", "start auto\n", "toggle auto\n", "start dji\n",
                                        "start mp4\n", "start mp4-osd\n", "start avi\n"};
    for (unsigned i = 0; i < sizeof asked / sizeof *asked; i++) {
        reset();
        command(asked[i]);
        dvr_poll(&ic);
        CHECK(spawned(1, "--djirec") && !proc.argv[2][0]);
    }
    reset();
    record_control(&ic, 1); /* the Record tile */
    CHECK(spawned(1, "--djirec"));
}

/* ---- UI guard lease (guard_alive) ---- */
static void guard_attach(const char *token) {
    fs_write("analog-on", token);
    fs_write("analog-ack", token);
    advance_ms(500);
    CHECK(guard_alive() == 1 && guard_on && lease_lock_fd >= 0 && fs_locks("analog-on") == 1);
}

static void test_guard_attach_refresh_and_loss(void) {
    CHECK(guard_alive() == 1 && !guard_on && lease_lock_fd < 0); /* legacy session: no lease */
    fs_write("analog-on", "lease-1\n");
    advance_ms(500);
    CHECK(guard_alive() == 1 && !guard_on); /* lease without an answer */
    fs_write("analog-ack", "lease-0\n");
    advance_ms(500);
    CHECK(guard_alive() == 1 && !guard_on); /* an answer to another lease */
    fs_write("analog-ack", "lease-1\n");
    advance_ms(100);
    CHECK(guard_alive() == 1 && !guard_on); /* checked every 0.5 s only */
    time_t leased = fs_mtime("analog-on");
    advance_ms(400);
    CHECK(guard_alive() == 1 && guard_on);
    CHECK(lease_lock_fd >= 0 && fs_locks("analog-on") == 1 && fs_open_fds() == 1);
    CHECK(fs_mtime("analog-on") > leased); /* the renderer keeps the lease fresh */
    for (int i = 0; i < 20; i++) {         /* the menu answers: guarded, lock taken once */
        advance_ms(500);
        fs_touch("analog-ack");
        CHECK(guard_alive() == 1);
    }
    CHECK(fs_locks("analog-on") == 1 && fs_total_locks() == 1 && fs_open_fds() == 1);
    CHECK(fs_mtime("analog-on") == fake_time(NULL));
    /* The menu stops answering: lost once the answer kept its mtime for more than 3 s
     * of monotonic time (the 0.5 s check period rounds that up to 3.5 s). */
    const uint64_t acked_us = ack_watch.changed_us;
    int alive;
    do {
        advance_ms(500);
        alive = guard_alive();
        CHECK(!alive || mono_us - acked_us <= GUARD_ACK_STALE_US);
    } while (alive);
    CHECK(ack_watch.changed_us == acked_us && mono_us - acked_us == GUARD_ACK_STALE_US + 500000);
    CHECK(guard_alive() == 1); /* inside the 0.5 s period the last verdict is not repeated... */
    advance_ms(500);
    CHECK(guard_alive() == 0); /* ...but the next check finds it still lost */
}

static void test_guard_lost_without_ack_or_lease(void) {
    guard_attach("lease-2\n");
    (void)fake_unlink(P("analog-ack")); /* the menu went away */
    advance_ms(500);
    CHECK(guard_alive() == 0);
    reset();
    guard_attach("lease-3\n");
    (void)fake_unlink(P("analog-on")); /* the lease can't be refreshed any more */
    advance_ms(500);
    fs_touch("analog-ack");
    CHECK(guard_alive() == 0);
    CHECK(lease_lock_fd < 0 && fs_total_locks() == 0 && fs_open_fds() == 0);
}

static void test_guard_handoff_for_sparrow2_reset(void) {
    guard_attach("lease-4\n");
    fs_write("guard_handoff", "");
    advance_ms(500);
    CHECK(guard_alive() == 1 && !guard_on && lease_lock_fd < 0);
    CHECK(fs_total_locks() == 0 && fs_open_fds() == 0); /* the menu guard may bring the UI back */
    for (int i = 0; i < 12; i++) {                      /* UI down for the reset: a stale ack is expected */
        advance_ms(500);
        CHECK(guard_alive() == 1 && !guard_on);
    }
    CHECK(fake_time(NULL) - fs_mtime("analog-ack") > 3 && fs_total_locks() == 0);
    /* The launcher brings the UI back with a new lease; the menu answers it. */
    (void)fake_unlink(P("guard_handoff"));
    fs_replace("analog-on", "lease-5\n");
    advance_ms(500);
    CHECK(guard_alive() == 1 && !guard_on); /* the old answer does not match */
    fs_write("analog-ack", "lease-5\n");
    advance_ms(500);
    CHECK(guard_alive() == 1 && guard_on && fs_locks("analog-on") == 1 && fs_total_locks() == 1);
}

static void test_guard_lock_is_best_effort_and_follows_a_new_lease(void) {
    flock_refused = 1; /* without the lock the menu guard goes by the lease mtime */
    fs_write("analog-on", "lease-6\n");
    fs_write("analog-ack", "lease-6\n");
    advance_ms(500);
    CHECK(guard_alive() == 1 && guard_on && lease_lock_fd < 0 && fs_open_fds() == 0);
    flock_refused = 0; /* retried at every check until taken */
    advance_ms(500);
    fs_touch("analog-ack");
    CHECK(guard_alive() == 1 && lease_lock_fd >= 0 && fs_locks("analog-on") == 1);
    fs_replace("analog-on", "lease-6\n"); /* the launcher rewrote the lease: lock the new file */
    advance_ms(500);
    fs_touch("analog-ack");
    CHECK(guard_alive() == 1 && lease_lock_fd >= 0);
    CHECK(fs_locks("analog-on") == 1 && fs_total_locks() == 1 && fs_open_fds() == 1);
}

/* ---- Issue #27: staleness on the monotonic clock, MP4 clip numbers ---- */
static void test_mtime_watch_is_monotonic(void) {
    mtime_watch w;
    mtime_watch_reset(&w, 1000);
    CHECK(mtime_watch_age(&w, 100, 0, 7, 2000) == 0); /* first sighting */
    CHECK(mtime_watch_age(&w, 100, 0, 7, 2000 + GUARD_ACK_STALE_US) == GUARD_ACK_STALE_US);
    CHECK(mtime_watch_age(&w, 100, 0, 7, 2000 + GUARD_ACK_STALE_US + 1) > GUARD_ACK_STALE_US);
    /* Touched after the wall clock jumped an hour ahead: a change, so fresh again. */
    CHECK(mtime_watch_age(&w, 3700, 0, 7, 5000000) == 0);
    /* ...and back by two hours: an earlier mtime is a change as well. */
    CHECK(mtime_watch_age(&w, 3700 - 7200, 0, 7, 6000000) == 0);
    CHECK(mtime_watch_age(&w, 3700 - 7200, 0, 7, 6000000 + AVC_STATUS_STALE_S * 1000000ULL) ==
          AVC_STATUS_STALE_S * 1000000ULL);
    CHECK(avc_watchdog_due(1, mtime_watch_age(&w, 3700 - 7200, 0, 7, 6000001 + AVC_STATUS_STALE_S * 1000000ULL), 0));
    /* Within the same second: nanoseconds or a new inode (renamed into place) count. */
    CHECK(mtime_watch_age(&w, 3700 - 7200, 1, 7, 20000000) == 0);
    CHECK(mtime_watch_age(&w, 3700 - 7200, 1, 8, 21000000) == 0);
    CHECK(mtime_watch_age(&w, 3700 - 7200, 1, 8, 22000000) == 1000000);
    /* A reset (new worker, guard attached) starts over at the next sighting. */
    mtime_watch_reset(&w, 30000000);
    CHECK(mtime_watch_age(&w, 3700 - 7200, 1, 8, 30000500) == 0);
}

static void test_watchdog_ignores_wall_clock_steps(void) {
    proc.honours_term = 1;
    start_mp4("1");
    for (int k = 1; k <= 12; k++) { /* healthy worker: a heartbeat every second */
        advance_ms(1000);
        worker_status(1, CLIP1, 0, "recording");
        if (k == 4)
            wall_offset += 3600; /* stepped ahead between the heartbeat and the check */
        dvr_poll(&ic);
        CHECK(proc.terms == 0 && worker == proc.pid && !term_sent);
    }
    /* Stepped back two hours, one more heartbeat, then the worker hangs: by the wall
     * clock that heartbeat never ages past 6 s, yet the watchdog still fires on time. */
    wall_offset -= 7200;
    worker_status(1, CLIP1, 0, "recording");
    int term_k = 0;
    for (int k = 1; k <= 30 && !term_k; k++) {
        advance_ms(1000);
        dvr_poll(&ic);
        if (proc.terms)
            term_k = k;
    }
    CHECK(term_k == AVC_STATUS_STALE_S + 2 && term_sent);
    CHECK(!strcmp(notice(), "Recording stalled"));
}

static void test_guard_ignores_wall_clock_steps(void) {
    guard_attach("lease-7\n");
    for (int i = 0; i < 16; i++) { /* the menu answers every 0.5 s */
        advance_ms(500);
        fs_touch("analog-ack");
        if (i == 5)
            wall_offset += 3600; /* the ack is now an hour "old" by the wall clock */
        if (i == 11)
            wall_offset -= 7200;
        CHECK(guard_alive() == 1 && guard_on);
    }
    /* Stepped back after the last answer, then the menu stops answering. */
    wall_offset -= 3600;
    int checks = 0, alive;
    do {
        advance_ms(500);
        alive = guard_alive();
    } while (alive && ++checks < 40);
    CHECK(!alive && mono_us - ack_watch.changed_us == GUARD_ACK_STALE_US + 500000);
}

/* What avc_open() does after reading the folder: O_EXCL decides, taken[] stands in for it. */
static int slot_scan(int after_highest, const unsigned char *taken, int *tries) {
    const int first = avc_slot_first(after_highest);
    *tries = 0;
    for (int i = first; i; i = avc_slot_next(first, i)) {
        CHECK(i >= 1 && i <= AVC_SLOT_MAX);
        ++*tries;
        if (!taken[i])
            return i;
    }
    return 0;
}
static void test_clip_numbers_wrap_after_9999(void) {
    static unsigned char taken[AVC_SLOT_MAX + 1];
    int tries;
    CHECK(avc_slot_first(0) == 1 && avc_slot_first(1) == 1 && avc_slot_first(42) == 42);
    CHECK(avc_slot_first(AVC_SLOT_MAX) == AVC_SLOT_MAX && avc_slot_first(AVC_SLOT_MAX + 1) == 1);
    CHECK(avc_slot_next(1, AVC_SLOT_MAX) == 0 && avc_slot_next(5000, AVC_SLOT_MAX) == 1);
    CHECK(avc_slot_next(5000, 4999) == 0 && avc_slot_next(5000, 5000) == 5001);
    /* DJI_9999.MP4 present: the highest number + 1 is 10000, so the search starts at 0001. */
    memset(taken, 0, sizeof taken);
    taken[AVC_SLOT_MAX] = taken[1] = taken[2] = 1;
    CHECK(slot_scan(AVC_SLOT_MAX + 1, taken, &tries) == 3 && tries == 3);
    /* 9000..9999 and 0001..0010 taken: past 9999 the search wraps to the numbers below. */
    memset(taken, 0, sizeof taken);
    for (int i = 9000; i <= AVC_SLOT_MAX; i++)
        taken[i] = 1;
    for (int i = 1; i <= 10; i++)
        taken[i] = 1;
    CHECK(slot_scan(9000, taken, &tries) == 11 && tries == 1000 + 11);
    /* Only one number free, just below where the search starts. */
    memset(taken, 1, sizeof taken);
    taken[4999] = 0;
    CHECK(slot_scan(5000, taken, &tries) == 4999 && tries == AVC_SLOT_MAX);
    /* Every number taken: each one is tried once, then the search ends. */
    taken[4999] = 1;
    CHECK(slot_scan(5000, taken, &tries) == 0 && tries == AVC_SLOT_MAX);
    CHECK(slot_scan(1, taken, &tries) == 0 && tries == AVC_SLOT_MAX);
    /* Unchanged below 9999: the number after the highest one. */
    memset(taken, 0, sizeof taken);
    CHECK(slot_scan(43, taken, &tries) == 43 && tries == 1);
}

#define RUN(fn)                     \
    do {                            \
        reset();                    \
        fn();                       \
        printf("PASS %s\n", #fn);   \
        fflush(stdout);             \
        passed++;                   \
    } while (0)

int main(void) {
    int passed = 0;
    CHECK(!strcmp(DVR_DIR, TEST_DVR_DIR) && !strcmp(AVC_STATUS, TEST_DVR_DIR "avc.status"));
    RUN(test_watchdog_rule_and_status_parser);
    RUN(test_status_texts_that_the_pc_app_reads_too);
    RUN(test_status_bytes_that_the_pc_app_reads_too);
    RUN(test_an_unconfirmed_end_leaves_no_recording_behind);
    RUN(test_saved_is_only_what_the_worker_said_last);
    RUN(test_status_names_only_files_that_stay);
    RUN(test_mp4_start_record_rollover_stop);
    RUN(test_worker_crash_is_shown_and_nothing_follows);
    RUN(test_worker_failure_causes);
    RUN(test_spawn_failure_is_shown);
    RUN(test_stop_while_the_worker_spawns);
    RUN(test_user_stop_then_crash_is_not_restarted);
    RUN(test_frozen_worker_is_killed);
    RUN(test_silent_worker_is_stopped_after_the_first_status_wait);
    RUN(test_capture_gap_up_to_the_limit_is_tolerated);
    RUN(test_no_sd_card);
    RUN(test_dji_record_and_stop);
    RUN(test_dji_exit_codes);
    RUN(test_dji_lost_worker_is_ended_before_ours_starts);
    RUN(test_dji_stalled_worker_that_obeys_is_replaced);
    RUN(test_dji_failed_and_ours_does_not_start);
    RUN(test_dji_left_over_does_not_block_the_next);
    RUN(test_dji_user_stop_wins_at_every_step);
    RUN(test_dji_recorded_nothing);
    RUN(test_dji_no_fallback_without_card_or_session);
    RUN(test_every_start_is_djis_recorder);
    RUN(test_guard_attach_refresh_and_loss);
    RUN(test_guard_lost_without_ack_or_lease);
    RUN(test_guard_handoff_for_sparrow2_reset);
    RUN(test_guard_lock_is_best_effort_and_follows_a_new_lease);
    RUN(test_mtime_watch_is_monotonic);
    RUN(test_watchdog_ignores_wall_clock_steps);
    RUN(test_guard_ignores_wall_clock_steps);
    RUN(test_clip_numbers_wrap_after_9999);
    printf("n3_dvr: %d scenarios passed\n", passed);
    return 0;
}
