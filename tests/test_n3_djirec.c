/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of the client of DJI's recorder (n3_djirec.h): the real header against a model of the service.
 *
 * One fake clock. Every wait of the calling thread moves it, and each 0.1 s of it the watching thread has its turn, also
 * while a call into the service is blocked; so both threads run here in one, always in the same order. A run ends as the
 * process does, whatever the calling thread is doing then. Built and run by tests/test_n3_djirec.py. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#define O_NOFOLLOW 0
#define O_CLOEXEC 0
#endif

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

static uint64_t mono_us;
static uint64_t now_us(void) {
    return mono_us;
}
static int g_stop;
#define N3_AVC_TEST
#define N3_DJIREC_TEST
#include "n3_avc.h"
#include "n3_mov_fix.h"

/* ---- The goggles around the worker ---- */
#define SD "/mnt/media_rw/sdcard0/DCIM/100MEDIA/"
static struct {
    int card, room, su, opt_out, runs; /* runs: init.svc.dji_media_server */
    int request, parent;
    uint64_t stop_at, term_at, orphan_at, full_at, pause_at; /* the pilot's stop, SIGTERM, the renderer
                                                                   * dies, the card is full, the service is paused */
    uint64_t pulled_at;                                      /* the card is taken out */
    uint64_t killed_at;                                      /* kill -9 of the worker: DJI's recorder goes on */
} env;
static int sd_card_present(void) {
    return env.card;
}
static int dr_room(void) {
    return env.room;
}
static int dr_is_su(void) {
    return env.su;
}
static int dr_service_runs(void) {
    return env.runs;
}
static void dr_process(int watched) {
    (void)watched;
}

/* avc.status as the renderer sees it */
static struct {
    int active, writes, was_active;
    unsigned segment, frames, fixes;
    char file[160], state[48];
    uint64_t at, first_active;
} seen;
static void avc_status_put(int active, unsigned frames, const char *file, unsigned segment, const char *state);

/* djirec.active */
#define BOOT "0f0e0d0c-boot"
static struct {
    int exists, locked, fd, other_lock; /* other_lock: another process holds it */
    int full;                           /* no room for its text */
    unsigned ino, fd_ino;
    char text[512];
} mark;
enum { FD_MARK = 50, FD_BOOT = 51 };

/* ---- The model of dji_media_server's normal recorder ---- */
static struct {
    int there;                    /* the service answers */
    int status, next;             /* next status at due */
    uint64_t due, began;
    int number;                   /* of the last clip; 0: none yet */
    int same_name;                /* the next clip gets the name of the last one again */
    int64_t closed_ms, clip_ms;
    int starts, stops, gets, sets;
    int start_rc, busy_starts;    /* start answers start_rc; or -1005 this many times */
    int never;                    /* an accepted start does nothing */
    uint64_t block_connect, block_start, block_stop, close_us;
    uint64_t foreign_every;       /* someone stops it this long after each start */
    uint64_t split_at, dies_at, appears_at;
    int reached_client;
    int no_data;                  /* it says it records and writes nothing */
    uint64_t frozen_at;           /* from then on no length and no bytes are added */
    int time_late;                /* the length stays 0 until the file is closed */
    int no_file, empty_file, folder; /* what is there instead of the current clip */
    int only_head, locked;        /* a file without a picture; one that cannot be opened */
    int gone;                     /* number of an older clip that is not there */
    int gone_late;                /* the same, but only once DJI has gone on in the next one */
    int errors;                   /* error callbacks right after the start */
    int splits;                   /* more splits, each split_every after the one before */
    uint64_t split_every;
    int no_name;                  /* it records and never names a file on the card */
    int stat_errno;               /* the current clip cannot be asked, from .. to (0: always) */
    uint64_t stat_from, stat_to;
    int same_size;                /* bytes in the current clip, which never change */
    int late, late_times;         /* number of a clip that is not complete the first times it is looked at */
    int judged, verdict;          /* number of a clip, and what n3_mov_fix.h says about it */
    int late_errno, late_stat;    /* the late clip cannot be read then, instead of not being complete; after the split it
                                   * cannot be asked for either, this many times */
    int fails_before, fails_after; /* this many times no clip can be asked for (EIO): before the first start, and once
                                    * DJI's recorder is idle after it */
    int bad_start;                /* no_file and empty_file only count from this start on */
    int untouched;                /* it records, counts the time, names a clip that was there before, and never opens it */
    int made_again;               /* the clip is a new one under an old name: 1 another inode, 2 another time */
    uint64_t old_name_until;      /* until then it names the clip before the new one, and counts nothing */
    int no_idle_name;             /* before the first recording it names its placeholder, which is not on the card */
    int deleted;                  /* its last clip is gone before the start, and the name is free */
    /* What a look into the card's folders finds: extra_old, then `many` others, then its own from `first` on. */
    int first, extra_old, many;
    int loose_file;               /* a file next to 100MEDIA */
    int no_dcim;                  /* a new card */
    int small_letters;            /* the card has the names in small letters */
    int dir_errno, dir_where;     /* the look fails: opening DCIM, 1 opening 100MEDIA, 2 after the first name in it */
    int dir_times, dir_failed;    /* so often, 0 always; how often it did */
    int replaced, no_sample, saved_number;
    off_t saved_size;
    int long_names;
    uint64_t slow_dir;            /* each name takes this long */
} srv;
static int from_start(int what) {
    return what && srv.starts >= srv.bad_start;
}
enum { FIXES = 32 };
static struct {
    char path[FIXES][80];
    long long ms[FIXES];
    int n;
} fixed;
static int in_worker;
static jmp_buf process_end;
enum { KILLED = 99 }; /* what run_worker() gives instead of an exit code */

static void clip_name(char *out, size_t cap, int number) {
    if (number)
        snprintf(out, cap, SD "DJI_%04d.MOV", number);
    else
        snprintf(out, cap, "/blackbox/default.mov");
}
static int dr_watch(void);
static void dr_on_status(void *user, int id, int status);
static void dr_on_error(void *user, int id, int error);
static void dr_on_died(void *user);
static void srv_tell(int status) {
    srv.status = status;
    if (srv.reached_client) {
        dr_on_status(NULL, 3, 3); /* the stream's recorder never counts */
        dr_on_status(NULL, 0, status);
    }
}
static void server_step(void) {
    if (srv.appears_at && mono_us >= srv.appears_at) {
        srv.appears_at = 0;
        srv.there = srv.reached_client = 1;
        srv_tell(srv.status);
    }
    if (!srv.there)
        return;
    if (srv.dies_at && mono_us >= srv.dies_at) {
        srv.dies_at = 0;
        srv.there = srv.reached_client = 0;
        dr_on_died(NULL);
        return;
    }
    if (srv.status == 3) {
        if (!srv.no_data && (!srv.frozen_at || mono_us < srv.frozen_at))
            srv.clip_ms = (int64_t)((mono_us - srv.began) / 1000);
        if (srv.split_at && mono_us >= srv.split_at) {
            srv.split_at = srv.splits && srv.splits-- ? mono_us + srv.split_every : 0;
            srv.closed_ms += srv.clip_ms;
            srv.clip_ms = 0;
            srv.began = mono_us;
            srv.number++;
        }
        if (srv.foreign_every && !srv.due && mono_us - srv.began >= srv.foreign_every) {
            srv.next = 4;
            srv.due = mono_us;
        }
    }
    if (srv.due && mono_us >= srv.due) {
        const int now = srv.next;
        srv.due = 0;
        if (now == 2) {
            srv.next = 3;
            srv.due = mono_us + 1050000;
        } else if (now == 3) {
            srv.began = mono_us;
            srv.closed_ms = srv.clip_ms = 0;
            for (int i = 0; i < srv.errors; i++) {
                dr_on_error(NULL, 0, -100 - i);
                dr_on_error(NULL, 3, -999); /* the stream's recorder never counts */
            }
        } else if (now == 4) {
            srv.next = 1;
            srv.due = mono_us + srv.close_us;
        }
        srv_tell(now);
    }
}
static void pass(uint64_t us) {
    for (uint64_t end = mono_us + us; mono_us < end;) {
        mono_us += 10000;
        server_step();
        if (env.stop_at && mono_us >= env.stop_at)
            env.request = 0;
        if (env.term_at && mono_us >= env.term_at)
            g_stop = 1;
        if (env.orphan_at && mono_us >= env.orphan_at)
            env.parent = 1;
        if (env.full_at && mono_us >= env.full_at)
            env.room = 0;
        if (env.pulled_at && mono_us >= env.pulled_at)
            env.card = 0;
        if (env.pause_at && mono_us >= env.pause_at)
            env.runs = srv.there = 0;
        if (in_worker && env.killed_at && mono_us >= env.killed_at) {
            env.killed_at = 0;
            longjmp(process_end, KILLED + 1);
        }
        if (in_worker && mono_us % 100000 == 0) {
            const int code = dr_watch();
            /* Never stale, whatever the calling thread waits for: the renderer kills after 6 s. */
            CHECK(mono_us - seen.at <= 1100000);
            if (code >= 0)
                longjmp(process_end, code + 1);
        }
    }
}
static int fake_usleep(unsigned us) {
    pass(us);
    return 0;
}

static int srv_start(void *client, int id) {
    CHECK(client && id == 0);
    CHECK(mark.exists && mark.locked && !strncmp(mark.text, BOOT "\n", sizeof BOOT)); /* made before the start */
    srv.starts++;
    pass(srv.block_start);
    if (!srv.there)
        return -1004;
    if (srv.busy_starts && srv.busy_starts--)
        return -1005;
    if (srv.start_rc)
        return srv.start_rc;
    if (srv.status != 1 || srv.due)
        return -1005;
    srv.number += !srv.same_name; /* the name and the times are new before it answers */
    srv.closed_ms = srv.clip_ms = 0;
    if (!srv.never) {
        srv.next = 2;
        srv.due = mono_us + 15000;
    }
    return 0;
}
static int srv_stop(void *client, int id) {
    CHECK(client && id == 0);
    srv.stops++;
    pass(srv.block_stop);
    if (!srv.there)
        return -1004;
    if (srv.status != 3 || srv.due)
        return -1005;
    srv.next = 4;
    srv.due = mono_us + 95000;
    return 0;
}
static int srv_connect(void *client) {
    (void)client;
    pass(srv.block_connect);
    if (srv.there && !srv.reached_client) {
        srv.reached_client = 1;
        srv_tell(srv.status);
    }
    return 0;
}
static int no_library;
static void *fake_dlopen(const char *name) {
    CHECK(!strcmp(name, "libMediaRecorderClient.so"));
    return no_library ? NULL : (void *)&srv;
}
static void *fake_dlsym(void *lib, const char *name);

