/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Recording with DJI's own recorder (dji_media_server) in a process of its own: n3_analog_disp --djirec.
 *
 * A call to that recorder can block for seconds: about 5 s while the service is missing, and while it opens or closes a
 * file on a slow card. So one thread makes all the calls. The main thread never does: it keeps avc.status fresh and
 * watches avc.request, the signals, the parent and the time the other thread has left.
 *
 * DJI's recording goes on when its client dies. djirec.active says that one may be running: made before the start,
 * locked by this process as long as it lives, removed when DJI's recorder is idle. Whoever finds it without the lock
 * runs --djirec-stop. It names a clip only once that is known to be of this recording: DJI may name an old one and never
 * open it, and whoever comes later cannot tell. Without a clip in it only DJI's recording is ended.
 *
 * "Recording" is only what DJI's recorder says. On one pilot's goggles it said so and wrote no file (issue 81). So the
 * clip has to grow while it records, its file has to hold bytes within 10 s, and only a clip that n3_mov_fix.h finds
 * structurally complete, with a length, counts as saved. Anything else ends this process with an error, and our own recorder follows
 * (n3_dvr.h). The client interface is written from what the library exports; no DJI code is included. */
#include "n3_mov_fix.h"
#include <dirent.h>
#include <stddef.h>
#include <strings.h>
#define NO_DJIREC_PATH DVR_DIR "no_dji_rec" /* the opt-out; the launcher pauses the service then */
#define DR_STEP_US 100000u
#define DR_CONNECT_US 6000000ull
#define DR_RETRY_US 3000000ull  /* the recorder still closes the last file; or the service does not answer */
#define DR_BEGIN_US 4000000ull  /* start accepted, not recording yet (goggles: 1.1 s) */
#define DR_END_US 25000000ull   /* closing the file (goggles: 0.7 s; a slow card needs longer) */
#define DR_CALL_US 10000000ull  /* any other call */
#define DR_SPLIT_US 2000000ull  /* until DJI has closed the file before a split; also between two looks at it */
#define DR_SPLIT_TRIES 4        /* so often while DJI records; after that only once more, when DJI is idle */
#define DR_PENDING_MAX 4        /* files before a split that are not judged yet */
#define DR_RESTARTS 3           /* new files after a stop nobody asked for */
#define DR_DATA_US 4000000ull   /* it says it records, but the clip has not begun to grow */
#define DR_STALL_US 6000000ull  /* the clip has stopped growing: neither its length nor its bytes */
#define DR_BYTES_US 10000000ull /* DJI counts the time, but there is no file or nothing in it */
#define DR_SAY_US 5000000ull    /* between two log lines about the same trouble */
#define DR_ERRORS 8u            /* DJI's last error numbers, for the log */
#define DR_STAT_TRIES 3         /* so often is a file asked for, a step apart, before an error counts */
#define DR_SCAN_US 2000000ull   /* before a start: so long do we look through the card, then the recording has to begin */
#define DR_PREV_MAX 2048        /* clips from before the start that we remember */
#define DR_REL_MAX 64           /* room for the name of a clip behind DR_CARD: DJI's have 21 characters */
#define DR_CARD SD_ROOT "/DCIM/"

/* ---- DJI's interface. The service aborts on a wrong size, so the layout is pinned. ---- */
enum { DR_OFF, DR_IDLE, DR_STARTING, DR_RECORDING, DR_STOPPING }; /* status of a recorder */
enum { DR_E_BINDER = -1001, DR_E_ABSENT = -1004, DR_E_BUSY = -1005 };
typedef struct {
    uint32_t mask, id, dev_index, file_type, status, reserved0;
    int64_t total_ms, clip_ms; /* all files of this recording, the current one */
    uint8_t reserved1[0x54 - 0x28];
    char path[0x100];
    uint8_t reserved2[0x258 - 0x154];
} dr_param;
_Static_assert(sizeof(dr_param) == 0x258 && offsetof(dr_param, status) == 0x10 && offsetof(dr_param, total_ms) == 0x18 &&
                   offsetof(dr_param, clip_ms) == 0x20 && offsetof(dr_param, path) == 0x54, "N3 recorder ABI");
#define DR_GET_MASK 0x19u /* status, times, path */
typedef struct {
    void (*time)(void *user, int id, int64_t total_ms, int64_t clip_ms);
    void (*status)(void *user, int id, int status);
    void (*error)(void *user, int id, int error);
    void (*server_died)(void *user);
} dr_callbacks;
static struct {
    int (*start)(void *client, int id);
    int (*stop)(void *client, int id);
    int (*get)(void *client, dr_param *p);
} dr_api;
static uint64_t dr_client[0x78 / 8]; /* the C++ object; never destroyed, the process just ends */

/* ---- Shared by the two threads and DJI's callbacks ---- */
static struct {
    _Atomic int status;       /* of the normal recorder, -1 not known yet */
    _Atomic unsigned starts;  /* how often it began to record */
    _Atomic int died, error;
    _Atomic int errors[DR_ERRORS];
    _Atomic unsigned n_errors;
    _Atomic int stop;         /* asked for: request gone, signal, parent gone */
    _Atomic int done;         /* the calls are over: exit code + 1 */
    _Atomic uint64_t limit;   /* the calling thread is stuck after this time */
    _Atomic int recorded;
    pthread_mutex_t lock;     /* only for copying what follows */
    int active, news;
    unsigned segment, frames;
    char state[48], path[160];
} dr = {.status = -1, .lock = PTHREAD_MUTEX_INITIALIZER};

/* DJI's recorder waits for these: they only store. */
static void dr_on_time(void *user, int id, int64_t total_ms, int64_t clip_ms) {
    (void)user, (void)id, (void)total_ms, (void)clip_ms;
}
static void dr_on_status(void *user, int id, int status) {
    (void)user;
    if (id)
        return; /* the recorders for the background and the stream */
    dr.status = status;
    if (status == DR_RECORDING)
        dr.starts++;
}
static void dr_on_error(void *user, int id, int error) {
    (void)user;
    if (id)
        return;
    const unsigned n = dr.n_errors;
    dr.error = error;
    dr.errors[n % DR_ERRORS] = error;
    dr.n_errors = n + 1; /* only DJI's thread writes it */
}
static void dr_on_died(void *user) {
    (void)user;
    dr.died = 1;
}

