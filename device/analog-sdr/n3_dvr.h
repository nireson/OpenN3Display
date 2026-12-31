/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Non-blocking recorder control. */
#include "n3_avc.h"
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/file.h>
#define DVR_COMMAND DVR_DIR "dvr.request"
#define AVC_LEASE DVR_DIR "analog-on"
#define AVC_ACK DVR_DIR "analog-ack"
/* Created by the launcher while it takes the UI down for a Sparrow2 reset and
 * brings it back (guarded reset handoff): losing the guard then is expected. */
#define GUARD_HANDOFF DVR_DIR "guard_handoff"
static pid_t worker;
static int user_stop, term_sent;
static uint64_t started, guard_check, watchdog_at, term_at;
static unsigned seen_segment;
/* The worker's program: our own MP4 recorder, DJI's recorder, or the end of a recording that DJI's recorder goes on
 * with because its worker was lost. Every recording starts with DJI's recorder; there is no setting for it. Our own MP4
 * only follows a DJI worker that failed, and nothing follows an own MP4. */
enum { TOOL_MP4, TOOL_DJI, TOOL_DJI_END };
static uint64_t rec_from; /* when the recording began, 0: it still starts */
/* ---- On-screen notices (audit P0-10): a recording never stops, rolls over or
 * fails without the pilot seeing it. Shown above the HUD for 4 s; bad: in red. */
static char dvr_notice[80];
static int dvr_notice_bad;
static uint64_t dvr_notice_until;
static void dvr_notify(const char *log, int bad, const char *shown) {
    snprintf(dvr_notice, sizeof dvr_notice, "%s", shown);
    dvr_notice_bad = bad;
    dvr_notice_until = now_us() + 4000000ULL;
    fprintf(stderr, "DVR notice: %s\n", log);
}
static const char *dvr_notice_text(void) {
    return dvr_notice[0] && now_us() < dvr_notice_until ? dvr_notice : NULL;
}

#ifndef SPAWN_ACTIONS /* n3_log_pipe.h: where the new process writes its log */
#define SPAWN_ACTIONS NULL
#endif
/* ---- DVR service thread (audit P1-8) ----
 * posix_spawn of the recorder's worker can block for tens or hundreds of ms.
 * It runs here, on a normal-priority thread, never on the FIFO display thread.
 * One request at a time: the display thread posts it (svc_post) and picks up
 * the result in dvr_poll (dvr_collect). */
enum { SVC_NONE, SVC_SPAWN };
static struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    int running, request;
    _Atomic int busy, done;
    int kind; /* of the request in work; display thread only */
    int tool;
    char aspect[2];
    pid_t spawn_pid;
} svc = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER};