/* ---- Files ---- */
static int fake_open(const char *path, int flags, ...) {
    if (!strcmp(path, "/proc/sys/kernel/random/boot_id"))
        return FD_BOOT;
    CHECK(!strcmp(path, DJIREC_ACTIVE) && !mark.fd);
    if (!mark.exists && !(flags & O_CREAT)) {
        errno = ENOENT;
        return -1;
    }
    if (!mark.exists) {
        mark.exists = 1;
        mark.ino++;
        mark.text[0] = 0;
    }
    mark.fd = 1;
    mark.fd_ino = mark.ino;
    return FD_MARK;
}
static int fake_close(int fd) {
    if (fd == FD_MARK) {
        CHECK(mark.fd);
        mark.fd = mark.locked = 0;
    }
    return 0;
}
static int fake_read(int fd, void *buf, size_t n) {
    CHECK(fd == FD_BOOT && n > sizeof BOOT);
    memcpy(buf, BOOT "\n", sizeof BOOT);
    return sizeof BOOT;
}
static int fake_pread(int fd, void *buf, size_t n) {
    CHECK(fd == FD_MARK && n > strlen(mark.text));
    memcpy(buf, mark.text, strlen(mark.text));
    return (int)strlen(mark.text);
}
static int fake_pwrite(int fd, const void *buf, size_t n) {
    CHECK(fd == FD_MARK && mark.locked && n < sizeof mark.text);
    if (mark.full) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(mark.text, buf, n);
    return (int)n;
}
static int fake_ftruncate(int fd, long n) {
    CHECK(fd == FD_MARK && n < (long)sizeof mark.text);
    mark.text[n] = 0;
    return 0;
}
static int fake_flock(int fd, int op) {
    CHECK(fd == FD_MARK && op == (LOCK_EX | LOCK_NB));
    if (mark.other_lock) {
        errno = EAGAIN;
        return -1;
    }
    mark.locked = 1;
    return 0;
}
static int fake_ino(unsigned ino, int there, struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_ino = (unsigned short)ino;
    return there ? 0 : -1;
}
static int is_clip(const char *path, int number) {
    char name[0x100];
    clip_name(name, sizeof name, number);
    return !strcmp(path, name);
}
static int is_gone(const char *path) {
    return !env.card || (srv.gone && is_clip(path, srv.gone)) || (srv.deleted && !srv.starts && is_clip(path, srv.number)) ||
           (srv.gone_late && srv.number != srv.gone_late && is_clip(path, srv.gone_late));
}
/* The clip as it is; the card answers. */
static int clip_stat(const char *path, struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFREG;
    st->st_size = 5000000; /* an older clip */
    const int now = is_clip(path, srv.number), gone = is_gone(path);
    if (srv.saved_number && is_clip(path, srv.saved_number)) {
        st->st_size = srv.saved_size;
        if (srv.replaced == 1)
            st->st_ino = 188;
        return 0;
    }
    if ((!now || srv.untouched) && !gone)
        return 0;
    if (gone || from_start(srv.no_file)) {
        errno = ENOENT;
        return -1;
    }
    if (srv.stat_errno && mono_us >= srv.stat_from && (!srv.stat_to || mono_us < srv.stat_to)) {
        errno = srv.stat_errno;
        return -1;
    }
    if (srv.folder)
        st->st_mode = S_IFDIR;
    if (srv.made_again == 1)
        st->st_ino = (unsigned short)srv.starts;
    if (srv.made_again == 2)
        st->st_mtime = srv.starts;
    st->st_size = from_start(srv.empty_file) ? 0 : srv.only_head ? 36000 : srv.same_size ? srv.same_size : (off_t)srv.clip_ms * 1000;
    return 0;
}
#define LOOSE_FILE SD_ROOT "/DCIM/notes.txt"
static int fake_stat(const char *path, struct stat *st) {
    if (!strcmp(path, DJIREC_ACTIVE))
        return fake_ino(mark.ino, mark.exists, st);
    if (srv.loose_file && !strcmp(path, LOOSE_FILE)) {
        (void)fake_ino(1, 1, st);
        st->st_mode = S_IFREG;
        return 0;
    }
    CHECK(!strncmp(path, SD, sizeof SD - 1));
    int *fails = !srv.starts ? &srv.fails_before : srv.status <= 1 ? &srv.fails_after : NULL;
    if (srv.late_stat && srv.number != srv.late && is_clip(path, srv.late))
        fails = &srv.late_stat;
    if (fails && *fails) {
        --*fails;
        errno = EIO;
        return -1;
    }
    return clip_stat(path, st);
}
/* The folders: DCIM and 100MEDIA. A clip that DJI has not made yet is in neither. */
typedef struct {
    int open, at;
    struct dirent entry;
} fake_dir;
static fake_dir dirs[2];
static int dir_fails(int where) {
    if (!srv.dir_errno || srv.dir_where != where || (srv.dir_times && srv.dir_failed == srv.dir_times))
        return 0;
    srv.dir_failed++;
    errno = srv.dir_errno;
    return 1;
}
static DIR *fake_opendir(const char *path) {
    const int sub = strcmp(path, SD_ROOT "/DCIM") != 0;
    if (srv.loose_file && !strcmp(path, LOOSE_FILE)) {
        errno = ENOTDIR;
        return NULL;
    }
    CHECK(!sub || !strcmp(path, SD_FOLDER));
    if (!env.card || srv.no_dcim) {
        errno = ENOENT;
        return NULL;
    }
    if (dir_fails(sub))
        return NULL;
    CHECK(!dirs[sub].open);
    memset(&dirs[sub], 0, sizeof dirs[sub]);
    dirs[sub].open = 1;
    if (!srv.starts)
        srv.first = srv.number;
    return (DIR *)(void *)&dirs[sub];
}
/* Number of the clip at this place in 100MEDIA, -1 behind the last one. */
static int listed(int at) {
    if (srv.extra_old && !at--)
        return srv.extra_old;
    if (at < srv.many)
        return 5000 + at;
    at -= srv.many;
    return at > srv.number - srv.first ? -1 : srv.first + at;
}
static struct dirent *fake_readdir(DIR *open_dir) {
    fake_dir *dir = (fake_dir *)(void *)open_dir;
    char *name = dir->entry.d_name;
    CHECK(dir == &dirs[0] || dir == &dirs[1]);
    CHECK(dir->open);
    pass(srv.slow_dir);
    for (;;) {
        const int at = dir->at++;
        if (at < 2) {
            strcpy(name, at ? ".." : ".");
            return &dir->entry;
        }
        if (dir == &dirs[0]) {
            if (at > 2 + srv.loose_file)
                return NULL; /* errno stays as it is: the end */
            strcpy(name, at == 2 ? "100MEDIA" : "notes.txt");
            return &dir->entry;
        }
        if (at > 2 && dir_fails(2))
            return NULL;
        const int number = listed(at - 2), before = errno;
        if (number < 0)
            return NULL;
        char path[0x100];
        struct stat st;
        clip_name(path, sizeof path, number);
        const int missing = !number || (clip_stat(path, &st) && errno == ENOENT);
        errno = before;
        if (missing)
            continue;
        if (srv.long_names && number >= 5000) {
            snprintf(name, sizeof dir->entry.d_name, "holiday_picture_with_a_long_description_and_extra_metadata_%04d.jpg", number);
            return &dir->entry;
        }
        snprintf(name, sizeof dir->entry.d_name, srv.small_letters ? "dji_%04d.mov" : "DJI_%04d.MOV", number);
        return &dir->entry;
    }
}
static int fake_closedir(DIR *open_dir) {
    fake_dir *dir = (fake_dir *)(void *)open_dir;
    CHECK(dir->open);
    dir->open = 0;
    errno = EBADF; /* it may change errno, so nobody may ask for it after this */
    return 0;
}
static int fake_unlink(const char *path) {
    CHECK(!strcmp(path, DJIREC_ACTIVE) && mark.exists && mark.locked);
    CHECK(srv.status <= 1 || !srv.there); /* only when nothing records any more */
    mark.exists = 0;
    return 0;
}
static int fake_access(const char *path) {
    const int there = !strcmp(path, AVC_REQUEST) ? env.request
                    : !strcmp(path, DJIREC_ACTIVE) ? mark.exists
                    : !strcmp(path, DVR_DIR "no_dji_rec") ? env.opt_out : -1;
    CHECK(there >= 0);
    return there ? 0 : -1;
}
static uint64_t fake_observe(const char *path, const mov_prev *id) {
    (void)path;
    return srv.no_sample || id->size < MOV_SAMPLE_END ? 0 : srv.replaced == 2 ? 42 : 41;
}
static int fake_mov_fix(const char *path, uint64_t ms, const mov_guard *prev) {
    char open_file[0x100];
    struct stat st;
    clip_name(open_file, sizeof open_file, srv.number);
    CHECK(strcmp(path, open_file) || srv.status <= 1 || !srv.there); /* closed by DJI */
    CHECK(mark.exists && mark.locked);
    CHECK(prev);
    if (clip_stat(path, &st) || !mov_prev_is(&prev->id, &st) ||
        (prev->fingerprint && prev->fingerprint != fake_observe(path, &prev->id)))
        return MOV_FIX_UNCHANGED; /* as the real one: asked of the open file, before anything else */
    CHECK(fixed.n < FIXES);
    snprintf(fixed.path[fixed.n], sizeof fixed.path[0], "%s", path);
    fixed.ms[fixed.n++] = (long long)ms;
    if (is_gone(path) || (is_clip(path, srv.number) && (from_start(srv.no_file) || srv.folder || srv.locked))) {
        errno = srv.folder ? EINVAL : srv.locked ? EACCES : ENOENT;
        return MOV_FIX_OPEN_ERR;
    }
    if (srv.late && is_clip(path, srv.late) && srv.late_times) {
        srv.late_times--;
        errno = srv.late_errno;
        return srv.late_errno ? MOV_FIX_OPEN_ERR : MOV_FIX_INCOMPLETE;
    }
    if (srv.judged && is_clip(path, srv.judged))
        return srv.verdict;
    return ms ? 1 : 0;
}
static int fake_thread(void *(*run)(void *)) {
    (void)run(NULL);
    return 0;
}
static unsigned alarm_s;