#ifndef N3_DJIREC_TEST /* the host test has its own */
#include <sys/system_properties.h>
static void dr_process(int watched) {
    prctl(PR_SET_NAME, "n3_avc", 0, 0, 0); /* the launcher waits for this name */
    if (watched) {
        signal(SIGTERM, on_sig);
        signal(SIGINT, on_sig);
    }
    /* posix_spawn inherits the class, cores and nice value of the renderer's thread. A starved process would hold up
     * DJI's recorder, which waits for each callback. */
    struct sched_param normal = {0};
    cpu_set_t cores;
    CPU_ZERO(&cores);
    for (int i = 1; i <= 3; ++i)
        CPU_SET(i, &cores);
    (void)sched_setscheduler(0, SCHED_OTHER, &normal);
    (void)sched_setaffinity(0, sizeof cores, &cores);
    (void)setpriority(PRIO_PROCESS, 0, -4);
}
/* A session that the PC started: SELinux keeps it from the service and from the card. */
static int dr_is_su(void) {
    char context[64] = "";
    int fd = open("/proc/self/attr/current", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)!read(fd, context, sizeof context - 1);
        close(fd);
    }
    return !strncmp(context, "u:r:su:", 7);
}
static int dr_service_runs(void) {
    char value[PROP_VALUE_MAX] = "";
    __system_property_get("init.svc.dji_media_server", value);
    return !strcmp(value, "running");
}
static int dr_room(void) {
    struct statfs s;
    return statfs(SD_ROOT, &s) || space_for_sample(s.f_bavail, s.f_bsize);
}
#endif

/* ---- The calling thread ---- */
/* What we saw of one file since DJI has named it. Two looks that differ prove that DJI writes to it, and so do bytes in a
 * file that was not there or empty before. Each file has its own: the one after a split says nothing about the one before. */
typedef struct {
    int have, empty, changed; /* id is the first look at bytes; it was missing or empty; it is written since the start */
    mov_prev id;
    mov_guard guard; /* once observed, follows this file even across a split */
} dr_seen;
typedef struct {
    char path[0x100];
    int64_t ms; /* its length, -1 not known; only once it is measured */
    int measured, tries;
    uint64_t due; /* look at it then; UINT64_MAX: only when DJI's recorder is idle */
    dr_seen seen;
} dr_old;
/* A clip on the card from before DJI's last start. DJI may name it and never open it. */
enum { DR_PREV_KNOWN, DR_PREV_UNKNOWN }; /* id is from before the start; it is there, but the card did not say more */
typedef struct {
    char rel[DR_REL_MAX]; /* the path behind DR_CARD */
    int kind;
    mov_prev id;
} dr_prev;
static dr_prev dr_prev_room[DR_PREV_MAX]; /* not in rec: that one is not all zeros, so this would be 230 KB of the program */
static struct {
    char path[0x100]; /* the file of this recording, "" until DJI has named it */
    int owned;        /* that file is known to be of this recording, so djirec.active names it */
    dr_old old[DR_PENDING_MAX]; /* the files before a split that are not judged yet, the oldest first */
    int n_old;
    char good[0x100]; /* the last clip that is saved */
    const char *bad;  /* why a closed clip is none; NULL: all of them are clips, or not judged yet */
    unsigned files, errors_said;
    unsigned start_files; /* of them, those since DJI's last start: a restart may use a name again */
    dr_seen seen;    /* of the file in path */
    /* The card right before that start. The file DJI had named last and our last good clip come first: whatever happens
     * while the rest is read, we know about those two. */
    dr_prev *prev;
    int n_prev;
    int dir_scanned; /* all clips are in prev: any other one is new. 0: the card failed, was too slow or has too many */
    char absent[2][DR_REL_MAX]; /* those of the two that were not there */
    int n_absent;
    uint64_t silent;
    int64_t closed_ms; /* length of this recording's measured files */
    int64_t before_ms; /* of all files before the current one, by DJI's last answer */
    int mark;
    mov_guard recovery;
    int64_t seen_ms, seen_size; /* how far the recording had got at grown_at */
    uint64_t grown_at;
    int grew;
    /* The bytes alone: a counted length is no proof of a file. */
    int byte_seen, no_bytes;  /* the current file has held some; the 10 s are over */
    uint64_t byte_at;         /* the last time it did, or the start of the recording or of the file */
    uint64_t byte_err_since;  /* the file is there, but cannot be asked (not ENOENT); 0: it can */
    uint64_t size_at, max_gap; /* its last growth, and the longest time between two */
    uint64_t said_at;
} rec = {.mark = -1};

static void dr_limit(uint64_t us) {
    dr.limit = now_us() + us;
}
static void dr_say(int active, const char *state) {
    pthread_mutex_lock(&dr.lock);
    dr.active = active;
    dr.news = 1;
    snprintf(dr.state, sizeof dr.state, "%s", state);
    pthread_mutex_unlock(&dr.lock);
}
static int dr_finish(int code, const char *state) {
    fprintf(stderr, "DJI recorder: %s, exit %d\n", state, code);
    dr_say(0, state);
    return code;
}
static int dr_get(dr_param *p) {
    memset(p, 0, sizeof *p);
    p->mask = DR_GET_MASK;
    int rc = dr_api.get(dr_client, p);
    p->path[sizeof p->path - 1] = 0;
    return rc;
}
/* DJI's callback only stores its errors. */
static void dr_say_errors(void) {
    const unsigned n = dr.n_errors;
    if (n - rec.errors_said > DR_ERRORS)
        rec.errors_said = n - DR_ERRORS;
    for (; rec.errors_said != n; rec.errors_said++)
        fprintf(stderr, "DJI recorder: error %d from DJI\n", (int)dr.errors[rec.errors_said % DR_ERRORS]);
}
/* The service is gone, or has not answered for a while. */
static int dr_lost(int rc) {
    if (rc != DR_E_BINDER && rc != DR_E_ABSENT)
        rec.silent = 0;
    else if (!rec.silent)
        rec.silent = now_us();
    return dr.died || (rec.silent && now_us() - rec.silent > DR_RETRY_US);
}
/* A client under its own name. The library's create call knows only the name of DJI's menu, which would lose its own
 * connection to the recorder. */