static void svc_spawn(void) {
    char *args[] = {"n3_avc", "--avc", svc.aspect, NULL};
    if (svc.tool != TOOL_MP4) {
        args[1] = svc.tool == TOOL_DJI ? "--djirec" : "--djirec-stop";
        args[2] = NULL;
    }
    extern char **environ;
    pid_t pid = 0;
    svc.spawn_pid = posix_spawn(&pid, "/proc/self/exe", SPAWN_ACTIONS, NULL, args, environ) ? 0 : pid;
}
/* A thread started by the real-time display thread inherits its class and its core. */
static void background_thread(void) {
    struct sched_param normal = {0};
    (void)sched_setscheduler(0, SCHED_OTHER, &normal);
    (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    cpu_set_t cores;
    CPU_ZERO(&cores);
    for (int i = 1; i <= 3; ++i)
        CPU_SET(i, &cores);
    (void)sched_setaffinity(0, sizeof cores, &cores);
}
static void *svc_main(void *arg) {
    (void)arg;
    background_thread();
    pthread_mutex_lock(&svc.lock);
    for (;;) {
        while (!svc.request)
            pthread_cond_wait(&svc.wake, &svc.lock);
        int kind = svc.request;
        svc.request = SVC_NONE;
        pthread_mutex_unlock(&svc.lock);
        svc_spawn();
        atomic_store(&svc.done, kind);
        pthread_mutex_lock(&svc.lock);
    }
    return NULL;
}
/* 1 posted, 0 busy. Without the thread the work runs inline, as before. */
static int svc_post(int kind) {
    if (atomic_load(&svc.busy))
        return 0;
    if (!svc.running) {
        pthread_t t;
        svc.running = pthread_create(&t, NULL, svc_main, NULL) == 0 ? 1 : -1;
        if (svc.running > 0)
            pthread_detach(t);
    }
    atomic_store(&svc.busy, 1);
    svc.kind = kind;
    if (svc.running < 0) {
        svc_spawn();
        atomic_store(&svc.done, kind);
        return 1;
    }
    pthread_mutex_lock(&svc.lock);
    svc.request = kind;
    pthread_cond_signal(&svc.wake);
    pthread_mutex_unlock(&svc.lock);
    return 1;
}
static int svc_busy(void) {
    return atomic_load(&svc.busy);
}
/* The display thread is FIFO 20 on core 3 for live video. */
#define DISPLAY_FIFO_PRIO 20
static int display_thread_sched(void) {
    struct sched_param sp = {.sched_priority = DISPLAY_FIFO_PRIO};
    return sched_setscheduler(0, SCHED_FIFO, &sp);
}
/* Whole seconds for the clock on screen. -1: no worker records, -2: it is about to. */
static int rec_seconds(uint64_t now) {
    if (!worker || (svc.tool == TOOL_DJI_END && user_stop))
        return -1;
    return svc.tool == TOOL_DJI_END || !rec_from ? -2 : (int)((now - rec_from) / 1000000u);
}
/* tool: TOOL_DJI, or TOOL_MP4 once that one failed. */
static void record_start(input_ctl_t *ic, int tool) {
    if (worker || svc_busy())
        return;
    if (!sd_card_present()) {
        dvr_notify("NO SD CARD - NOT RECORDING", 1, "No SD card, not recording");
        return;
    }
    user_stop = 0;
    unlink(AVC_STATUS);
    int fd = open(AVC_REQUEST, O_CREAT | O_WRONLY | O_NOFOLLOW | O_TRUNC, 0600);
    if (fd < 0) {
        dvr_notify("REC START FAILED", 1, "Recording failed");
        return;
    }
    close(fd);
    strcpy(svc.aspect, ic->aspect_16_9 ? "1" : "0");
    svc.tool = tool;
    started = now_us();
    svc_post(SVC_SPAWN); /* worker is set when the spawn result is collected */
    if (tool == TOOL_DJI)
        dvr_notify("DJI REC STARTING", 0, "Starting the recorder");
}
static void record_control(input_ctl_t *ic, int want) {
    if (want) {
        record_start(ic, TOOL_DJI);
        return;
    }
    user_stop = 1;
    unlink(AVC_REQUEST);
}
/* "REC FAILED: NO FILE" in the log, "Recording failed: no file" on screen. cause: "" if it is not known. */
static void rec_failed(const char *cause) {
    char msg[64], shown[80];
    snprintf(msg, sizeof msg, "REC FAILED%s%s", *cause ? ": " : "", cause);
    for (char *c = msg; *c; c++)
        *c = (char)toupper((unsigned char)*c);
    snprintf(shown, sizeof shown, "Recording failed%s%s", *cause ? ": " : "", cause);
    dvr_notify(msg, 1, shown);
}
/* DJI's recorder is out of the way: our own takes over, unless the pilot stopped meanwhile. cause: it left no clip,
 * which the pilot has to know after a stop as well; NULL: nothing is known to be wrong with it. */
static void dji_fall_back(input_ctl_t *ic, const char *cause) {
    if (user_stop && cause && !g_stop)
        rec_failed(cause);
    else if (user_stop || g_stop)
        dvr_notify("DJI REC STOPPED", 0, "Recording stopped");
    else if (!sd_card_present())
        dvr_notify("DJI REC STOPPED: NO CARD", 1, "Recording stopped: no card");
    else {
        record_start(ic, TOOL_MP4);
        if (svc_busy()) /* else it did not start, and record_start said so */
            dvr_notify("DJI REC FAILED - OWN MP4 NOW", 1, "Using our own recorder");
    }
}
/* DJI's worker failed. If its recording may still run, that is ended first: never two recorders at a time. */
static void dji_failed(input_ctl_t *ic, const char *cause) {
    if (access(DJIREC_ACTIVE, F_OK)) {
        dji_fall_back(ic, cause ? cause : "");
        return;
    }
    svc.tool = TOOL_DJI_END;
    if (svc_post(SVC_SPAWN))
        dvr_notify("DJI REC LOST - ENDING IT", 1, user_stop ? "Closing the recording" : "Recording stopped, restarting");
}
/* --djirec-stop has ended, or never started. no_clip: DJI's recorder has left none (exit code 2). */
static void dji_ended(input_ctl_t *ic, int no_clip) {
    if (!access(DJIREC_ACTIVE, F_OK)) { /* it may still record, so ours stays off */
        dvr_notify("DJI REC DID NOT END", 1, "Recording failed, restart the goggles");
    } else
        dji_fall_back(ic, no_clip ? "" : NULL);
}
/* UTF-8 by RFC 3629, exactly what Python's strict decoder takes: no character in more bytes than it needs, no surrogate,
 * nothing above U+10FFFF, none that is cut off. */
static int avc_valid_utf8(const uint8_t *s, size_t n) {
    for (size_t i = 0; i < n;) {
        const uint8_t c = s[i++];
        if (c < 0x80)
            continue;
        const size_t more = c >= 0xc2 && c <= 0xdf ? 1 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 0;
        const uint8_t least = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80; /* of the second byte */
        const uint8_t most = c == 0xed ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
        if (!more || n - i < more || s[i] < least || s[i] > most)
            return 0;
        for (size_t k = 1; k < more; k++)
            if ((s[i + k] & 0xc0) != 0x80)
                return 0;
        i += more;
    }
    return 1;
}
/* UTF-8 and ASCII controls have already been checked. Skip the Unicode whitespace that
 * Python strips in _clip_name(), so a long blank prefix cannot fill the whole notice. */
static const char *avc_clip_start(const char *base) {
    const uint8_t *s = (const uint8_t *)base;
    while (*s) {
        const uint8_t *start = s;
        uint32_t c = *s++;
        if (c >= 0x80) {
            c &= c < 0xe0 ? 31u : c < 0xf0 ? 15u : 7u;
            while ((*s & 0xc0) == 0x80)
                c = (c << 6) | (*s++ & 63u);
        }
        if (!(c == 0x20 || c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
              c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000))
            return (const char *)start;
    }
    return (const char *)s;
}
static void avc_clip_notice(char *file, size_t cap, const char *base) {
    if (!cap)
        return;
    const char *name = avc_clip_start(base);
    size_t n = strlen(name);
    if (!strcmp(base, ".") || !strcmp(base, ".."))
        n = 0;
    if (n >= cap) {
        n = cap - 1;
        while (n && ((uint8_t)name[n] & 0xc0) == 0x80)
            n--;
    }
    memcpy(file, name, n);
    file[n] = 0;
}
/* The worker's avc.status; small file on /data. 0: there is none, or it is not exactly what avc_status_put writes (cut
 * off, too long, a line twice, one that nobody knows, a control character, no UTF-8), and nothing is changed. file: ""
 * if it cannot be the name of a clip. The PC app goes by the same rules (_parse_avc_status in analog.py); the texts of
 * test_n3_dvr.c are given to both. */
static int avc_status_read(int *active, char *state, size_t cap, unsigned *segment, char *file, size_t fcap) {
    enum { ST_ACTIVE, ST_FRAMES, ST_FILE, ST_SEGMENT, ST_STATE, ST_KEYS };
    static const char *const keys[ST_KEYS] = {"recording=", "dvr_frames=", "dvr_file=", "segment=", "state="};
    const char *value[ST_KEYS] = {NULL};
    char buf[512];
    int fd = open(AVC_STATUS, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return 0;
    const ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0 || n == (ssize_t)sizeof buf - 1 || buf[n - 1] != '\n' || !avc_valid_utf8((const uint8_t *)buf, (size_t)n))
        return 0;
    for (ssize_t i = 0; i < n; i++) /* also NUL and CR */
        if (((uint8_t)buf[i] < 0x20 && buf[i] != '\n') || buf[i] == 0x7f)
            return 0;
    buf[n] = 0;
    for (char *line = buf, *end; *line; line = end + 1) {
        int k = 0;
        end = strchr(line, '\n'); /* there is one: it is the last character */
        *end = 0;
        while (k < ST_KEYS && strncmp(line, keys[k], strlen(keys[k])))
            k++;
        if (k == ST_KEYS || value[k])
            return 0;
        value[k] = line + strlen(keys[k]);
    }
    if (!value[ST_ACTIVE] || !value[ST_STATE] || !*value[ST_STATE])
        return 0;
    const int on = !strcmp(value[ST_ACTIVE], "1");
    if (!on && strcmp(value[ST_ACTIVE], "0"))
        return 0;
    for (int k = ST_FRAMES; k <= ST_SEGMENT; k += ST_SEGMENT - ST_FRAMES) /* the two numbers */
        if (value[k] && (!*value[k] || value[k][strspn(value[k], "0123456789")]))
            return 0;
    *active = on;
    snprintf(state, cap, "%s", value[ST_STATE]);
    if (value[ST_SEGMENT])
        *segment = (unsigned)strtoul(value[ST_SEGMENT], NULL, 10);
    if (value[ST_FILE]) {
        const char *slash = strrchr(value[ST_FILE], '/'), *base = slash ? slash + 1 : value[ST_FILE];
        avc_clip_notice(file, fcap, base);
    }
    return 1;
}
/* The worker is gone and its last word is missing or makes no sense. What it left may still say recording=1, and the PC
 * app would show a running recording for good. If this cannot be written either (/data is full), no file at all is
 * the right answer. */
static void avc_status_mark_unconfirmed(void) {
    static const char text[] = "recording=0\ndvr_frames=0\ndvr_file=\nsegment=0\nstate=unconfirmed\n";
    const int fd = open(AVC_STATUS ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    int ok = fd >= 0 && write(fd, text, sizeof text - 1) == (ssize_t)sizeof text - 1;
    if (fd >= 0 && close(fd))
        ok = 0;
    if (ok && !rename(AVC_STATUS ".tmp", AVC_STATUS))
        return;
    unlink(AVC_STATUS ".tmp");
    unlink(AVC_STATUS);
}
/* Continuous watchdog: the worker rewrites avc.status at least once a second,
 * capture gap or not. 8 s without a first status or 6 s without a fresh one
 * (both on the monotonic clock, see mtime_watch below) means it hangs (SD I/O,
 * OMX): SIGTERM, then SIGKILL 3 s later. */
#define AVC_FIRST_STATUS_US 8000000ULL
#define AVC_STATUS_STALE_S 6

/* ---- Freshness of a file another process keeps touching (avc.status, analog-ack) ----
 * Judged on the monotonic clock only: the file's mtime and inode are compared with the
 * values seen last, never with time(NULL). A wall-clock step (NTP, the RTC set late in
 * boot) then neither ends a healthy recording or guarded session nor hides a stale one. */
#if defined(__linux__) || defined(__ANDROID__)
#define N3_ST_MTIME_NSEC(st) ((long)(st)->st_mtim.tv_nsec)
#else
#define N3_ST_MTIME_NSEC(st) 0L /* MinGW host tests: whole seconds */
#endif
typedef struct {
    int seen;
    int64_t sec;
    long nsec;
    uint64_t ino;
    uint64_t changed_us; /* now_us() of the last change, the first sighting or the reset */
} mtime_watch;
static void mtime_watch_reset(mtime_watch *w, uint64_t now) {
    w->seen = 0;
    w->changed_us = now;
}
/* Microseconds of monotonic time the file has kept this mtime and inode. Any change
 * counts, also to an earlier mtime (the wall clock was set back). */
static uint64_t mtime_watch_age(mtime_watch *w, int64_t sec, long nsec, uint64_t ino, uint64_t now) {
    if (!w->seen || sec != w->sec || nsec != w->nsec || ino != w->ino) {
        w->seen = 1;
        w->sec = sec;
        w->nsec = nsec;
        w->ino = ino;
        w->changed_us = now;
    }
    return now > w->changed_us ? now - w->changed_us : 0;
}
static uint64_t mtime_watch_stat_age(mtime_watch *w, const struct stat *st, uint64_t now) {
    return mtime_watch_age(w, (int64_t)st->st_mtime, N3_ST_MTIME_NSEC(st), (uint64_t)st->st_ino, now);
}

static mtime_watch status_watch; /* avc.status of the current worker; reset when one starts */
/* unchanged_us: how long avc.status has kept its mtime (mtime_watch_age). */
static int avc_watchdog_due(int have, uint64_t unchanged_us, uint64_t since_start_us) {
    return have ? unchanged_us > AVC_STATUS_STALE_S * 1000000ULL : since_start_us > AVC_FIRST_STATUS_US;
}
static void dvr_collect(input_ctl_t *ic) {
    int kind = atomic_exchange(&svc.done, 0);
    if (!kind)
        return;
    atomic_store(&svc.busy, 0);
    if (kind == SVC_SPAWN) {
        if (svc.spawn_pid > 0) {
            worker = svc.spawn_pid;
            started = now_us();
            rec_from = svc.tool == TOOL_MP4 ? started : 0;
            seen_segment = 0;
            term_sent = 0;
            watchdog_at = started + 1000000ULL;
            mtime_watch_reset(&status_watch, started);
        }
        if (svc.tool == TOOL_DJI_END) {
            if (!worker)
                dji_ended(ic, 0);
        } else if (!worker || user_stop) { /* stopped while spawning: let it exit and reap it */
            unlink(AVC_REQUEST);
            if (!user_stop) {
                if (svc.tool == TOOL_DJI)
                    dji_failed(ic, NULL);
                else
                    dvr_notify("MP4 START FAILED", 1, "Recording failed");
            }
        }
    }
}
static void dvr_poll(input_ctl_t *ic) {
    dvr_collect(ic);
    if (worker) {
        int status;
        char state[48] = "", file[40] = "";
        unsigned segment = 0;
        int active = 0;
        if (waitpid(worker, &status, WNOHANG) == worker) {
            const int known = avc_status_read(&active, state, sizeof state, &segment, file, sizeof file);
            worker = 0;
            unlink(AVC_REQUEST);
            char msg[64], shown[80];
            const char *cause = !strncmp(state, "error:", 6) ? state + 6 : NULL;
            const int failed = !WIFEXITED(status) || WEXITSTATUS(status);
            /* It ended with a reason of its own. That stays on disk: the PC app reads it a little later than we do.
             * Anything else a failed worker leaves is stale. A recorder that follows removes it (record_start). */
            const int told = known && !active && cause && !term_sent;
            if (svc.tool == TOOL_DJI_END) {
                dji_ended(ic, WIFEXITED(status) && WEXITSTATUS(status) == 2);
            } else if (svc.tool == TOOL_DJI && (failed || (term_sent && !user_stop))) { /* it obeys our SIGTERM with 0 */
                if (!told || !access(DJIREC_ACTIVE, F_OK)) /* DJI may still record: --djirec-stop has the last word */
                    unlink(AVC_STATUS);
                dji_failed(ic, cause);
            } else if (failed) {
                if (!told)
                    unlink(AVC_STATUS);
                int locked = cause && !strcmp(cause, "no access");
                /* A killed worker leaves state=recording behind; only an error names a cause. */
                const char *why = term_sent ? "STALLED" : !strncmp(state, "error:", 6) ? state : "STOPPED";
                snprintf(msg, sizeof msg, "REC %s", why);
                for (char *c = msg; *c; c++)
                    *c = (char)toupper((unsigned char)*c);
                snprintf(shown, sizeof shown, "%s%s",
                         term_sent ? "Recording stalled" : cause ? "Recording failed: " : "Recording stopped",
                         !term_sent && cause ? cause : "");
                dvr_notify(msg, 1, locked ? "Restart the goggles to record" : shown);
            } else if (cause) {
                if (active) /* it names the reason, but still says that it records: it does not */
                    unlink(AVC_STATUS);
                snprintf(msg, sizeof msg, "REC STOPPED: %s", cause);
                for (char *c = msg; *c; c++)
                    *c = (char)toupper((unsigned char)*c);
                snprintf(shown, sizeof shown, "Recording stopped: %s", cause);
                dvr_notify(msg, 1, shown);
            } else if (known && !active && !strcmp(state, "saved") && file[0]) { /* the only way to "Saved" */
                snprintf(msg, sizeof msg, "REC SAVED %s", file);
                snprintf(shown, sizeof shown, "Saved %s", file);
                dvr_notify(msg, 0, shown);
            } else if (known && !active && !strcmp(state, "stopped")) { /* stopped before the first picture */
                dvr_notify("REC STOPPED", 0, "Recording stopped");
            } else { /* its last word never came: /data is full, or the file is damaged. The clip may well be there */
                avc_status_mark_unconfirmed();
                dvr_notify("REC UNCONFIRMED", 1, "Recording stopped. Save unconfirmed.");
            }
        } else if (svc.tool != TOOL_DJI_END && now_us() >= watchdog_at) { /* --djirec-stop has its own alarm */
            uint64_t now = now_us();
            watchdog_at = now + 1000000ULL;
            struct stat st;
            int have = !stat(AVC_STATUS, &st);
            if (term_sent) {
                if (now - term_at > 3000000ULL)
                    kill(worker, SIGKILL);
            } else if (avc_watchdog_due(have, have ? mtime_watch_stat_age(&status_watch, &st, now) : 0,
                                        now - started)) {
                kill(worker, SIGTERM);
                term_sent = 1;
                term_at = now;
                if (svc.tool == TOOL_DJI)
                    dvr_notify("REC STALLED - RESTARTING", 1, "Recording stalled, restarting");
                else
                    dvr_notify("REC STALLED", 1, "Recording stalled");
            } else if (have && avc_status_read(&active, state, sizeof state, &segment, file, sizeof file)) {
                if (!rec_from && active)
                    rec_from = now;
                if (segment != seen_segment) {
                    seen_segment = segment;
                    char msg[64], shown[80];
                    snprintf(msg, sizeof msg, "REC NEW FILE %s", file);
                    snprintf(shown, sizeof shown, "New file %s", file);
                    dvr_notify(msg, 0, shown);
                }
            }
            if (!rec_from) /* the clock on screen waits for it */
                watchdog_at = now + 200000ULL;
        }
    }
    if (svc_busy())
        return; /* leave dvr.request for the next poll instead of dropping it */
    int fd = open(DVR_COMMAND, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return;
    char cmd[32] = {0};
    ssize_t n = read(fd, cmd, sizeof cmd - 1);
    close(fd);
    unlink(DVR_COMMAND);
    if (n > 0) {
        /* An older PC app also names a format, which no longer counts. */
        if (!strncmp(cmd, "stop", 4))
            record_control(ic, 0);
        else if (!strncmp(cmd, "start", 5))
            record_control(ic, 1);
        else if (!strncmp(cmd, "toggle", 6))
            record_control(ic, !worker);
    }
}
/* The launcher attaches the DJI UI with the input guard only once the stream
 * is healthy, while this renderer is already running: the lease appears and
 * mod_n3_menu.so answers with the same token. From then on the renderer keeps
 * the lease fresh and returns to O4 if the acknowledgement goes stale.
 * Without a matching lease and ack this is a legacy (UI stopped) session. */
static int guard_on;
#define GUARD_ACK_STALE_US 3000000ULL /* the menu rewrites analog-ack every 0.5 s (n3_guard.h) */
static mtime_watch ack_watch;          /* reset when the guard attaches or is handed off */
static int guard_matched(void) {
    char lease[96], ack[96];
    int fd = open(AVC_LEASE, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t nl = read(fd, lease, sizeof lease);
    close(fd);
    if ((fd = open(AVC_ACK, O_RDONLY | O_CLOEXEC)) < 0)
        return 0;
    ssize_t na = read(fd, ack, sizeof ack);
    close(fd);
    return nl > 0 && nl == na && !memcmp(lease, ack, (size_t)nl);
}
/* Shared flock on the lease for as long as this renderer runs (O_CLOEXEC: the
 * MP4 child must not keep it). The kernel drops it when the renderer exits for
 * any reason, which lets the menu guard bring the UI back at once
 * (n3_guard.h lease_want). Best effort: without it the guard uses the mtime. */
static int lease_lock_fd = -1;
static void lease_lock_hold(void) {
    if (lease_lock_fd >= 0) {
        struct stat held, cur;
        if (!fstat(lease_lock_fd, &held) && !stat(AVC_LEASE, &cur) && held.st_ino == cur.st_ino &&
            held.st_dev == cur.st_dev)
            return;
        close(lease_lock_fd); /* the launcher wrote a new lease: lock that one */
        lease_lock_fd = -1;
    }
    int fd = open(AVC_LEASE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return;
    if (flock(fd, LOCK_SH | LOCK_NB)) {
        close(fd);
        return;
    }
    lease_lock_fd = fd;
}
static int guard_alive(void) {
    uint64_t now = now_us();
    if (now < guard_check)
        return 1;
    guard_check = now + 500000;
    if (!guard_on) {
        if (!guard_matched())
            return 1;
        guard_on = 1;
        mtime_watch_reset(&ack_watch, now);
        fprintf(stderr, "UI guard attached\n");
    }
    if (access(GUARD_HANDOFF, F_OK) == 0) {
        /* Back to a legacy (UI stopped) session; guarded again once lease and ack match. */
        guard_on = 0;
        mtime_watch_reset(&ack_watch, now);
        if (lease_lock_fd >= 0) {
            close(lease_lock_fd);
            lease_lock_fd = -1;
        }
        fprintf(stderr, "UI guard handed off for a Sparrow2 reset\n");
        return 1;
    }
    lease_lock_hold(); /* retried every check until it is taken */
    struct stat st;
    if (stat(AVC_ACK, &st) || mtime_watch_stat_age(&ack_watch, &st, now) > GUARD_ACK_STALE_US ||
        utimensat(AT_FDCWD, AVC_LEASE, NULL, 0)) {
        fprintf(stderr, "UI guard lost; returning to O4\n");
        return 0;
    }
    return 1;
}