#define usleep(us) fake_usleep(us)
#define dlopen(name, how) fake_dlopen(name)
#define dlsym(lib, name) fake_dlsym(lib, name)
#define dlerror() "no such library"
#define open(...) fake_open(__VA_ARGS__, 0)
#define close(fd) fake_close(fd)
#define read(fd, buf, n) fake_read(fd, buf, n)
#define pread(fd, buf, n, at) fake_pread(fd, buf, n)
#define pwrite(fd, buf, n, at) fake_pwrite(fd, buf, n)
#define ftruncate(fd, n) fake_ftruncate(fd, n)
#define fchmod(fd, mode) 0
#define flock(fd, op) fake_flock(fd, op)
#define fstat(fd, st) fake_ino(mark.fd_ino, 1, st)
#define stat(path, st) fake_stat(path, st)
#define opendir(path) fake_opendir(path)
#define readdir(dir) fake_readdir(dir)
#define closedir(dir) fake_closedir(dir)
#define unlink(path) fake_unlink(path)
#define access(path, mode) fake_access(path)
#define getppid() (env.parent ? 1 : 4711)
#define alarm(s) ((void)(alarm_s = (s)))
#define pthread_create(t, a, f, x) ((void)(t), fake_thread(f))
#define mov_observe(path, id) fake_observe(path, id)
#define mov_fix_file_checked(path, ms, prev) fake_mov_fix(path, ms, prev)
#include "n3_djirec.h"

/* Use the exact call signatures from the header. Still check the wire offsets
 * independently of its field names, without aliasing a struct as a word array. */
static int srv_get(void *client, dr_param *param) {
    uint32_t p[0x258 / 4];
    memcpy(p, param, sizeof p);
    char path[0x100] = {0};
    CHECK(client && p[0] == 0x19 && p[1] == 0);
    for (int i = 2; i < 0x258 / 4; i++)
        CHECK(!p[i]);
    srv.gets++;
    if (!srv.there)
        return -1004;
    p[4] = (uint32_t)srv.status;
    const int old = srv.status == 3 && mono_us < srv.old_name_until, late = old || (srv.time_late && srv.status == 3);
    int64_t total = late ? 0 : srv.closed_ms + srv.clip_ms, clip = late ? 0 : srv.clip_ms;
    memcpy((char *)p + 0x18, &total, 8);
    memcpy((char *)p + 0x20, &clip, 8);
    clip_name(path, sizeof path, srv.no_name || (srv.no_idle_name && !srv.starts) ? 0 : srv.number - old);
    memcpy((char *)p + 0x54, path, sizeof path);
    memcpy(param, p, sizeof p);
    return 0;
}
static void srv_make(void *client, const void *raw, const dr_callbacks *calls, void *user) {
    const unsigned char *name = raw;
    CHECK(client && ((uintptr_t)client & 7) == 0 && !user);
    CHECK(name[0] == 16 && !memcmp(name + 1, "odji_rec\0", 9)); /* libc++'s short string */
    CHECK(calls->time && calls->status && calls->error && calls->server_died);
}
static void *fake_dlsym(void *lib, const char *name) {
    static const struct { const char *name; void *fn; } table[] = {
        {"_ZN3dji19MediaRecorderClientC1ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE20media_rec_callback_tPv", (void *)srv_make},
        {"_ZN3dji19MediaRecorderClient5startEv", (void *)srv_connect},
        {"media_recorder_start", (void *)srv_start},
        {"media_recorder_stop", (void *)srv_stop},
        {"media_recorder_get_param", (void *)srv_get},
    };
    CHECK(lib == (void *)&srv);
    for (unsigned i = 0; i < sizeof table / sizeof *table; i++)
        if (!strcmp(name, table[i].name))
            return table[i].fn;
    CHECK(!"a symbol the design does not allow");
    return NULL;
}

static void avc_status_put(int active, unsigned frames, const char *file, unsigned segment, const char *state) {
    CHECK(strlen(state) < sizeof seen.state && strlen(file) < sizeof seen.file);
    if (!seen.writes)
        CHECK(!active && !strcmp(state, "starting") && !srv.gets); /* before any call that can block */
    seen.writes++;
    seen.active = active;
    seen.segment = segment;
    seen.frames = frames;
    seen.fixes = (unsigned)fixed.n;
    seen.at = mono_us;
    if (active && !seen.was_active) {
        seen.was_active = 1;
        seen.first_active = mono_us;
        CHECK(srv.status == 3 || srv.status == 4 || !srv.there);
    }
    strcpy(seen.file, file);
    strcpy(seen.state, state);
}

/* ---- Scenarios ---- */
#define S 1000000ull
static uint64_t t0;
static void reset(void) {
    memset(&env, 0, sizeof env);
    memset(&seen, 0, sizeof seen);
    memset(&mark, 0, sizeof mark);
    memset(&srv, 0, sizeof srv);
    memset(&fixed, 0, sizeof fixed);
    memset(dirs, 0, sizeof dirs);
    env.card = env.room = env.runs = env.request = 1;
    srv.there = 1;
    srv.status = 1;
    srv.close_us = 560000;
    srv.number = 41;
    no_library = 0;
    mono_us = t0 = 5000 * S;
}
static void fresh_process(void) { /* static data as at the start of a process */
    memset(&rec, 0, sizeof rec);
    rec.mark = -1;
    memset(dr_client, 0, sizeof dr_client);
    dr.status = -1;
    dr.starts = 0;
    dr.died = dr.error = dr.stop = dr.done = dr.recorded = 0;
    dr.limit = 0;
    dr.n_errors = 0;
    dr.active = dr.news = 0;
    dr.segment = dr.frames = 0;
    dr.state[0] = dr.path[0] = 0;
    dr_next_status = 0;
    g_stop = 0;
    alarm_s = 0;
    srv.reached_client = 0;
}
static void process_gone(void) { /* the kernel closes its files and drops the lock */
    in_worker = 0;
    mark.fd = mark.locked = 0;
    srv.reached_client = 0;
}
static int run_worker(void) {
    fresh_process();
    in_worker = 1;
    volatile int code = setjmp(process_end);
    code = code ? code - 1 : djirec_run();
    process_gone();
    if (code == KILLED) { /* it has no last word */
        memset(dirs, 0, sizeof dirs);
        return code;
    }
    CHECK(!seen.active || code == 1); /* the last word of a worker is never "recording" */
    CHECK(seen.fixes == (unsigned)fixed.n); /* and comes after the last repair */
    CHECK(!dirs[0].open && !dirs[1].open);
    return code;
}
static int run_stop(void) {
    fresh_process();
    const int code = djirec_stop_run();
    process_gone();
    return code;
}
static int is_fixed(int i, int number, long long from, long long to) {
    char name[0x100];
    clip_name(name, sizeof name, number);
    const int ok = i < fixed.n && !strcmp(fixed.path[i], name) && fixed.ms[i] >= from && fixed.ms[i] <= to;
    if (!ok)
        fprintf(stderr, "repair %d of %d: %s %lld ms\n", i, fixed.n, fixed.path[i], fixed.ms[i]);
    return ok;
}