static int dr_client_open(void) {
    static const _Alignas(8) char name[24] = "\x10" "odji_rec"; /* a std::string of 8 characters */
    static const dr_callbacks calls = {dr_on_time, dr_on_status, dr_on_error, dr_on_died};
    void *lib = dlopen("libMediaRecorderClient.so", RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "DJI recorder: %s\n", dlerror());
        return -1;
    }
    void (*make)(void *, const void *, const dr_callbacks *, void *) = dlsym(lib,
        "_ZN3dji19MediaRecorderClientC1ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE20media_rec_callback_tPv");
    int (*connect)(void *) = dlsym(lib, "_ZN3dji19MediaRecorderClient5startEv");
    dr_api.start = dlsym(lib, "media_recorder_start");
    dr_api.stop = dlsym(lib, "media_recorder_stop");
    dr_api.get = dlsym(lib, "media_recorder_get_param");
    if (!make || !connect || !dr_api.start || !dr_api.stop || !dr_api.get) {
        fprintf(stderr, "DJI recorder: unknown library\n");
        return -1;
    }
    make(dr_client, name, &calls, NULL);
    connect(dr_client); /* always 0; without the service it blocks about 5 s and keeps trying by itself */
    return 0;
}
/* Until the service answers and its recorder has at least this status. */
static int dr_connect(int least, dr_param *p) {
    const uint64_t until = now_us() + DR_CONNECT_US;
    dr_limit(DR_CONNECT_US + 1000000u);
    if (dr_client_open())
        return -1;
    while (!dr.stop) {
        if (!dr_get(p)) {
            int unknown = -1; /* a callback knows better */
            atomic_compare_exchange_strong(&dr.status, &unknown, (int)p->status);
            if (dr.status >= least)
                return 0;
        }
        if (now_us() >= until || !dr_service_runs()) /* the launcher pauses a service that crashed */
            break;
        usleep(DR_STEP_US);
    }
    return -1;
}

/* ---- djirec.active: the boot's id, then the clip's path once the clip is known to be ours (rec.owned) ---- */
static void dr_boot_id(char id[40]) {
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    int n = fd < 0 ? 0 : (int)read(fd, id, 39);
    if (fd >= 0)
        close(fd);
    id[n > 0 ? n : 0] = 0;
    id[strcspn(id, "\n")] = 0;
}
/* 1 ours, 0 there is none, -1 another process keeps it. */
static int dr_mark_take(int make) {
    dr_limit(DR_CALL_US);
    for (uint64_t until = now_us() + DR_RETRY_US; now_us() < until; usleep(DR_STEP_US)) {
        struct stat held, now;
        int fd = open(DJIREC_ACTIVE, O_RDWR | O_CLOEXEC | O_NOFOLLOW | (make ? O_CREAT : 0), 0644);
        if (fd < 0)
            return errno == ENOENT ? 0 : -1;
        /* The menu tries the lock for a moment, and the last owner may just have removed the file. */
        if (!flock(fd, LOCK_EX | LOCK_NB) && !fstat(fd, &held) && !stat(DJIREC_ACTIVE, &now) && held.st_ino == now.st_ino) {
            (void)fchmod(fd, 0644); /* for the menu, whatever our umask */
            rec.mark = fd;
            return 1;
        }
        close(fd);
    }
    return -1;
}
/* The launcher reads only the boot line. A legacy, damaged or incomplete
 * second line gives permission to stop the service, never to modify a file.
 * v2 has five fixed-width hex fields and the path. The last field checks
 * the whole record with that field zeroed, including the boot ID and path. */
enum { DR_MARK_CAP = 512, DR_HEX = 16, DR_FIELDS = 5 };
static int dr_mark_read(char path[0x100]) {
    char text[DR_MARK_CAP] = "", boot[40];
    const int n = (int)pread(rec.mark, text, sizeof text - 1, 0);
    path[0] = 0;
    rec.recovery = (mov_guard){0};
    dr_boot_id(boot);
    const size_t line = strlen(boot);
    if (!line || n <= (int)line || memcmp(text, boot, line) || text[line] != '\n')
        return 0;
    char *second = text + line + 1;
    const size_t head = line + 1 + 3 + DR_FIELDS * DR_HEX + 1;
    if (n >= (int)sizeof text - 1 || (size_t)n <= head + 1 || (size_t)n - head > 0x100 ||
        memcmp(second, "v2 ", 3) || text[head - 1] != ' ' || text[n - 1] != '\n' ||
        memchr(text, 0, (size_t)n) || memchr(second, '\n', (size_t)n - line - 2))
        return 1;
    char *hex = second + 3;
    uint64_t fields[DR_FIELDS] = {0};
    for (int i = 0; i < DR_FIELDS * DR_HEX; i++) {
        const char *digits = "0123456789abcdef", *d = strchr(digits, hex[i]);
        if (!d)
            return 1;
        fields[i / DR_HEX] = (fields[i / DR_HEX] << 4) | (unsigned)(d - digits);
    }
    memset(hex + 4 * DR_HEX, '0', DR_HEX);
    if (mov_checksum(text, (size_t)n) != fields[4] || fields[2] < MOV_SAMPLE_END || fields[2] > INT64_MAX || !fields[3])
        return 1;
    text[n - 1] = 0;
    memcpy(path, text + head, (size_t)n - head);
    rec.recovery.id = (mov_prev){.dev = fields[0], .ino = fields[1], .size = (int64_t)fields[2]};
    rec.recovery.fingerprint = fields[3];
    return 1;
}
/* In place: the lock belongs to this inode. NULL guard leaves only the boot line. */
static int dr_mark_write(const char *path, const mov_guard *guard) {
    char text[DR_MARK_CAP], boot[40];
    dr_boot_id(boot);
    if (!boot[0])
        return -1;
    int n = snprintf(text, sizeof text, "%s\n", boot);
    if (guard) {
        const int start = n;
        if (!guard->fingerprint || strchr(path, '\n'))
            return -1;
        n += snprintf(text + start, sizeof text - (size_t)start, "v2 %016llx%016llx%016llx%016llx0000000000000000 %s\n",
                      (unsigned long long)guard->id.dev, (unsigned long long)guard->id.ino,
                      (unsigned long long)guard->id.size, (unsigned long long)guard->fingerprint, path);
        if (n <= start || n >= (int)sizeof text)
            return -1;
        char check[DR_HEX + 1];
        snprintf(check, sizeof check, "%016llx", (unsigned long long)mov_checksum(text, (size_t)n));
        memcpy(text + start + 3 + 4 * DR_HEX, check, DR_HEX);
    }
    if (pwrite(rec.mark, text, (unsigned)n, 0) == n && !ftruncate(rec.mark, n))
        return 0;
    fprintf(stderr, "DJI recorder: %s not written: %s\n", DJIREC_ACTIVE, strerror(errno));
    return -1;
}
static void dr_mark_drop(void) {
    if (rec.mark < 0)
        return;
    unlink(DJIREC_ACTIVE);
    close(rec.mark);
    rec.mark = -1;
}