static void test_record_and_stop(void) {
    env.stop_at = t0 + 31 * S;
    CHECK(run_worker() == 0);
    CHECK(!strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV") && seen.segment == 0);
    CHECK(seen.first_active - t0 < 3 * S / 2 && seen.frames > 1750 && seen.frames < 1850);
    CHECK(srv.starts == 1 && srv.stops == 1 && srv.status == 1 && !mark.exists);
    CHECK(fixed.n == 1 && is_fixed(0, 42, 29500, 30500));
    CHECK(mono_us - env.stop_at < 3 * S / 2);
}
static void test_connects_late(void) {
    srv.there = 0; /* the service has just been started: the first look for it takes 5 s */
    srv.block_connect = 5 * S;
    srv.appears_at = t0 + 5300000;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1);
    CHECK(seen.first_active - t0 < 7 * S);
    reset();
    srv.status = 0; /* there, but its recorder is not loaded yet */
    srv.next = 1;
    srv.due = t0 + 2 * S;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1);
}
static void test_never_connects(void) {
    srv.there = 0;
    srv.block_connect = 5 * S;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:no answer"));
    CHECK(mono_us - t0 >= 6 * S && mono_us - t0 < 7 * S && !mark.exists && !srv.starts);
    reset();
    srv.block_connect = 3600 * S;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:recorder hangs"));
    CHECK(mono_us - t0 < 7500000 && !mark.exists);
}
static void test_not_available(void) {
    env.su = 1;
    CHECK(run_worker() == 3 && !srv.gets);
    reset();
    env.opt_out = 1;
    CHECK(run_worker() == 3 && !srv.gets);
    reset();
    env.runs = srv.there = 0;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:service off") && mono_us == t0);
    reset();
    no_library = 1;
    CHECK(run_worker() == 3 && !mark.exists);
}
static void test_blocked_start(void) {
    srv.block_start = 5 * S; /* pass() checks that avc.status stays fresh all the time */
    env.stop_at = t0 + 30 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved"));
    reset();
    srv.block_start = 3600 * S;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:recorder hangs"));
    CHECK(mono_us - t0 < 12 * S && mark.exists); /* it may still begin: --djirec-stop follows */
}
static void test_start_answers(void) {
    srv.busy_starts = 5;
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.starts == 6);
    reset();
    srv.busy_starts = 1000;
    CHECK(run_worker() == 3 && !mark.exists && !fixed.n && mono_us - t0 < 4 * S);
    static const struct { int rc, code; const char *state; } answers[] = {
        {-1006, 3, "error:did not start"}, {-1008, 3, "error:did not start"}, {-1012, 3, "error:did not start"},
    };
    for (unsigned i = 0; i < sizeof answers / sizeof *answers; i++) {
        reset();
        srv.start_rc = answers[i].rc;
        CHECK(run_worker() == answers[i].code && !strcmp(seen.state, answers[i].state));
        CHECK(srv.starts == 1 && !mark.exists && !fixed.n && !seen.was_active);
    }
    /* known before the start: DJI's service would abort */
    reset();
    env.card = 0;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:no card") && !srv.starts && !mark.exists);
    reset();
    env.room = 0;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:storage full") && !srv.starts && !mark.exists);
}
static void test_never_records(void) {
    srv.never = 1;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:did not start"));
    CHECK(srv.stops >= 1 && !mark.exists && !fixed.n && !seen.was_active && mono_us - t0 < 6 * S);
    reset();
    srv.never = 1; /* the pilot stops meanwhile: there is no clip to name */
    env.stop_at = t0 + 2 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !seen.file[0] && !mark.exists && !fixed.n);
}
static void test_same_name_again(void) {
    srv.same_name = 1; /* another empty card, or the newest clip was deleted */
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0041.MOV"));
    CHECK(fixed.n == 1 && is_fixed(0, 41, 15000, 20000) && seen.segment == 0 && !mark.exists);
    /* also after a stop nobody asked for */
    reset();
    srv.same_name = 1;
    srv.foreign_every = 8 * S;
    env.stop_at = t0 + 14 * S;
    CHECK(run_worker() == 0 && srv.starts == 2 && fixed.n == 2 && is_fixed(0, 41, 7900, 8100) && is_fixed(1, 41, 2000, 4000));
}
static void test_no_room_for_the_marker(void) {
    mark.full = 1;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:no mark") && !srv.starts && !mark.exists);
}
static void leave_marker(const char *path) {
    mov_guard guard = {.id = {.size = 50000}, .fingerprint = 41};
    mark.locked = 1;
    rec.mark = FD_MARK;
    CHECK(!dr_mark_write(path, &guard));
    rec.mark = -1;
    mark.locked = 0;
}
static void test_orphan_at_start(void) {
    /* left by a killed worker of this boot: ended, repaired, then the new recording */
    srv.status = 3;
    srv.number = 60;
    srv.began = t0 - 40 * S;
    mark.exists = 1;
    leave_marker(SD "DJI_0060.MOV");
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.file, SD "DJI_0061.MOV") && seen.segment == 0);
    CHECK(srv.stops == 2 && srv.starts == 1 && fixed.n == 2 && is_fixed(0, 60, 40000, 41000) && !mark.exists);
    CHECK(fixed.ms[1] > 15000 && fixed.ms[1] < 20000);
    /* somebody else's recording is ended and otherwise left alone */
    reset();
    srv.status = 3;
    srv.number = 60;
    srv.began = t0 - 40 * S;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && fixed.n == 1 && is_fixed(0, 61, 15000, 20000));
    /* it does not end: nothing starts, and the marker says why */
    reset();
    srv.status = 3;
    srv.began = t0;
    srv.close_us = 3600 * S;
    CHECK(run_worker() == 3 && !srv.starts && mark.exists);
    CHECK(!strcmp(mark.text, BOOT "\n")); /* of this boot: --djirec-stop and the launcher must not take it for an old one */
    srv.due = mono_us + S;
    CHECK(run_stop() == 2 && srv.status == 1 && !mark.exists && !fixed.n); /* ended, and no clip is known to be ours */
    /* a marker from before a restart of the goggles cannot identify a clip */
    reset();
    mark.exists = 1;
    strcpy(mark.text, "other-boot\n" SD "DJI_0007.MOV\n");
    env.stop_at = t0 + 5 * S;
    CHECK(run_worker() == 0 && fixed.n == 1 && is_fixed(0, 42, 3000, 5000));
}
static void test_marker_kept_by_another(void) {
    mark.exists = mark.other_lock = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:busy") && !srv.starts && !srv.stops && mark.exists);
}
static void test_foreign_stop_once(void) {
    srv.foreign_every = 8 * S;
    env.stop_at = t0 + 14 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved"));
    CHECK(srv.starts == 2 && srv.stops == 1 && seen.segment == 1 && !strcmp(seen.file, SD "DJI_0043.MOV"));
    CHECK(fixed.n == 2 && is_fixed(0, 42, 7900, 8100) && is_fixed(1, 43, 2000, 4000) && !mark.exists);
}
static void test_foreign_stop_four_times(void) {
    srv.foreign_every = 5 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:stopped"));
    CHECK(srv.starts == 4 && srv.stops == 0 && fixed.n == 4 && seen.segment == 3 && !mark.exists);
    /* DJI stopped because the card is full: said as it is, no new file */
    reset();
    srv.foreign_every = 5 * S;
    env.full_at = t0 + 4 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:storage full") && srv.starts == 1 && fixed.n == 1 && !mark.exists);
}
static void test_split_by_dji(void) {
    srv.split_at = t0 + 21 * S;
    env.stop_at = t0 + 41 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved"));
    CHECK(srv.starts == 1 && srv.stops == 1 && seen.segment == 1 && !strcmp(seen.file, SD "DJI_0043.MOV"));
    CHECK(fixed.n == 2 && is_fixed(0, 42, 19500, 20500) && is_fixed(1, 43, 19500, 20500));
    /* the stop comes before the first file was looked at */
    reset();
    srv.split_at = t0 + 21 * S;
    env.stop_at = t0 + 21 * S + 200000;
    CHECK(run_worker() == 0 && fixed.n == 2 && is_fixed(0, 42, 19500, 20500) && is_fixed(1, 43, 100, 900));
    CHECK(seen.segment == 1);
}
static void test_slow_stop(void) {
    srv.close_us = 9 * S;
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1 && srv.stops == 1);
    reset();
    srv.block_stop = 3600 * S; /* the call never comes back */
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder hangs") && mark.exists && !fixed.n);
    CHECK(mono_us - env.stop_at < 31 * S);
    reset();
    srv.close_us = 3600 * S; /* it says yes, but the file never closes: it may still record */
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder lost") && mark.exists && !fixed.n);
    CHECK(mono_us - env.stop_at < 31 * S);
}
static void test_service_lost(void) {
    srv.dies_at = t0 + 12 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder lost"));
    CHECK(mono_us - (t0 + 12 * S) < S && mark.exists && strstr(mark.text, "DJI_0042.MOV") && !fixed.n);
    /* what the renderer runs next, with the service restarted: nothing records, so the marker goes */
    env.runs = srv.there = 1;
    srv.status = 1;
    srv.number = 0;
    CHECK(run_stop() == 0 && !mark.exists && !srv.stops && is_fixed(0, 42, 0, 0));
    /* gone without a word: 3 s of silence are enough */
    reset();
    env.pause_at = t0 + 12 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder lost") && mark.exists);
    CHECK(mono_us - env.pause_at < 5 * S);
}
static void test_parent_gone_and_sigterm(void) {
    env.orphan_at = t0 + 15 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1 && !mark.exists && srv.stops == 1);
    reset();
    env.term_at = t0 + 15 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1 && !mark.exists && srv.stops == 1);
}
static void test_stop_while_it_starts(void) {
    env.stop_at = t0 + 100000; /* the start is under way: it is stopped as soon as DJI can */
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.stops >= 1 && srv.status == 1 && !mark.exists);
    CHECK(mono_us - t0 < 3 * S);
    reset();
    env.request = 0; /* before anything */
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !seen.file[0] && !srv.starts && !mark.exists);
    reset();
    srv.there = 0; /* while it waits for the service */
    env.stop_at = t0 + 2 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !srv.starts && mono_us - t0 < 5 * S / 2);
    reset();
    srv.busy_starts = 1000; /* while DJI still closes something */
    env.stop_at = t0 + S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !mark.exists);
    CHECK(srv.starts <= 11 && !srv.stops && mono_us - env.stop_at < S / 2); /* no try after the stop */
}
/* Before each start the card is looked through, for up to 2 s. A stop within that time ends it, and DJI is not asked for
 * anything: a start that is accepted could only be ended once it records. */
static void test_a_stop_while_the_card_is_looked_through(void) {
    for (int slow = 0; slow < 2; slow++) /* every name takes 0.05 s, or the card does not answer about any clip */
        for (int who = 0; who < 3; who++) {
            reset();
            srv.many = 1000;
            srv.slow_dir = slow ? 0 : 50000;
            srv.fails_before = slow ? 1000000 : 0;
            *(who == 0 ? &env.stop_at : who == 1 ? &env.term_at : &env.orphan_at) = t0 + S / 2;
            CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !seen.file[0] && !seen.was_active);
            CHECK(!srv.starts && !srv.stops && !mark.exists && !fixed.n && !rec.dir_scanned);
            CHECK(mono_us - t0 >= S / 2 && mono_us - t0 < S);
        }
    /* the same before a second start: what the first one recorded is saved */
    reset();
    srv.many = 1000;
    srv.slow_dir = 50000;
    srv.foreign_every = 8 * S;
    env.stop_at = t0 + 25 * S / 2;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
    CHECK(srv.starts == 1 && !srv.stops && fixed.n == 1 && is_fixed(0, 42, 7900, 8100) && !mark.exists);
    CHECK(mono_us - env.stop_at < S / 2);
    /* a stop never cuts short the look at a clip that is finished */
    reset();
    srv.fails_after = DR_STAT_TRIES - 1;
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && dr.stop && !srv.fails_after && fixed.n == 1);
}
static void test_orphan_stop_run(void) {
    CHECK(run_stop() == 0 && !srv.gets); /* no marker: nothing to do */
    /* kill -9 of a recording worker, as the renderer sees it */
    srv.status = 3;
    srv.number = 42;
    srv.began = t0 - 30 * S;
    mark.exists = 1;
    leave_marker(SD "DJI_0042.MOV");
    CHECK(run_stop() == 0 && alarm_s == 12 && srv.stops == 1 && srv.status == 1 && !mark.exists);
    CHECK(fixed.n == 1 && is_fixed(0, 42, 30000, 31000) && mono_us - t0 < 2 * S);
    /* killed before a clip was known to be ours: DJI's recording is ended, and the clip that it names stays as it is */
    reset();
    srv.status = 3;
    srv.began = t0 - 30 * S;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 2 && srv.stops == 1 && srv.status == 1 && !fixed.n && !mark.exists);
    /* DJI split it since: only the one in the marker is known to be ours */
    reset();
    srv.status = 3;
    srv.began = t0 - 30 * S;
    mark.exists = 1;
    leave_marker(SD "DJI_0040.MOV");
    CHECK(run_stop() == 0 && srv.stops == 1 && fixed.n == 1 && is_fixed(0, 40, 0, 0) && !mark.exists);
    /* already idle */
    reset();
    srv.clip_ms = 5000;
    mark.exists = 1;
    leave_marker(SD "DJI_0041.MOV");
    CHECK(run_stop() == 0 && !srv.stops && fixed.n == 1 && is_fixed(0, 41, 5000, 5000) && !mark.exists);
    /* su cannot reach the service; another boot's recording is over and DJI's own one is not touched */
    reset();
    env.su = 1;
    srv.status = 3;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 1 && mark.exists && !srv.gets);
    env.runs = srv.there = 0; /* a session of the PC has paused the service: nothing records, su can say so too */
    CHECK(run_stop() == 0 && !mark.exists && !srv.gets);
    env.su = 0;
    env.runs = mark.exists = 1;
    strcpy(mark.text, "other-boot\n" SD "DJI_0007.MOV\n");
    srv.there = 0; /* fake_unlink() wants an idle recorder otherwise */
    CHECK(run_stop() == 0 && !mark.exists && !srv.stops && !srv.gets && !fixed.n);
    /* the service is paused: nothing records */
    reset();
    env.runs = srv.there = 0;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 0 && !mark.exists && !srv.gets);
    /* init restarted it, and the launcher pauses it while we look for it */
    reset();
    srv.there = 0;
    env.pause_at = t0 + S;
    mark.exists = 1;
    leave_marker(SD "DJI_0042.MOV");
    CHECK(run_stop() == 0 && !mark.exists && is_fixed(0, 42, 0, 0) && mono_us - t0 < 2 * S);
    /* it does not answer, or a worker still lives */
    reset();
    srv.there = 0;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 1 && mark.exists);
    reset();
    mark.exists = mark.other_lock = 1;
    CHECK(run_stop() == 1 && mark.exists && !srv.stops);
}
/* It says "recording" as always, and nothing reaches the card (issue 81). */
static void test_nothing_is_written(void) {
    srv.no_data = srv.no_file = 1;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no file")); /* our own recorder follows */
    CHECK(seen.was_active && srv.starts == 1 && srv.stops == 1 && srv.status == 1 && !mark.exists);
    CHECK(mono_us - seen.first_active >= 4 * S && mono_us - seen.first_active < 7 * S);
    reset();
    srv.no_data = srv.empty_file = 1;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:empty file") && !mark.exists);
    reset();
    srv.no_data = srv.folder = 1;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no file") && !mark.exists);
    /* the pilot stops before the 4 s are over: never "saved" */
    reset();
    srv.no_data = srv.no_file = 1;
    env.stop_at = t0 + 3 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no file") && srv.stops == 1 && !mark.exists);
    CHECK(mono_us - env.stop_at < 3 * S / 2);
    /* the same with the length DJI always counts, stopped before the 10 s are over; or with a file that stays */
    reset();
    srv.no_file = 1;
    env.stop_at = t0 + 9 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no file") && !fixed.n);
    reset();
    srv.empty_file = 1;
    env.stop_at = t0 + 9 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:empty file"));
    reset();
    srv.no_data = srv.only_head = 1;
    env.stop_at = t0 + 5 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no data"));
    reset();
    srv.locked = 1;
    env.stop_at = t0 + 5 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:bad file"));
    /* the file before a split is not there */
    reset();
    srv.split_at = t0 + 21 * S;
    srv.gone_late = 42;
    env.stop_at = t0 + 41 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no file") && fixed.n == 1 && is_fixed(0, 43, 19500, 20500));
    /* DJI does not close it: the marker stays, --djirec-stop follows */
    reset();
    srv.no_data = srv.no_file = 1;
    srv.close_us = 3600 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder lost") && mark.exists);
    /* it ends by itself without a clip: no more tries with it */
    reset();
    srv.no_data = srv.no_file = 1;
    srv.foreign_every = 2 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no file") && srv.starts == 1 && !mark.exists);
    /* the card is full or gone: ours could not write either */
    reset();
    srv.no_data = srv.no_file = 1;
    env.full_at = t0 + 2 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:storage full") && !mark.exists);
}
static void test_length_or_bytes_are_enough(void) {
    srv.time_late = 1; /* the length only comes with the end */
    env.stop_at = t0 + 31 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.starts == 1 && is_fixed(0, 42, 29500, 30500));
}
static void test_clip_stops_growing(void) {
    srv.frozen_at = t0 + 20 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:stalled"));
    CHECK(mono_us - srv.frozen_at >= 6 * S - S && mono_us - srv.frozen_at < 9 * S);
    CHECK(srv.stops == 1 && srv.status == 1 && !mark.exists); /* ended before ours starts */
    CHECK(fixed.n == 1 && is_fixed(0, 42, 18000, 20000));     /* and what is there is kept */
    /* a pause of less than 6 s is none, and a stop within it saves what there is */
    reset();
    srv.frozen_at = t0 + 20 * S;
    env.stop_at = t0 + 23 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1);
}
static void test_only_the_newest_file_is_empty(void) {
    srv.split_at = t0 + 21 * S; /* DJI goes on in the next file, and the stop comes in the same moment */
    env.stop_at = t0 + 21 * S;
    srv.frozen_at = t0 + 21 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
}
static void test_left_over_clip_that_is_none(void) {
    srv.status = 3;
    srv.began = t0 - 30 * S;
    srv.number = 42;
    srv.no_file = 1;
    mark.exists = 1;
    leave_marker(SD "DJI_0042.MOV");
    CHECK(run_stop() == 2 && srv.status == 1 && !mark.exists);
    /* it says nothing about the recording after it */
    reset();
    srv.status = 3;
    srv.began = t0 - 30 * S;
    srv.gone = 41;
    mark.exists = 1;
    leave_marker(SD "DJI_0041.MOV");
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
}
static void test_errors_reach_the_log(void) {
    srv.errors = 3;
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && dr.n_errors == 3 && rec.errors_said == 3 && dr.errors[2] == -102);
    reset();
    srv.errors = 20; /* more than there is room for: the last ones */
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && dr.n_errors == 20 && rec.errors_said == 20);
}
/* DJI counts the time as always, but the file never holds a byte: 10 s, then ours. */
static int ended_after_10_s(void) {
    const uint64_t took = mono_us - seen.first_active;
    return !strcmp(seen.state, "error:no data") && took >= 10 * S && took < 13 * S && srv.starts == 1 && srv.stops == 1 &&
           srv.status == 1 && !mark.exists;
}
static void test_ten_seconds_without_a_byte(void) {
    srv.no_name = 1; /* it never names a file: nothing to look at, and still no recording */
    CHECK(run_worker() == 1 && ended_after_10_s() && !fixed.n && !seen.file[0]);
    reset();
    srv.no_file = 1;
    CHECK(run_worker() == 1 && ended_after_10_s() && !fixed.n);
    reset();
    srv.empty_file = 1;
    CHECK(run_worker() == 1 && ended_after_10_s());
    static const int errors[] = {EIO, EACCES};
    for (unsigned i = 0; i < sizeof errors / sizeof *errors; i++) {
        reset();
        srv.stat_errno = errors[i];
        CHECK(run_worker() == 1 && ended_after_10_s());
    }
    /* the file after a split has its own 10 s, and the time before it does not count */
    reset();
    srv.split_at = t0 + 21 * S;
    srv.stat_errno = EIO;
    srv.stat_from = t0 + 21 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no data") && srv.starts == 1 && !mark.exists);
    CHECK(mono_us - srv.stat_from >= 10 * S && mono_us - srv.stat_from < 14 * S);
}
/* Bytes that are there and only do not grow, or cannot be asked for, end nothing: how DJI writes them out is not known. */
static void test_bytes_that_were_seen_do_not_end_it(void) {
    srv.same_size = 36000;
    env.stop_at = t0 + 60 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.starts == 1 && fixed.n == 1 && !rec.no_bytes);
    reset();
    srv.stat_errno = EIO;
    srv.stat_from = t0 + 10 * S;
    srv.stat_to = t0 + 35 * S;
    env.stop_at = t0 + 40 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.starts == 1 && fixed.n == 1);
    CHECK(rec.max_gap >= 24 * S && rec.max_gap < 28 * S); /* for the log */
}
/* No second recorder (exit code 0, or the stop that n3_dvr.h knows of) when nothing could write, or nobody wants one. */
static void test_no_bytes_and_no_takeover(void) {
    env.pulled_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:no card") && srv.starts == 1 && !mark.exists);
    CHECK(mono_us - env.pulled_at >= 9 * S && mono_us - env.pulled_at < 13 * S);
    reset();
    srv.no_file = 1;
    env.full_at = t0 + 5 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:storage full") && srv.starts == 1 && !mark.exists);
    reset();
    srv.no_file = 1; /* the pilot stops while DJI still closes what was given up */
    srv.close_us = 4 * S;
    env.stop_at = t0 + 13 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no data") && dr.stop && srv.starts == 1 && !mark.exists);
}
/* A clip of an earlier recording is never the result of this one. */
static void test_left_over_clip_is_not_this_one(void) {
    for (int stop = 0; stop < 2; stop++) {
        reset();
        mark.exists = 1;
        leave_marker(SD "DJI_0040.MOV");
        srv.no_data = srv.no_file = 1;
        env.stop_at = stop ? t0 + 3 * S : 0;
        CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no file") && !strcmp(seen.file, SD "DJI_0042.MOV"));
        CHECK(fixed.n == 1 && is_fixed(0, 40, 0, 0) && !rec.good[0] && !mark.exists);
    }
}
static void test_two_splits_while_the_first_file_is_open(void) {
    srv.split_at = t0 + 21 * S;
    srv.splits = 1;
    srv.split_every = 3 * S / 2;
    srv.late = 42;
    srv.late_times = 2;
    env.stop_at = t0 + 41 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0044.MOV"));
    CHECK(fixed.n == 5 && is_fixed(0, 42, 19500, 20500) && is_fixed(1, 42, 19500, 20500) && is_fixed(2, 42, 19500, 20500));
    CHECK(is_fixed(3, 43, 1400, 1600) && is_fixed(4, 44, 18000, 19000));
    CHECK(rec.closed_ms == srv.closed_ms && !rec.n_old && seen.segment == 2 && srv.starts == 1);
    /* DJI closes it only at the end: four looks, then the one that counts */
    reset();
    srv.split_at = t0 + 21 * S;
    srv.late = 42;
    srv.late_times = 4;
    env.stop_at = t0 + 41 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 6 && is_fixed(4, 42, 19500, 20500) && is_fixed(5, 43, 19500, 20500));
    /* never closed: not saved, whatever came after it */
    reset();
    srv.split_at = t0 + 21 * S;
    srv.late = 42;
    srv.late_times = 1000;
    env.stop_at = t0 + 41 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:bad file") && fixed.n == 6 && srv.starts == 1);
    /* the same with more files than there is room for: each of them is looked at, in order */
    reset();
    srv.split_at = t0 + 5 * S;
    srv.splits = 6;
    srv.split_every = 3 * S / 2;
    srv.late = 42;
    srv.late_times = 1000;
    env.stop_at = t0 + 31 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:bad file") && srv.starts == 1 && srv.stops == 1);
    int next = 42;
    for (int i = 0; i < fixed.n; i++) {
        if (is_clip(fixed.path[i], next + 1))
            next++;
        CHECK(is_clip(fixed.path[i], next));
    }
    CHECK(next == 49 && rec.closed_ms == srv.closed_ms);
}
static void test_only_a_whole_clip_is_saved(void) {
    static const struct { int verdict; const char *state; } cases[] = {
        {MOV_FIX_INVALID, "error:bad file"}, {MOV_FIX_INCOMPLETE, "error:bad file"}, {MOV_FIX_OPEN_ERR, "error:bad file"},
        {MOV_FIX_WRITE_ERR, "error:bad file"}, {MOV_FIX_UNCHANGED, "error:no data"},
        {MOV_FIX_UNVERIFIED, "error:unverified file"}, {MOV_FIX_VALID_UNCHANGED, "saved"}, {MOV_FIX_REPAIRED, "saved"},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++)
        for (int before = 0; before < 2; before++) { /* the last file, or one before a split */
            reset();
            srv.judged = 42;
            srv.verdict = cases[i].verdict;
            srv.split_at = before ? t0 + 6 * S : 0;
            env.stop_at = t0 + 20 * S;
            const int code = run_worker(), good = !strcmp(cases[i].state, "saved");
            CHECK(code == !good && !strcmp(seen.state, cases[i].state) && srv.starts == 1 && srv.stops == 1 && !mark.exists);
        }
}
/* DJI ends the recording by itself and starts again under the same name, and this time there is no clip: the good one of
 * the first start is gone, or was never this one. */