/* ---- Clips ---- */
/* Bytes in the clip, -1 if there is no such file. */
static int64_t dr_size(const char *path, struct stat *st) {
    if (stat(path, st))
        return -1;
    if (S_ISREG(st->st_mode))
        return (int64_t)st->st_size;
    errno = EINVAL;
    return -1;
}
static int dr_on_card(const char *path) {
    return !strncmp(path, DR_CARD, sizeof DR_CARD - 1);
}
/* Only for a path on the card. */
static const char *dr_rel(const char *path) {
    return path + sizeof DR_CARD - 1;
}
/* One budget for the initial names, both directory levels and every retry.
 * A blocking system call can overrun it. Never start another after it expires. */
static int dr_scan_done(uint64_t until) {
    return until && (dr.stop || now_us() >= until);
}
static void dr_retry_pause(uint64_t until) {
    uint64_t now = now_us();
    if (!until || (now < until && !dr.stop))
        usleep(until && until - now < DR_STEP_US ? (unsigned)(until - now) : DR_STEP_US);
}
/* A card that is busy or was just asleep can fail one call, and "there is no file" is an answer of its own. 0, or -1 and
 * errno after the last try. until: scan deadline or zero. Never for a clip that is finished:
 * its verdict comes after the stop. */
static int dr_stat_retry(const char *path, struct stat *st, uint64_t until) {
    for (int left = DR_STAT_TRIES;; dr_retry_pause(until)) {
        if (dr_scan_done(until)) {
            errno = ECANCELED;
            return -1;
        }
        if (!stat(path, st))
            return 0;
        if (errno == ENOENT || !--left)
            return -1;
    }
}
/* The file systems of SD cards do not tell capital letters from small ones, so DJI's spelling may not be the card's. */
static const dr_prev *dr_prev_find(const char *path) {
    if (!dr_on_card(path))
        return NULL;
    for (int i = 0; i < rec.n_prev; i++)
        if (!strcasecmp(dr_rel(path), rec.prev[i].rel))
            return &rec.prev[i];
    return NULL;
}
/* Is there room for its name in our lists? Only for a path on the card. */
static int dr_rel_fits(const char *path) {
    return strlen(dr_rel(path)) < DR_REL_MAX;
}
static void dr_rel_copy(char *to, const char *path) {
    memcpy(to, dr_rel(path), strlen(dr_rel(path)) + 1);
}
/* A file before the start, on the card and with a name that fits. 1 it is in the list, or a folder; 0 it is not: the list
 * is full, or a stop came; -1 the card says that there is no such file. What it does not answer about is kept as unknown: an
 * old clip that is forgotten here would count as this recording's later. */
static int dr_prev_add(const char *path, uint64_t until) {
    struct stat st;
    dr_prev prev = {.kind = DR_PREV_KNOWN};
    if (dr_prev_find(path))
        return 1;
    if (!dr_stat_retry(path, &st, until)) {
        if (!S_ISREG(st.st_mode))
            return 1;
        prev.id = mov_prev_of(&st);
    } else if (errno == ENOENT)
        return -1;
    else if (errno == ECANCELED)
        return 0;
    else {
        fprintf(stderr, "DJI recorder: before the start %s cannot be asked for: %s\n", path, strerror(errno));
        prev.kind = DR_PREV_UNKNOWN;
    }
    if (rec.n_prev == DR_PREV_MAX)
        return 0;
    dr_rel_copy(prev.rel, path);
    rec.prev[rec.n_prev++] = prev;
    return 1;
}
/* All files in DCIM and in its folders; no deeper. 1: every one of them is in the list now. depth: 0 for DCIM. A stop ends
 * it at the next name or try. */