static void test_a_restart_without_a_clip_is_not_saved_by_the_first(void) {
    for (int how = 0; how < 3; how++) {
        reset();
        srv.same_name = 1;
        srv.foreign_every = 8 * S;
        srv.bad_start = 2;
        srv.no_file = how != 1;
        srv.empty_file = how == 1;
        srv.frozen_at = t0 + 19 * S / 2; /* between the two recordings: the second one has no length */
        env.stop_at = t0 + 27 * S / 2;   /* within its first 4 s */
        if (how == 2) { /* the 4 s are over, and the pilot stops while DJI still closes it */
            srv.close_us = 4 * S;
            srv.frozen_at = t0 + 12 * S;
            env.stop_at = t0 + 21 * S;
        }
        CHECK(run_worker() == 1 && !strcmp(seen.state, how == 1 ? "error:empty file" : "error:no file"));
        CHECK(srv.starts == 2 && is_fixed(0, 41, 7900, 8100) && !mark.exists);
        CHECK(how == 1 ? fixed.n == 2 && is_fixed(1, 41, 0, 0) : fixed.n == 1); /* no file: nothing to open */
        CHECK(!strcmp(seen.file, SD "DJI_0041.MOV") && dr.stop);
    }
}
/* DJI says "recording", counts the time, and names a clip that was on the card before and that it never opens. */
static void test_an_untouched_older_clip_is_not_the_recording(void) {
    srv.same_name = srv.untouched = 1;
    env.stop_at = t0 + 40 * S; /* never reached */
    CHECK(run_worker() == 1 && ended_after_10_s() && !dr.stop);
    CHECK(!fixed.n && !rec.good[0]); /* and it is left alone */
    /* the pilot stops after 2 s: sooner than the 10 s, and still not saved */
    reset();
    srv.same_name = srv.untouched = 1;
    env.stop_at = t0 + 3 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no data") && !fixed.n && !rec.good[0]);
    CHECK(srv.starts == 1 && srv.stops == 1 && !mark.exists);
    /* it goes on in a real file: the time it counted before is lost */
    reset();
    srv.same_name = srv.untouched = 1;
    srv.split_at = t0 + 6 * S;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no data") && fixed.n == 1 && is_fixed(0, 42, 13000, 15000));
}
static void test_an_old_name_with_a_new_clip_is_saved(void) {
    for (int how = 1; how <= 2; how++) { /* as many bytes as the one before it had, all the time */
        reset();
        srv.same_name = 1;
        srv.same_size = 5000000;
        srv.made_again = how;
        env.stop_at = t0 + 20 * S;
        CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0041.MOV"));
        CHECK(fixed.n == 1 && is_fixed(0, 41, 15000, 20000) && srv.starts == 1);
    }
    /* short ones too */
    reset();
    srv.same_name = 1;
    env.stop_at = t0 + 2 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1);
    /* the first answer still has the name of the clip before: that is no file of this recording */
    reset();
    srv.same_size = 5000000;
    srv.old_name_until = t0 + 3 * S / 2;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
    CHECK(rec.files == 2 && fixed.n == 1 && is_fixed(0, 42, 15000, 20000));
}
/* The card does not answer for a moment, just when a file before a split is looked at. */
static void test_one_bad_look_does_not_condemn_a_split_file(void) {
    static const struct {
        int why, times, stat, looks;
        const char *state;
    } cases[] = {
        {EIO, 1, 0, 3, "saved"}, {EIO, 1, 1, 3, "saved"}, {EACCES, 3, 0, 5, "saved"},
        {EIO, 0, 1, 2, "saved"}, {EIO, 0, 3, 2, "saved"}, /* only its size could not be asked: the same look, a later one */
        {EIO, 0, 15, 1, "error:bad file"},    /* never: five looks of three tries, and it was not opened once */
        {EIO, 1000, 0, 6, "error:bad file"},  /* four looks, one more when DJI is idle, and the last file */
        {ENOENT, 1000, 0, 2, "error:bad file"}, /* a clear answer: no second look */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        reset();
        srv.split_at = t0 + 21 * S;
        srv.late = 42;
        srv.late_errno = cases[i].why;
        srv.late_times = cases[i].times;
        srv.late_stat = cases[i].stat;
        env.stop_at = t0 + 41 * S;
        const int code = run_worker(), good = !strcmp(cases[i].state, "saved");
        CHECK(code == !good && !strcmp(seen.state, cases[i].state) && fixed.n == cases[i].looks);
        CHECK(!srv.late_stat && srv.starts == 1 && srv.stops == 1 && !mark.exists);
    }
}
/* The card fails while it is asked about the clip from before, which DJI then names and never opens. Whenever that
 * happens and however often: it is not the recording, and nobody writes to it. */
static void test_an_old_clip_the_card_does_not_answer_about(void) {
    static const int fails[] = {0, 1, 2, 3, 1000}; /* from 3 on every try of one look fails */
    for (int before = 0; before < 5; before++)
        for (int after = 0; after < 5; after++)
            for (int early = 0; early < 2; early++) { /* the pilot stops before the 10 s are over */
                reset();
                srv.same_name = srv.untouched = 1;
                srv.fails_before = fails[before];
                srv.fails_after = fails[after];
                env.stop_at = early ? t0 + 4 * S : 0;
                CHECK(run_worker() == 1 && !fixed.n && !rec.good[0] && srv.starts == 1 && !mark.exists);
                CHECK(rec.n_prev == 1 && rec.prev[0].kind == (before < 3 ? DR_PREV_KNOWN : DR_PREV_UNKNOWN));
                CHECK(early ? !strcmp(seen.state, after < 3 ? "error:no data" : "error:bad file") : ended_after_10_s());
            }
}
/* The same, but DJI writes a new clip under that name, as it does after the newest one was deleted. */
static void test_an_unknown_name_is_saved_once_it_is_written_to(void) {
    static const uint64_t stops[] = {1600000, 3 * S, 20 * S}; /* one look while it records, or more */
    for (unsigned i = 0; i < sizeof stops / sizeof *stops; i++)
        for (int after = 0; after < 3; after++) { /* and one or two bad tries at the end change nothing */
            reset();
            srv.same_name = 1;
            srv.fails_before = 1000;
            srv.fails_after = after;
            env.stop_at = t0 + stops[i];
            CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0041.MOV"));
            CHECK(rec.prev[0].kind == DR_PREV_UNKNOWN && fixed.n == 1 && is_fixed(0, 41, 100, 20000));
        }
    /* DJI goes on in another file: what was seen of the first one still holds when it gets its verdict */
    reset();
    srv.same_name = 1;
    srv.fails_before = 1000;
    srv.split_at = t0 + 6 * S;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
    CHECK(fixed.n == 2 && is_fixed(0, 41, 4000, 6000) && is_fixed(1, 42, 13000, 15000));
    /* DJI only named it in its first answer, and the recording is the next file */
    reset();
    srv.fails_before = 1000;
    srv.old_name_until = t0 + 2 * S;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
    CHECK(rec.files == 2 && fixed.n == 1 && is_fixed(0, 42, 15000, 20000));
}
/* A new clip with a name of its own, and the card fails at the end. */
static void test_a_clip_that_cannot_be_asked_for_is_not_saved(void) {
    static const int fails[] = {1, 2, 3, 1000};
    for (int i = 0; i < 4; i++) {
        reset();
        srv.fails_after = fails[i];
        env.stop_at = t0 + 20 * S;
        CHECK(run_worker() == (i > 1) && !strcmp(seen.state, i > 1 ? "error:bad file" : "saved"));
        CHECK(fixed.n == (i < 2) && srv.stops == 1 && !mark.exists);
    }
}
/* Before its first recording DJI names a placeholder outside the card. Then it says "recording", counts the time, names a
 * clip that was there before, the newest or any other, and never opens it. */
static void test_an_older_clip_behind_the_placeholder(void) {
    static const int fails[] = {0, 2, 1000}; /* so often the card does not answer about a clip before the start */
    for (int newest = 0; newest < 2; newest++)
        for (int broken = 0; broken < 4; broken++) /* 0: the folders can be read; else the place where they cannot */
            for (int f = 0; f < 3; f++)
                for (int early = 0; early < 2; early++) {
                    reset();
                    srv.no_idle_name = srv.same_name = srv.untouched = 1;
                    srv.number = newest ? 41 : 35;
                    srv.extra_old = newest ? 35 : 41;
                    srv.dir_errno = broken ? EIO : 0;
                    srv.dir_where = broken - 1;
                    srv.fails_before = fails[f];
                    env.stop_at = early ? t0 + 5 * S : 0;
                    CHECK(run_worker() == 1 && !fixed.n && !rec.good[0] && srv.starts == 1 && !mark.exists);
                    CHECK(rec.dir_scanned == !broken && rec.n_prev == (!broken ? 2 : broken == 3 ? 1 : 0));
                    CHECK(early ? !strcmp(seen.state, "error:no data") : ended_after_10_s());
                }
}
/* The folders cannot be read, so no clip is new by its name: DJI has to be seen writing to it. */
static void test_a_real_recording_without_a_look_at_the_folders(void) {
    static const uint64_t stops[] = {4 * S, 20 * S};
    for (int where = 0; where < 3; where++)
        for (int i = 0; i < 2; i++) {
            reset();
            srv.no_idle_name = 1;
            srv.extra_old = 35;
            srv.dir_errno = EIO;
            srv.dir_where = where;
            env.stop_at = t0 + stops[i];
            CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
            CHECK(!rec.dir_scanned && fixed.n == 1 && is_fixed(0, 42, 1500, 20000) && srv.starts == 1);
        }
    /* DJI goes on in more files: each of them is seen growing, and what was seen of one stays with it */
    reset();
    srv.no_idle_name = 1;
    srv.dir_errno = EIO;
    srv.split_at = t0 + 11 * S;
    srv.splits = 1;
    srv.split_every = 5 * S;
    env.stop_at = t0 + 31 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0044.MOV"));
    CHECK(fixed.n == 3 && is_fixed(0, 42, 9000, 10500) && is_fixed(1, 43, 4900, 5100) && is_fixed(2, 44, 14000, 16000));
    /* it stops by itself, and we start it again */
    for (int same = 0; same < 2; same++) {
        reset();
        srv.no_idle_name = 1;
        srv.same_name = same;
        srv.dir_errno = EIO;
        srv.foreign_every = 8 * S;
        env.stop_at = t0 + 15 * S;
        CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.starts == 2 && fixed.n == 2);
        CHECK(is_fixed(0, same ? 41 : 42, 7900, 8100) && is_fixed(1, same ? 41 : 43, 1500, 5000));
    }
    /* its first answer still names an old clip that is in no list: no file of this recording */
    reset();
    srv.no_idle_name = 1;
    srv.dir_errno = EIO;
    srv.old_name_until = t0 + 5 * S / 2;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV"));
    CHECK(rec.files == 2 && fixed.n == 1 && is_fixed(0, 42, 15000, 20000));
}
/* The clip is closed when we see it for the first time, so it never changes. */
static void test_a_short_clip_is_new_by_its_name(void) {
    for (int broken = 0; broken < 2; broken++) {
        reset();
        srv.no_idle_name = 1;
        srv.extra_old = 35;
        srv.dir_errno = broken ? EIO : 0;
        env.stop_at = t0 + (broken ? 400000 : 100000); /* after the 200 ms of opendir retries, still a short clip */
        const int code = run_worker();
        CHECK(srv.starts == 1 && srv.clip_ms > 0 && srv.clip_ms < 1000 && !rec.seen.changed && !mark.exists);
        if (broken) /* nothing tells it from an old one: not saved, and not touched */
            CHECK(code == 1 && !strcmp(seen.state, "error:no data") && !fixed.n);
        else
            CHECK(code == 0 && !strcmp(seen.state, "saved") && fixed.n == 1 && is_fixed(0, 42, 1, 999));
    }
    /* one bad try is no broken card */
    for (int where = 0; where < 2; where++) {
        reset();
        srv.no_idle_name = 1;
        srv.dir_errno = EIO;
        srv.dir_where = where;
        srv.dir_times = DR_STAT_TRIES - 1;
        env.stop_at = t0 + 400000; /* after the 200 ms of opendir retries */
        CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && rec.dir_scanned && fixed.n == 1);
    }
    /* a new card without a folder: DJI makes it */
    reset();
    srv.number = 0;
    srv.no_dcim = 1;
    env.stop_at = t0 + 100000;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0001.MOV"));
    CHECK(rec.dir_scanned && !rec.n_prev && fixed.n == 1);
}
/* The newest clip was deleted, and DJI takes its name again. The new one has the size of an old one from the first look on. */
static void test_a_deleted_name_is_free(void) {
    for (int broken = 0; broken < 2; broken++) {
        reset();
        srv.same_name = srv.deleted = 1;
        srv.same_size = 5000000;
        srv.dir_errno = broken ? EIO : 0;
        env.stop_at = t0 + 20 * S;
        CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0041.MOV"));
        CHECK(rec.dir_scanned == !broken && rec.n_absent == 1 && fixed.n == 1 && is_fixed(0, 41, 15000, 20000));
    }
}
/* A look that takes too long or finds too much is broken off: the pilot waits for the recording. */
static void test_a_full_or_slow_card(void) {
    for (int i = 0; i < 3; i++) {
        reset();
        fresh_process();
        srv.long_names = i == 1;
        srv.many = 500;
        srv.slow_dir = i == 2 ? 13000 : 10000;
        srv.fails_before = i == 2 ? 500 : 0;
        dr_prev_take(SD "DJI_0041.MOV");
        CHECK(!rec.dir_scanned && mono_us - t0 >= DR_SCAN_US && mono_us - t0 < DR_SCAN_US + srv.slow_dir);
        CHECK(!dirs[0].open && !dirs[1].open);
    }
    static const struct { int many, fails; uint64_t slow; int whole; } cards[] = {
        {DR_PREV_MAX - 1, 0, 0, 1}, {DR_PREV_MAX, 0, 0, 0}, {3 * DR_PREV_MAX, 0, 0, 0}, /* the list is just full, or too short */
        {1000, 0, 50000, 0}, {1000, 1000000, 0, 0}, /* every name takes 0.05 s; no clip can be asked for */
    };
    for (unsigned i = 0; i < sizeof cards / sizeof *cards; i++)
        for (int real = 0; real < 2; real++) {
            reset();
            srv.no_idle_name = 1;
            srv.same_name = srv.untouched = !real;
            srv.many = cards[i].many;
            srv.fails_before = cards[i].fails;
            srv.slow_dir = cards[i].slow;
            env.stop_at = t0 + 20 * S;
            CHECK(run_worker() == !real && !strcmp(seen.state, real ? "saved" : "error:no data") && fixed.n == real);
            CHECK(rec.dir_scanned == cards[i].whole && rec.n_prev > 0 && rec.n_prev <= DR_PREV_MAX);
            CHECK(seen.first_active - t0 < 4 * S);
        }
}
static void test_what_the_card_calls_its_files(void) {
    for (int listed_newest = 0; listed_newest < 2; listed_newest++) { /* the card has the name in small letters */
        reset();
        srv.no_idle_name = !listed_newest;
        srv.same_name = srv.untouched = srv.small_letters = 1;
        env.stop_at = t0 + 5 * S;
        CHECK(run_worker() == 1 && !strcmp(seen.state, "error:no data") && !fixed.n && rec.dir_scanned && rec.n_prev == 1);
    }
    reset(); /* a file next to 100MEDIA is no folder that cannot be read */
    srv.loose_file = 1;
    env.stop_at = t0 + 100000;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && rec.dir_scanned && rec.n_prev == 2 && fixed.n == 1);
}
static int kept(int i, const char *path) {
    return i < rec.n_prev && !strcmp(rec.prev[i].rel, dr_rel(path));
}
static void test_whose_clip_is_it(void) {
    static const char a[] = SD "DJI_0041.MOV", b[] = SD "DJI_0040.MOV", other[] = SD "DJI_0042.MOV";
    struct stat sa, sb;
    dr_seen la = {0}, lb = {0}, lo = {0};
    fresh_process();
    CHECK(!clip_stat(a, &sa) && !clip_stat(b, &sb));
    strcpy(rec.good, b);
    dr_prev_take(a);
    CHECK(rec.n_prev == 2 && kept(0, a) && kept(1, b) && rec.dir_scanned && !rec.n_absent);
    CHECK(dr_prev_state(a, &sa, 0, &la) == DR_OWN_UNCHANGED && mov_prev_is(&rec.prev[0].id, &sa));
    CHECK(dr_prev_state(b, &sb, 0, &lb) == DR_OWN_UNCHANGED && mov_prev_is(&rec.prev[1].id, &sb));
    CHECK(dr_prev_state(a, NULL, EIO, &la) == DR_OWN_UNKNOWN && dr_prev_state(b, NULL, EACCES, &lb) == DR_OWN_UNKNOWN);
    CHECK(dr_prev_state(a, NULL, ENOENT, &la) == DR_OWN_NEW); /* gone, so whatever comes is new */
    CHECK(dr_prev_state(a, &sb, 0, &la) == DR_OWN_NEW);
    dr_look(&lo, &sb, 0); /* new by its name: it may look the same ever after, also when it is opened for the repair */
    CHECK(dr_prev_state(other, &sb, 0, &lo) == DR_OWN_NEW);
    /* files that the look into the folders does not find */
    static const char *const hidden[] = {
        SD "MORE/DJI_0001.MOV", SD_ROOT "/DCIM//DJI_0041.MOV", SD_ROOT "/DCIM/100MEDIA//DJI_0041.MOV",
        SD_ROOT "/DCIM/./DJI_0041.MOV", SD "A_name_that_is_so_long_that_there_is_no_room_for_it_in_the_list.MOV",
        "/blackbox/default.mov",
    };
    for (unsigned i = 0; i < sizeof hidden / sizeof *hidden; i++)
        CHECK(dr_prev_state(hidden[i], &sb, 0, &lb) == DR_OWN_UNKNOWN);
    /* the same clip twice, none on the card, one that is gone, a folder */
    strcpy(rec.good, a);
    dr_prev_take(a);
    CHECK(rec.n_prev == 1);
    dr_prev_take("/blackbox/default.mov");
    CHECK(rec.n_prev == 1 && kept(0, a));
    strcpy(rec.good, b);
    srv.gone = 41;
    dr_prev_take(a);
    CHECK(rec.n_prev == 1 && kept(0, b) && rec.n_absent == 1);
    srv.dir_errno = EIO; /* then its name is free also without the folders, and no other one is */
    dr_prev_take(a);
    CHECK(rec.n_prev == 1 && kept(0, b) && rec.n_absent == 1 && !rec.dir_scanned);
    CHECK(dr_prev_state(a, &sb, 0, &la) == DR_OWN_NEW);
    lo = (dr_seen){0};
    CHECK(dr_prev_state(other, &sb, 0, &lo) == DR_OWN_UNKNOWN);
    env.card = 0; /* no card: that nothing is there says nothing */
    srv.dir_errno = 0;
    dr_prev_take(a);
    CHECK(!rec.n_prev && !rec.n_absent && !rec.dir_scanned && dr_prev_state(a, &sb, 0, &la) == DR_OWN_UNKNOWN);
    env.card = 1;
    srv.gone = 0;
    srv.folder = 1;
    dr_prev_take(a);
    CHECK(rec.n_prev == 1 && kept(0, b));
    srv.folder = 0;
    /* no answer about the first: it is kept, and so is the second */
    srv.fails_before = DR_STAT_TRIES;
    dr_prev_take(a);
    CHECK(rec.n_prev == 2 && rec.prev[0].kind == DR_PREV_UNKNOWN && rec.prev[1].kind == DR_PREV_KNOWN);
    CHECK(dr_prev_state(a, &sa, 0, &la) == DR_OWN_UNKNOWN);
    sa.st_size = 1000;
    dr_look(&la, &sa, 0);
    dr_look(&la, &sa, 0);
    CHECK(dr_prev_state(a, &sa, 0, &la) == DR_OWN_UNKNOWN);
    sa.st_mtime++;
    dr_look(&lb, &sa, 0); /* another file's change is none of this one */
    CHECK(dr_prev_state(a, &sa, 0, &la) == DR_OWN_UNKNOWN);
    dr_look(&la, &sa, 0);
    CHECK(dr_prev_state(a, &sa, 0, &la) == DR_OWN_NEW && dr_prev_state(b, &sb, 0, &lb) == DR_OWN_UNCHANGED);
    /* bytes in a file that was missing or empty after the start; not if the card was missing, or did not answer */
    la = (dr_seen){0};
    env.card = 0;
    dr_look(&la, NULL, ENOENT);
    env.card = 1;
    dr_look(&la, NULL, EIO);
    dr_look(&la, &sa, 0);
    CHECK(dr_prev_state(a, &sa, 0, &la) == DR_OWN_UNKNOWN);
    for (int empty = 0; empty < 2; empty++) {
        struct stat none = sa;
        none.st_size = 0;
        la = (dr_seen){0};
        dr_look(&la, empty ? &none : NULL, empty ? 0 : ENOENT);
        CHECK(!la.changed);
        dr_look(&la, &sa, 0);
        CHECK(dr_prev_state(a, &sa, 0, &la) == DR_OWN_NEW);
    }
}