static int dr_scan(const char *folder, int depth, uint64_t until) {
    DIR *dir = NULL;
    for (int left = DR_STAT_TRIES; dr_scan_done(until) || !(dir = opendir(folder)); dr_retry_pause(until)) {
        if (dr_scan_done(until))
            return 0;
        if (errno == ENOENT)
            return 1;
        if (errno == ENOTDIR && depth)
            return dr_prev_add(folder, until) != 0; /* a file next to the folders */
        if (!--left) {
            fprintf(stderr, "DJI recorder: before the start %s cannot be opened: %s\n", folder, strerror(errno));
            return 0;
        }
    }
    int whole = 1, end = 0;
    while (whole && !end && !dr_scan_done(until)) {
        char path[0x100];
        errno = 0; /* NULL is also the end of the folder */
        const struct dirent *entry = readdir(dir);
        if (dr_scan_done(until))
            break;
        if (!entry) {
            whole = !errno;
            end = 1;
            continue;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        const int n = snprintf(path, sizeof path, "%s/%s", folder, entry->d_name);
        if (n >= (int)sizeof path || !dr_rel_fits(path))
            continue; /* no name of DJI's; dr_in_scan() knows that these are left out */
        whole = depth ? dr_prev_add(path, until) != 0 : dr_scan(path, 1, until);
    }
    closedir(dir);
    return whole && end;
}
/* Would dr_scan() have found this file? The same path in another spelling is not one it knows. */
static int dr_in_scan(const char *path) {
    if (!dr_on_card(path))
        return 0;
    const char *rel = dr_rel(path), *slash = strchr(rel, '/');
    return dr_rel_fits(path) && *rel != '.' && *rel != '/' && (!slash || !strchr(slash + 1, '/'));
}
/* Right before a start. newest: the file DJI has named last. Before the first recording that is a placeholder which is not
 * on the card, and any clip that DJI names later can be an old one. So all of them are written down. */
static void dr_prev_take(const char *newest) {
    const char *const names[] = {newest, rec.good};
    dr_limit(DR_CALL_US);
    const uint64_t until = now_us() + DR_SCAN_US;
    const int card = sd_card_present(); /* without it nothing is there, and that says nothing about its files */
    rec.prev = dr_prev_room;
    rec.n_prev = rec.n_absent = rec.dir_scanned = 0;
    for (int i = 0; i < 2; i++)
        if (dr_on_card(names[i]) && dr_rel_fits(names[i]) && dr_prev_add(names[i], until) < 0 && card)
            dr_rel_copy(rec.absent[rec.n_absent++], names[i]);
    if (dr.stop)
        return;
    rec.dir_scanned = dr_scan(SD_ROOT "/DCIM", 0, until) && card;
    fprintf(stderr, "DJI recorder: %d files on the card before the start%s\n", rec.n_prev,
            rec.dir_scanned ? "" : ", maybe more: a clip has to grow before it counts");
}
/* The card has said before the start that there is no such file. */
static int dr_prev_none(const char *path) {
    if (rec.dir_scanned && dr_in_scan(path))
        return !dr_prev_find(path);
    for (int i = 0; i < rec.n_absent && dr_on_card(path); i++)
        if (!strcasecmp(dr_rel(path), rec.absent[i]))
            return 1;
    return 0;
}
/* Every look at a file after the start goes through here. st: NULL without an answer, why is its errno. A file that is
 * missing together with the card can come back with it. */
static void dr_look(dr_seen *seen, const struct stat *st, int why) {
    if (st ? !st->st_size : why == ENOENT && sd_card_present())
        seen->empty = 1;
    else if (!st)
        return;
    else if (seen->empty)
        seen->changed = 1;
    else if (!seen->have) {
        seen->id = mov_prev_of(st);
        seen->have = 1;
    } else if (!mov_prev_is(&seen->id, st))
        seen->changed = 1;
}
/* Whose bytes are these? NEW: of this recording. UNCHANGED: still the clip from before the start; any write, or a new
 * file under the same name, ends that. UNKNOWN: nobody can say, so it is not touched and never counts as saved.
 * st: NULL without an answer, stat_errno says why. */
enum { DR_OWN_NEW, DR_OWN_UNCHANGED, DR_OWN_UNKNOWN };
static int dr_prev_state(const char *path, const struct stat *st, int stat_errno, const dr_seen *seen) {
    const dr_prev *prev = dr_prev_find(path);
    const int known = prev && prev->kind == DR_PREV_KNOWN, none = dr_prev_none(path);
    if (none)
        return DR_OWN_NEW;
    if (!st)
        return stat_errno == ENOENT ? DR_OWN_NEW : DR_OWN_UNKNOWN;
    if (known)
        return mov_prev_is(&prev->id, st) ? DR_OWN_UNCHANGED : DR_OWN_NEW;
    return seen->changed ? DR_OWN_NEW : DR_OWN_UNKNOWN;
}
static const char dr_not_yet[] = "not closed yet";
/* Is it a clip? Then also right speed and our mark, once DJI has closed the file. ms below 0: the length is not known,
 * only the mark. NULL: passed the structural check. Otherwise the reason for failure. wait: DJI may still be closing it, so a file that
 * is not complete, or that the card gives no answer about, is dr_not_yet and no verdict.
 * Whose file it is comes first: without an answer to that nothing is opened for writing. seen: what we saw of it since the
 * start; NULL: only for the clip that djirec.active names, which its worker knew to be its own. */
static const char *dr_fix(const char *path, int64_t ms, int wait, dr_seen *seen) {
    const char *bad = NULL;
    struct stat st;
    dr_limit(DR_END_US);
    if (!dr_on_card(path)) {
        fprintf(stderr, "DJI recorder: no clip on the card (\"%s\"), %lld ms\n", path, (long long)ms);
        return "error:no file";
    }
    const int why = dr_stat_retry(path, &st, 0) ? errno : S_ISREG(st.st_mode) ? 0 : EINVAL; /* a folder is no file */
    if (seen)
        dr_look(seen, why ? NULL : &st, why);
    if (why) {
        bad = wait ? dr_not_yet : why == ENOENT || why == EINVAL ? "error:no file" : "error:bad file";
        fprintf(stderr, "DJI recorder: %s %lld ms: %s (file errno %d %s)\n", path, (long long)ms, bad, why, strerror(why));
        return bad;
    }
    mov_guard expected = seen ? seen->guard : rec.recovery;
    const int own = seen ? dr_prev_state(path, &st, 0, seen) :
                    expected.fingerprint ? DR_OWN_NEW : DR_OWN_UNKNOWN;
    int done = MOV_FIX_UNCHANGED;
    errno = 0;
    if (own == DR_OWN_NEW && (!expected.id.size || mov_continues(&expected.id, &st))) {
        expected.id = mov_prev_of(&st);
        done = mov_fix_file_checked(path, ms > 0 ? (uint64_t)ms : 0, &expected);
    }
    const int fix_errno = done == MOV_FIX_OPEN_ERR || done == MOV_FIX_WRITE_ERR ? errno : 0;
    if (done == MOV_FIX_UNCHANGED) { /* it may be a good clip, but of an earlier recording: it stays as it is */
        fprintf(stderr, "DJI recorder: %s ownership %s, left untouched, %lld ms\n", path,
                own == DR_OWN_NEW ? "changed or unverifiable" : own == DR_OWN_UNKNOWN ? "unknown" : "unchanged from before",
                (long long)ms);
        return "error:no data";
    }
    const int64_t size = (int64_t)st.st_size;
    if (wait && (done == MOV_FIX_INCOMPLETE || (done == MOV_FIX_OPEN_ERR && fix_errno != ENOENT)))
        bad = dr_not_yet;
    else if (!size)
        bad = "error:empty file";
    else if (!ms)
        bad = "error:no data";
    else if (done == MOV_FIX_UNVERIFIED) /* it may well play, so it stays; but nobody has seen that it does */
        bad = "error:unverified file";
    else if (done != MOV_FIX_VALID_UNCHANGED && done != MOV_FIX_REPAIRED) /* not readable, not finished or no clip */
        bad = "error:bad file";
    fprintf(stderr, "DJI recorder: %s %lld ms, repair %d, %lld bytes%s", path, (long long)ms, done, (long long)size,
            bad ? "" : "\n");
    if (bad)
        fprintf(stderr, ": %s (repair errno %d %s)\n", bad, fix_errno, fix_errno ? strerror(fix_errno) : "-");
    else
        snprintf(rec.good, sizeof rec.good, "%s", path);
    return bad;
}
/* The length of the newest file before a split: what the closed files have grown by. Once for each file, and as late as
 * it can be: DJI's answer right at the split may have the new name with the old times. */
static void dr_measure_old(void) {
    dr_old *o = rec.n_old ? &rec.old[rec.n_old - 1] : NULL;
    if (!o || o->measured)
        return;
    const int64_t ms = rec.before_ms - rec.closed_ms;
    o->ms = ms > 0 ? ms : -1;
    o->measured = 1;
    rec.closed_ms = rec.before_ms;
}
/* The oldest file before a split. 0: DJI is not done with it (only with `wait`), 1 judged and out of the list. */
static int dr_judge_old(int wait) {
    dr_old *o = &rec.old[0];
    if (rec.n_old == 1)
        dr_measure_old(); /* the others were when the next one came */
    const char *bad = NULL;
    struct stat st;
    int only_named = 0; /* nothing counted, and no sign of a write: no file of this recording */
    if (o->ms <= 0 && !dr_stat_retry(o->path, &st, 0)) {
        dr_look(&o->seen, &st, 0);
        only_named = dr_prev_state(o->path, &st, 0, &o->seen) != DR_OWN_NEW;
    }
    if (only_named)
        rec.start_files--;
    else
        bad = dr_fix(o->path, o->ms, wait, &o->seen);
    if (bad == dr_not_yet) {
        o->due = ++o->tries < DR_SPLIT_TRIES ? now_us() + DR_SPLIT_US : UINT64_MAX;
        return 0;
    }
    if (bad)
        rec.bad = bad;
    rec.n_old--;
    for (int i = 0; i < rec.n_old; i++)
        rec.old[i] = rec.old[i + 1];
    return 1;
}
/* idle: DJI's recorder has closed everything, so all of them get their verdict now. */
static void dr_fix_old(int idle) {
    while (rec.n_old && (idle || now_us() >= rec.old[0].due))
        if (!dr_judge_old(!idle))
            return;
}
/* The bytes of a new file, or of a new try with the same name, have their own 10 s. */
static void dr_bytes_from_now(void) {
    rec.byte_at = rec.size_at = now_us();
    rec.byte_err_since = 0;
    rec.byte_seen = 0;
    rec.seen_size = 0;
}
static void dr_say_path(const char *path) {
    pthread_mutex_lock(&dr.lock);
    snprintf(dr.path, sizeof dr.path, "%.*s", (int)sizeof dr.path - 1, path);
    pthread_mutex_unlock(&dr.lock);
}
/* A new path: the first file of this recording, or DJI went on in the next one by itself. Without a clip DJI names a file
 * outside the card, which is neither. */
static void dr_note(const dr_param *p) {
    const int named = dr_on_card(p->path), fresh = named && strcmp(p->path, rec.path);
    if (fresh) {
        if (rec.path[0]) {
            dr_measure_old();
            if (rec.n_old == DR_PENDING_MAX) /* never over one that is not judged: the oldest gets its verdict now */
                (void)dr_judge_old(0);
            dr_old closed = {.due = now_us() + DR_SPLIT_US, .seen = rec.seen};
            memcpy(closed.path, rec.path, sizeof closed.path);
            rec.old[rec.n_old++] = closed;
            dr_bytes_from_now(); /* not for the first name: its 10 s began with the recording */
        }
        rec.seen = (dr_seen){0};
        rec.files++;
        rec.start_files++;
        snprintf(rec.path, sizeof rec.path, "%s", p->path);
        rec.owned = 0;
        (void)dr_mark_write("", NULL); /* a name alone cannot identify the file */
        fprintf(stderr, "DJI recorder: file %s\n", rec.path);
    }
    if (named)
        rec.before_ms = p->total_ms - p->clip_ms;
    if (!rec.path[0])
        return;
    pthread_mutex_lock(&dr.lock);
    dr.news |= fresh;
    dr.segment = rec.files - 1;
    dr.frames = (unsigned)(p->total_ms * 60 / 1001);
    snprintf(dr.path, sizeof dr.path, "%.*s", (int)sizeof dr.path - 1, rec.path);
    pthread_mutex_unlock(&dr.lock);
}

/* ---- One recording ---- */
enum { DR_BEGUN, DR_NO_CARD, DR_FULL, DR_FAILED, DR_CANCELLED }; /* CANCELLED: a stop came before DJI took a start */
static int dr_begin(void) {
    const unsigned before = dr.starts;
    uint64_t from = now_us();
    int rc;
    /* Asked here as well: DJI's service aborts when the card fails it. */
    if (!sd_card_present())
        return DR_NO_CARD;
    if (!dr_room())
        return DR_FULL;
    dr_limit(DR_RETRY_US + DR_BEGIN_US + 3000000u);
    for (;; usleep(DR_STEP_US)) {
        if (dr.stop) /* before every try: so far DJI has taken none */
            return DR_CANCELLED;
        rc = dr_api.start(dr_client, 0);
        if (rc != DR_E_BUSY || now_us() - from >= DR_RETRY_US)
            break;
    }
    if (rc) {
        fprintf(stderr, "DJI recorder: start refused: %d\n", rc);
        return DR_FAILED; /* also when it does not like the card or the room, which are there: ours can still try */
    }
    /* Also after the user's stop: a stop between the two would be refused and the recording would begin. */
    for (from = now_us(); now_us() - from < DR_BEGIN_US && !dr.died; usleep(DR_STEP_US))
        if (dr.starts != before)
            return DR_BEGUN;
    return DR_FAILED;
}
static int dr_may_say(uint64_t now) {
    if (rec.said_at && now - rec.said_at < DR_SAY_US)
        return 0;
    rec.said_at = now;
    return 1;
}
/* There has to be a file with bytes in it, whatever length DJI counts (issue 81). 0: for 10 s there was none.
 * A file that has bytes and only does not grow is no reason to end it: how often DJI writes them out is not known, so it
 * is only logged. size: -1 with why. */
static int dr_has_bytes(uint64_t now, int64_t size, int why, int bigger) {
    if (size > 0) {
        if (bigger) {
            if (now - rec.size_at > rec.max_gap)
                rec.max_gap = now - rec.size_at;
            rec.size_at = now;
        } else if (now - rec.size_at >= DR_DATA_US && dr_may_say(now))
            fprintf(stderr, "DJI recorder: the file has not grown for %u ms: %lld ms, %lld bytes, %s\n",
                    (unsigned)((now - rec.size_at) / 1000), (long long)rec.seen_ms, (long long)size, rec.path);
        rec.byte_seen = 1;
        rec.byte_err_since = 0;
        rec.byte_at = now;
        return 1;
    }
    if (size < 0 && why != ENOENT) { /* no answer about the file, so no proof that it is missing */
        if (!rec.byte_err_since)
            rec.byte_err_since = now;
        if (dr_may_say(now))
            fprintf(stderr, "DJI recorder: %s cannot be read: errno %d %s\n", rec.path, why, strerror(why));
        if (rec.byte_seen || now - rec.byte_err_since < DR_BYTES_US)
            return 1;
    } else if (now - rec.byte_at < DR_BYTES_US)
        return 1;
    fprintf(stderr, "DJI recorder: at %llu ms: no bytes for %u ms: %lld ms, %lld bytes, file \"%s\", errno %d, "
                    "longest time between two writes %u ms\n",
            (unsigned long long)(now / 1000), (unsigned)((now - rec.byte_at) / 1000), (long long)rec.seen_ms,
            (long long)size, rec.path, why, (unsigned)(rec.max_gap / 1000));
    rec.no_bytes = 1;
    return 0;
}
/* The recording's length or its clip has to grow; either is enough for 6 s. p: a fresh answer, NULL without one. */
static int dr_grows(const dr_param *p) {
    const uint64_t now = now_us();
    struct stat st = {0};
    errno = ENOENT; /* DJI has not named a file */
    int64_t size = rec.path[0] ? dr_size(rec.path, &st) : -1;
    const int why = size < 0 ? errno : 0; /* one try: the next look is a second away */
    if (rec.path[0])
        dr_look(&rec.seen, size < 0 ? NULL : &st, why);
    if (size > 0) {
        if (dr_prev_state(rec.path, &st, 0, &rec.seen) != DR_OWN_NEW)
            size = 0; /* those bytes are not from this recording, or nobody knows it yet */
        else if (!rec.owned) {
            mov_guard *guard = &rec.seen.guard;
            if (!guard->id.size)
                guard->id = mov_prev_of(&st);
            if (mov_continues(&guard->id, &st)) {
                if (!guard->fingerprint) {
                    guard->id = mov_prev_of(&st);
                    guard->fingerprint = mov_observe(rec.path, &guard->id);
                }
                if (guard->fingerprint && !dr_mark_write(rec.path, guard))
                    rec.owned = 1;
            }
        }
    }
    const int longer = p && p->total_ms > rec.seen_ms, bigger = size > rec.seen_size;
    if (longer)
        rec.seen_ms = p->total_ms;
    if (bigger)
        rec.seen_size = size;
    if (longer || bigger) {
        rec.grown_at = now;
        rec.grew = 1;
    }
    if (now - rec.grown_at < (rec.grew ? DR_STALL_US : DR_DATA_US)) {
        const int there = dr_has_bytes(now, size, why, bigger);
        if (!there && !rec.path[0] && p)
            fprintf(stderr, "DJI recorder: it names \"%s\"\n", p->path); /* no file on the card */
        return there;
    }
    fprintf(stderr, "DJI recorder: says it records, but %s for %u ms (%lld ms, %lld bytes)\n",
            rec.grew ? "the clip has not grown" : "nothing was written", (unsigned)((now - rec.grown_at) / 1000),
            (long long)rec.seen_ms, (long long)rec.seen_size);
    return 0;
}
/* While it records. 0 a stop was asked for, 1 it stopped by itself, 2 nothing is written, -1 lost. */
static int dr_follow(void) {
    for (uint64_t next = 0;; usleep(DR_STEP_US)) {
        dr_param p;
        int rc = 0;
        if (dr.stop)
            return 0;
        if (dr.status != DR_RECORDING)
            return 1;
        dr_limit(DR_CALL_US);
        dr_say_errors();
        if (now_us() >= next) {
            next = now_us() + 1000000u;
            if (!(rc = dr_get(&p))) {
                dr_note(&p);
                dr_fix_old(0);
            }
            if (dr_lost(rc))
                return -1;
            if (!dr_grows(rc ? NULL : &p))
                return 2;
        } else if (dr.died)
            return -1;
    }
}
/* Until DJI's recorder has closed the file; ask: tell it to stop first. 0 idle, 1 it records again, -1 lost or too slow. */
static int dr_end(int ask, dr_param *p) {
    int asked = 0, rc = 0;
    dr_limit(DR_END_US + 5000000u);
    for (uint64_t start = now_us(), from = start; now_us() - start < DR_END_US; usleep(DR_STEP_US)) {
        if (ask && !asked) {
            rc = dr_api.stop(dr_client, 0);
            if (!rc) {
                asked = 1;
                from = now_us();
            }
        }
        if (!ask && dr.status == DR_RECORDING)
            return 1;
        /* The status follows an accepted call by up to 0.1 s, so an early "idle" is an old one. */
        if (dr.status <= DR_IDLE && now_us() - from >= 300000u && (!ask || asked || rc == DR_E_BUSY)) {
            rc = dr_get(p);
            if (!rc && p->status <= DR_IDLE)
                return 0;
        }
        if (dr_lost(rc))
            return -1;
    }
    return -1;
}
/* What an earlier worker left: end its recording, repair the clip that djirec.active names (left). No other one, also not
 * the one that DJI names now: nobody knows any more whether that was there before. Someone else's recording is only ended.
 * rec.bad: what is wrong with that clip, or that there is none. */
static int dr_settle(dr_param *p, const char *left, int ours) {
    const int running = dr.status > DR_IDLE;
    if (running)
        fprintf(stderr, "DJI recorder: a recording is still running, stopping it\n");
    if (running && dr_end(1, p))
        return -1;
    if (left[0]) {
        const int same = !strcmp(left, p->path);
        rec.bad = dr_fix(left, same ? p->clip_ms : -1, 0, NULL);
    } else if (running && ours) {
        fprintf(stderr, "DJI recorder: ended, but no clip is known to be ours; \"%s\" stays as it is\n", p->path);
        rec.bad = "error:no file";
    }
    return 0;
}
static int dr_record(void) {
    dr_param p;
    char left[0x100];
    if (!access(NO_DJIREC_PATH, F_OK) || dr_is_su())
        return dr_finish(3, "error:not allowed");
    if (!dr_service_runs())
        return dr_finish(3, "error:service off");
    if (dr_connect(DR_IDLE, &p))
        return dr.stop ? dr_finish(0, "stopped") : dr_finish(3, "error:no answer");
    if (dr_mark_take(1) <= 0)
        return dr_finish(3, "error:busy");
    const int ours = dr_mark_read(left);
    if (!ours) /* a mark without this boot's id counts as an old one, and what runs now may not end */
        (void)dr_mark_write("", NULL);
    if (dr_settle(&p, left, ours))
        return dr_finish(3, "error:recorder busy");
    rec.bad = NULL; /* that was an earlier recording: neither its fault nor its clip is ours */
    rec.good[0] = 0;
    if (dr_mark_write("", NULL)) { /* /data is full: nobody would know of the recording */
        dr_mark_drop();
        return dr_finish(3, "error:no mark");
    }
    const char *state = NULL;
    int gave_up = 0; /* DJI's side ended every file, or wrote none: our own recorder follows */
    for (int stops = 0; !dr.stop && !state && !gave_up;) {
        const unsigned before = dr.starts;
        if (rec.path[0]) /* the last recording has its verdict; of the next one no file is known yet */
            (void)dr_mark_write("", NULL);
        rec.owned = 0;
        rec.path[0] = 0; /* the new file can have the name of the last one: another card, or that clip was deleted */
        rec.closed_ms = rec.before_ms = rec.seen_ms = rec.seen_size = 0;
        rec.max_gap = rec.said_at = 0;
        rec.grew = rec.no_bytes = 0;
        rec.start_files = 0;
        const char *stalled = NULL;
        dr_prev_take(p.path); /* up to 2 s on a slow card */
        if (dr.stop)
            break;
        const int begun = dr_begin();
        dr_say_errors();
        if (begun == DR_CANCELLED) /* nothing of ours runs, so nothing has to be ended */
            break;
        if (begun == DR_NO_CARD || begun == DR_FULL) {
            state = begun == DR_FULL ? "error:storage full" : "error:no card";
            break;
        }
        int ask = begun != DR_BEGUN, end;
        if (!ask) {
            dr.recorded = 1;
            rec.grown_at = now_us();
            dr_bytes_from_now(); /* before DJI has named a file: that it never does counts too */
            dr_say(1, "recording");
        }
        do {
            if (!ask) {
                const int how = dr_follow();
                if (how < 0)
                    return dr_finish(1, "error:recorder lost");
                if (how == 2)
                    stalled = rec.grew && !rec.no_bytes ? "error:stalled" : "error:no data";
                ask = how != 1;
            }
            end = dr_end(ask, &p);
            dr_say_errors();
            if (end > 0) { /* it records again: its length and its bytes start anew */
                rec.grown_at = now_us();
                rec.seen_ms = 0;
                dr_bytes_from_now();
            }
        } while (end > 0);
        if (end < 0) /* the marker stays: --djirec-stop */
            return dr_finish(dr.recorded ? 1 : 3, "error:recorder lost");
        if (dr.starts != before) { /* else there is a name but no file */
            if (begun == DR_BEGUN)
                fprintf(stderr, "DJI recorder: %lld ms, %lld bytes in the last file, last growth %u ms ago, "
                                "longest time between two writes %u ms\n",
                        (long long)rec.seen_ms, (long long)rec.seen_size, (unsigned)((now_us() - rec.size_at) / 1000),
                        (unsigned)(rec.max_gap / 1000));
            dr_note(&p);
            dr_fix_old(1);
            const char *bad = dr_fix(rec.path, p.clip_ms, 0, &rec.seen);
            /* DJI had only just gone on in this file: the one before it, since the same start, is the clip. Never after a
             * restart or when DJI wrote nothing: then the missing file is the recording. */
            if (bad && p.clip_ms <= 0 && rec.start_files > 1 && rec.good[0] && strcmp(rec.good, rec.path) &&
                !rec.no_bytes && !stalled) {
                bad = NULL;
                dr_say_path(rec.good);
            } else if (bad && rec.no_bytes)
                bad = "error:no data"; /* what ended it, whatever became of the file since */
            if (!bad)
                bad = rec.bad;
            if (!bad && !dr.stop)
                bad = stalled;
            if (bad) {
                state = !sd_card_present() ? "error:no card" : !dr_room() ? "error:storage full" : bad;
                gave_up = state == bad;
                break;
            }
        }
        if (!dr.stop && !dr.recorded) {
            dr_mark_drop();
            return dr_finish(3, "error:did not start");
        }
        if (!dr.stop) {
            fprintf(stderr, "DJI recorder: stopped by itself, error %d\n", atomic_exchange(&dr.error, 0));
            if (++stops > DR_RESTARTS)
                gave_up = 1;
            else
                dr_say(0, "starting");
        }
    }
    dr_mark_drop();
    if (gave_up)
        return dr_finish(1, state ? state : "error:stopped");
    return dr_finish(0, state ? state : rec.good[0] ? "saved" : "stopped");
}
static void *dr_thread(void *arg) {
    (void)arg;
    const int code = dr_record();
    dr.done = code + 1;
    return NULL;
}

/* ---- The main thread ---- */
static void dr_status_write(void) {
    char state[sizeof dr.state], path[sizeof dr.path];
    pthread_mutex_lock(&dr.lock);
    const int active = dr.active;
    const unsigned segment = dr.segment, frames = dr.frames;
    memcpy(state, dr.state, sizeof state);
    memcpy(path, dr.path, sizeof path);
    dr.news = 0;
    pthread_mutex_unlock(&dr.lock);
    avc_status_put(active, frames, path, segment, state);
}
/* Every 0.1 s: the exit code, or -1 to go on. */
static uint64_t dr_next_status;
static int dr_watch(void) {
    const uint64_t now = now_us();
    if (!dr.stop && (g_stop || getppid() == 1 || access(AVC_REQUEST, F_OK)))
        dr.stop = 1;
    int code = dr.done - 1;
    if (code < 0 && now > dr.limit) {
        code = dr.recorded ? 1 : 3;
        (void)dr_finish(code, "error:recorder hangs");
    }
    if (code >= 0 || dr.news || now >= dr_next_status) {
        dr_status_write();
        dr_next_status = now + 1000000u;
    }
    return code;
}
static int djirec_run(void) {
    pthread_t thread;
    int code;
    dr_process(1);
    dr_say(0, "starting");
    dr_limit(DR_CALL_US);
    (void)dr_watch(); /* the first avc.status before anything that can block: the renderer waits for it */
    if (pthread_create(&thread, NULL, dr_thread, NULL))
        return 3;
    while ((code = dr_watch()) < 0)
        usleep(DR_STEP_US);
    return code;
}
/* --djirec-stop: 0 DJI's recorder is idle and the marker gone; 2 the same, but the clip it left is none. Its own alarm
 * ends it, blocked call or not. */
static int djirec_stop_run(void) {
    dr_param p;
    char left[0x100];
    if (access(DJIREC_ACTIVE, F_OK))
        return 0;
    dr_process(0);
    alarm(12);
    const int have = dr_mark_take(0);
    if (have <= 0)
        return have < 0;
    const int ours = dr_mark_read(left);
    if (ours && dr_service_runs() && dr_is_su()) { /* SELinux keeps su from the service and from the card */
        fprintf(stderr, "DJI recorder: may still be recording; su cannot stop it, restart the goggles\n");
        return 1;
    }
    if (!ours || !dr_service_runs() || dr_connect(DR_OFF, &p) || dr_settle(&p, left, 1)) {
        if (ours && dr_service_runs())
            return 1;
        if (left[0]) /* the goggles have restarted, or the service is off: nothing records */
            rec.bad = dr_fix(left, -1, 0, NULL);
    }
    dr_mark_drop();
    return rec.bad ? 2 : 0;
}