/* ---- A worker that is lost, and what follows it ---- */
#define NO_CLIP BOOT "\n" /* djirec.active without a clip: end DJI's recording, touch no file */
enum { STILL_RECORDING, RESTARTED_PLACEHOLDER, RESTARTED_SAME_NAME, SERVICE_OFF, NEW_WORKER, RECOVERIES };
/* Exit code of --djirec-stop, or of the next worker. */
static int recover(int how) {
    if (how == RESTARTED_PLACEHOLDER || how == RESTARTED_SAME_NAME) {
        srv.saved_number = srv.number; /* restarting the service does not erase the file */
        srv.saved_size = (off_t)srv.clip_ms * 1000;
        srv.status = 1; /* idle, with no length for any clip */
        srv.due = 0;
        srv.closed_ms = srv.clip_ms = 0;
        if (how == RESTARTED_PLACEHOLDER)
            srv.number = 0;
    } else if (how == SERVICE_OFF)
        env.runs = srv.there = 0;
    return how == NEW_WORKER ? run_worker() : run_stop();
}
/* DJI names a clip from before the start and never opens it, and the worker is killed. Nothing that comes later may take
 * the clip for ours: it would get our mark, and the PC app would list it. */
static void test_an_untouched_older_clip_survives_a_lost_worker(void) {
    for (int broken = 0; broken < 2; broken++) /* the folders cannot be read either, so nobody knows the clip */
        for (int how = 0; how < RECOVERIES; how++) {
            reset();
            srv.same_name = srv.untouched = 1;
            srv.no_idle_name = broken;
            srv.dir_errno = broken ? EIO : 0;
            env.killed_at = t0 + 5 * S;
            CHECK(run_worker() == KILLED && srv.status == 3 && !fixed.n);
            CHECK(mark.exists && !strcmp(rec.path, SD "DJI_0041.MOV") && !strcmp(mark.text, NO_CLIP));
            const int code = recover(how);
            CHECK(!fixed.n && !rec.good[0] && !mark.exists && (srv.status == 1 || !srv.there));
            CHECK(code == (how == STILL_RECORDING ? 2 : how == NEW_WORKER));
            if (how == NEW_WORKER)
                CHECK(!strcmp(seen.state, "error:no data") && srv.starts == 2);
        }
}
/* The same for a clip that DJI really recorded: it is repaired, whoever comes. */
static void test_a_new_clip_is_repaired_after_a_lost_worker(void) {
    enum { NEW_NAME, FOLDERS_UNREAD, OLD_NAME, KINDS }; /* how the clip is known to be ours */
    for (int kind = 0; kind < KINDS; kind++)
        for (int how = 0; how < RECOVERIES; how++) {
            const int number = kind == OLD_NAME ? 41 : 42;
            char name[0x80];
            reset();
            srv.same_name = kind == OLD_NAME;
            srv.dir_errno = kind == FOLDERS_UNREAD ? EIO : 0;
            env.killed_at = t0 + 8 * S;
            CHECK(run_worker() == KILLED && srv.status == 3 && !fixed.n);
            clip_name(name, sizeof name, number);
            CHECK(mark.exists && !strncmp(mark.text, NO_CLIP "v2 ", sizeof(NO_CLIP "v2 ") - 1) && strstr(mark.text, name));
            srv.same_name = 0;
            env.stop_at = how == NEW_WORKER ? mono_us + 10 * S : 0;
            const int code = recover(how);
            /* A restarted service that still names the clip gives it no length, and that is said. */
            CHECK(code == (how == RESTARTED_SAME_NAME ? 2 : 0) && !mark.exists);
            CHECK(fixed.n == (how == NEW_WORKER ? 2 : 1));
            if (how == STILL_RECORDING || how == NEW_WORKER)
                CHECK(is_fixed(0, number, 5000, 9000));
            else
                CHECK(is_fixed(0, number, 0, 0));
            if (how == NEW_WORKER)
                CHECK(is_fixed(1, number + 1, 5000, 10000) && !strcmp(seen.state, "saved"));
        }
}
/* Each file, and each start, has to be known as ours anew. */
static void test_the_marker_names_no_clip_until_it_is_ours(void) {
    /* DJI goes on in a file that got nothing yet, and the folders cannot be read */
    srv.dir_errno = EIO;
    srv.split_at = srv.frozen_at = t0 + 6 * S;
    env.killed_at = t0 + 19 * S / 2;
    CHECK(run_worker() == KILLED && rec.files == 2 && !strcmp(mark.text, NO_CLIP));
    CHECK(fixed.n == 1 && is_fixed(0, 42, 4000, 6000)); /* the one before it was judged meanwhile */
    CHECK(run_stop() == 2 && fixed.n == 1 && !mark.exists);
    /* DJI stopped by itself, and the worker is killed within the next start */
    reset();
    srv.block_start = 3 * S;
    srv.foreign_every = 8 * S;
    env.killed_at = t0 + 14 * S;
    CHECK(run_worker() == KILLED && srv.starts == 2 && fixed.n == 1 && !strcmp(mark.text, NO_CLIP));
    /* until the file grows, and from then on */
    reset();
    srv.same_name = 1;
    srv.empty_file = 1;
    env.killed_at = t0 + 5 * S;
    CHECK(run_worker() == KILLED && !strcmp(mark.text, NO_CLIP));
    reset();
    srv.same_name = 1;
    env.killed_at = t0 + 5 * S;
    CHECK(run_worker() == KILLED && strstr(mark.text, SD "DJI_0041.MOV\n"));
}

static void test_recovery_requires_the_original_file(void) {
    /* Every truncated prefix or single-byte change fails closed, even with
     * the longest possible filename and a boot line that still matches. */
    char path[0x100], recovered[0x100], original[DR_MARK_CAP];
    memset(path, 'a', sizeof path);
    memcpy(path, SD, sizeof SD - 1);
    path[sizeof path - 1] = 0;
    leave_marker(path);
    rec.mark = FD_MARK;
    CHECK(dr_mark_read(recovered) && !strcmp(recovered, path));
    strcpy(original, mark.text);
    for (size_t i = 0; original[i]; ++i) {
        strcpy(mark.text, original);
        mark.text[i] = 0;
        (void)dr_mark_read(recovered);
        CHECK(!*recovered && !rec.recovery.fingerprint);
        strcpy(mark.text, original);
        mark.text[i] ^= 1;
        (void)dr_mark_read(recovered);
        CHECK(!*recovered && !rec.recovery.fingerprint);
    }

    for (int how = 0; how < 8; ++how) {
        reset();
        env.killed_at = t0 + 5 * S;
        srv.no_sample = how == 7;
        CHECK(run_worker() == KILLED && mark.exists && !fixed.n);
        if (how == 7)
            CHECK(!strcmp(mark.text, NO_CLIP));
        else
            CHECK(strstr(mark.text, "DJI_0042.MOV"));
        switch (how) {
        case 0: srv.replaced = 1; break; /* inode */
        case 1: srv.replaced = 2; break; /* same inode, other bytes */
        case 2: mark.text[0] = 'X'; break;
        case 3: mark.text[strlen(mark.text) - 1] = 0; break;
        case 4: strstr(mark.text, "0042")[3] = '1'; break; /* torn record */
        case 5: strcpy(mark.text, NO_CLIP SD "DJI_0042.MOV\n"); break;
        case 6: srv.clip_ms = 1; break; /* truncated */
        }
        (void)recover(RESTARTED_PLACEHOLDER);
        CHECK(!mark.exists && !fixed.n && !rec.good[0]);
    }
}

#define RUN(test) (reset(), test(), printf("PASS " #test "\n"), count++)
int main(void) {
    int count = 0;
    RUN(test_record_and_stop);
    RUN(test_connects_late);
    RUN(test_never_connects);
    RUN(test_not_available);
    RUN(test_blocked_start);
    RUN(test_start_answers);
    RUN(test_never_records);
    RUN(test_same_name_again);
    RUN(test_no_room_for_the_marker);
    RUN(test_orphan_at_start);
    RUN(test_marker_kept_by_another);
    RUN(test_foreign_stop_once);
    RUN(test_foreign_stop_four_times);
    RUN(test_split_by_dji);
    RUN(test_slow_stop);
    RUN(test_service_lost);
    RUN(test_parent_gone_and_sigterm);
    RUN(test_stop_while_it_starts);
    RUN(test_orphan_stop_run);
    RUN(test_nothing_is_written);
    RUN(test_length_or_bytes_are_enough);
    RUN(test_clip_stops_growing);
    RUN(test_only_the_newest_file_is_empty);
    RUN(test_left_over_clip_that_is_none);
    RUN(test_errors_reach_the_log);
    RUN(test_ten_seconds_without_a_byte);
    RUN(test_bytes_that_were_seen_do_not_end_it);
    RUN(test_no_bytes_and_no_takeover);
    RUN(test_left_over_clip_is_not_this_one);
    RUN(test_two_splits_while_the_first_file_is_open);
    RUN(test_only_a_whole_clip_is_saved);
    RUN(test_a_restart_without_a_clip_is_not_saved_by_the_first);
    RUN(test_an_untouched_older_clip_is_not_the_recording);
    RUN(test_an_old_name_with_a_new_clip_is_saved);
    RUN(test_one_bad_look_does_not_condemn_a_split_file);
    RUN(test_an_old_clip_the_card_does_not_answer_about);
    RUN(test_an_unknown_name_is_saved_once_it_is_written_to);
    RUN(test_a_clip_that_cannot_be_asked_for_is_not_saved);
    RUN(test_an_older_clip_behind_the_placeholder);
    RUN(test_a_real_recording_without_a_look_at_the_folders);
    RUN(test_a_short_clip_is_new_by_its_name);
    RUN(test_a_deleted_name_is_free);
    RUN(test_a_full_or_slow_card);
    RUN(test_what_the_card_calls_its_files);
    RUN(test_whose_clip_is_it);
    RUN(test_a_stop_while_the_card_is_looked_through);
    RUN(test_an_untouched_older_clip_survives_a_lost_worker);
    RUN(test_a_new_clip_is_repaired_after_a_lost_worker);
    RUN(test_the_marker_names_no_clip_until_it_is_ours);
    RUN(test_recovery_requires_the_original_file);
    printf("n3_djirec: %d scenarios passed\n", count);
    return 0;
}
