/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_head_rx - passes the goggles' orientation on to the PC, for head tracking in PC games (Goggles N3).
 *
 *   n3_head_rx          serve one PC at a time on TCP 5573; ends 10 s after the last one left
 *   n3_head_rx --stop   switch off a stream whose reader is gone (head_on is still there)
 *
 * DJI's stream must never be left on, so there are two processes. The worker does everything. The parent waits for
 * it and sends the stop when it ended without one. When both are gone, head_on ("<boot id> <parent's pid>") tells
 * n3_menu_supervisor.sh to run --stop. head_on is written before a start and goes only after an answered stop.
 *
 * Whoever holds the lock on head_rx.lock owns head_on: only then may it be written or removed. A parent that repeats
 * a stop gives the lock up, so that a new reader can start; that one then takes over head_on and the stop with it.
 *
 * A file head_stop ends the program; while a stop is being repeated, it brings the next try forward. When to start,
 * stop and exit: n3_head.h. Our own code, no DJI library. */
#define _GNU_SOURCE
#include "n3_head.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* tests/test_head_rx.py builds with its own values. */
#ifndef HEAD_DIR
#define HEAD_DIR "/data/local/tmp/odji"
#endif
#ifndef HEAD_CTRL
#define HEAD_CTRL "/system/bin/dji_mb_ctrl"
#endif
#ifndef HEAD_BUS
#define HEAD_BUS "/duss/mb/0x1e03"
#endif
#ifndef HEAD_PORT
#define HEAD_PORT 5573
#endif

#define FILE_ON HEAD_DIR "/head_on"
#define FILE_STOP HEAD_DIR "/head_stop"
#define FILE_LOCK HEAD_DIR "/head_rx.lock"
#define FILE_LOG HEAD_DIR "/head_rx.log"

#define CMD_START "0100000000"
#define CMD_STOP "0000000000"
#define CMD_MS 4000        /* a command that takes longer is killed and counts as not answered */
#define POLL_MS 100
#define LOOK_MS 500        /* how often head_stop is looked for */
#define LOCK_WAIT_MS 500   /* a reader that is just ending, or somebody clearing head_on, holds the lock for a moment */
#define LOG_MAX (64 * 1024)

enum { EXIT_GAVE_UP = 2, EXIT_OTHER_READER = 3 };

static int g_log = STDOUT_FILENO;
static char g_mine[80]; /* what head_on says when it is ours */
static volatile sig_atomic_t g_quit, g_worker;

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    char line[256];
    struct tm tm;
    struct stat st;
    time_t t = time(NULL);
    va_list ap;
    size_t n = localtime_r(&t, &tm) ? strftime(line, 32, "%m-%d %H:%M:%S", &tm) : 0;
    n += (size_t)snprintf(line + n, 24, " [%d] ", (int)getpid());
    va_start(ap, fmt);
    int len = vsnprintf(line + n, sizeof line - n, fmt, ap);
    va_end(ap);
    if (len < 0) return;
    n += (size_t)len;
    if (n > sizeof line - 1) n = sizeof line - 1;
    line[n++] = '\n';
    /* A stop that is never answered writes a line every minute, and /data is small. */
    if (fstat(g_log, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > LOG_MAX && ftruncate(g_log, 0) < 0) return;
    if (write(g_log, line, n) < 0) return;
}

/* ---- head_on ---- */

static int marker_init(void)
{
    char boot[64];
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, boot, sizeof boot - 1);
    if (fd >= 0) close(fd);
    if (n <= 0) return -1;
    boot[n] = 0;
    boot[strcspn(boot, "\r\n")] = 0;
    snprintf(g_mine, sizeof g_mine, "%s %d\n", boot, (int)getpid());
    return 0;
}

static int marker_is_mine(void)
{
    char b[sizeof g_mine];
    int fd = open(FILE_ON, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno != ENOENT; /* unreadable: rather one stop too many */
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    return n < 0 || ((size_t)n == strlen(g_mine) && memcmp(b, g_mine, (size_t)n) == 0);
}

/* Renamed into place: the supervisor's loop reads it at any moment. On the disk first: after a power cut an empty
 * head_on would count as this boot's for good. */
static int marker_write(void)
{
    size_t len = strlen(g_mine);
    int fd = open(FILE_ON ".new", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int ok = fd >= 0 && write(fd, g_mine, len) == (ssize_t)len && fsync(fd) == 0;
    if (fd >= 0 && close(fd) < 0) ok = 0;
    if (ok && rename(FILE_ON ".new", FILE_ON) == 0) return 0;
    say("ERROR: could not write head_on: %s", strerror(errno));
    return -1;
}

static void marker_remove(void)
{
    if (unlink(FILE_ON) < 0 && errno != ENOENT) say("ERROR: could not remove head_on: %s", strerror(errno));
}

/* ---- dji_mb_ctrl ---- */

struct cmd {
    pid_t pid;                 /* 0: none under way */
    int64_t until;
    int out;                   /* what it prints, -1: closed */
    int rc;                    /* its exit code, 128 + signal when it was killed, -1: none */
    struct head_answer answer;
};

static void cmd_init(struct cmd *c)
{
    memset(c, 0, sizeof *c);
    c->out = c->rc = -1;
    head_answer_init(&c->answer);
}

static void cmd_close(struct cmd *c)
{
    if (c->out >= 0) close(c->out);
    c->out = -1;
}

/* Takes what is there and never waits. Bounded, for a command that prints without end; but always more than fits into
 * the pipe (64 KB), so that after its end nothing it wrote is missed. */
static void cmd_read(struct cmd *c)
{
    char b[4096];
    for (int i = 0; c->out >= 0 && i < 32; i++) {
        ssize_t n = read(c->out, b, sizeof b);
        if (n > 0) head_answer_add(&c->answer, b, (size_t)n);
        else if (n < 0 && errno == EAGAIN) return;
        else if (n == 0 || errno != EINTR) cmd_close(c);
    }
}

static int cmd_begin(struct cmd *c, const char *payload)
{
    char *const argv[] = {"dji_mb_ctrl", "-S", "test", "-R", "diag", "-g", "25", "-t", "2",
                          "-s", "0x15", "-c", "0x31", (char *)payload, NULL};
    const pid_t me = getpid();
    int p[2] = {-1, -1};
    cmd_init(c);
    if (pipe2(p, O_CLOEXEC) < 0 || fcntl(p[0], F_SETFL, O_NONBLOCK) < 0) { /* only our end: the command may wait */
        say("ERROR: pipe: %s", strerror(errno));
        if (p[0] >= 0) close(p[0]);
        if (p[1] >= 0) close(p[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        say("ERROR: fork: %s", strerror(errno));
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        /* A start must not outlive its worker, or it could land after the parent's stop. */
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != me) _exit(126);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) dup2(fd, 0);
        dup2(p[1], 1);
        dup2(p[1], 2);
        execv(HEAD_CTRL, argv);
        _exit(127);
    }
    close(p[1]);
    c->pid = pid;
    c->out = p[0];
    c->until = now_ms() + CMD_MS;
    return 0;
}

/* 1 when it has finished. Must be called again and again: a command that finds the pipe full waits. */
static int cmd_finished(struct cmd *c, int64_t now)
{
    int st;
    pid_t r = waitpid(c->pid, &st, WNOHANG);
    if (r < 0 && errno == EINTR) r = 0;
    cmd_read(c); /* after waitpid: a finished command prints nothing more */
    if (r == 0) {
        if (now >= c->until) kill(c->pid, SIGKILL);
        return 0;
    }
    c->rc = r < 0 ? -1 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    c->pid = 0;
    cmd_close(c); /* not only at its end: a child of the command may still hold the other side */
    return 1;
}

/* For the log. */
static const char *cmd_result(const struct cmd *c)
{
    static char b[40];
    if (c->answer.byte < 0) snprintf(b, sizeof b, "exit %d, answer none", c->rc);
    else snprintf(b, sizeof b, "exit %d, answer %02x", c->rc, (unsigned)c->answer.byte);
    return b;
}

/* 1 when it was answered. */
static int send_stop(void)
{
    struct cmd c;
    if (cmd_begin(&c, CMD_STOP) == 0)
        while (!cmd_finished(&c, now_ms())) usleep(20000);
    say("stop: %s", cmd_result(&c));
    return head_answered(c.rc, &c.answer);
}

/* ---- worker ---- */

struct rx {
    struct head_ctl ctl;
    struct cmd cmd;
    enum head_act act;            /* what cmd is */
    int listener, pc, bus;        /* -1: closed */
    uint8_t out[HEAD_RECORD_LEN]; /* the record on its way to the PC */
    size_t out_left;              /* bytes of it still to send */
    int status;                   /* the status that goes out next, or -1 */
    int owed;                     /* the stream may be on: a start was sent, or head_on was there already */
    int busy;                     /* the PC was told that the address is taken */
    int quit;
    unsigned long good, bad;      /* messages since the last start */
    unsigned long unsent;         /* poses among them that found the socket to the PC still full */
};

/* 1 when nothing waits any more. A broken connection is noticed in pc_read. */
static int pc_flush(struct rx *r)
{
    static const float none[4];
    for (;;) {
        while (r->out_left) {
            ssize_t n = send(r->pc, r->out + HEAD_RECORD_LEN - r->out_left, r->out_left, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return 0;
            r->out_left -= (size_t)n;
        }
        if (r->status < 0) return 1;
        head_record(r->out, HEAD_KIND_STATUS, (uint32_t)r->status, 0, none);
        r->out_left = HEAD_RECORD_LEN;
        r->status = -1;
    }
}

static void pc_status(struct rx *r, int status)
{
    if (r->pc < 0) return;
    r->status = status;
    pc_flush(r);
}

static void pc_pose(struct rx *r, const struct head_pose *p)
{
    if (r->pc < 0) return;
    if (pc_flush(r)) {
        head_record(r->out, HEAD_KIND_POSE, p->seq, p->us, p->q);
        r->out_left = HEAD_RECORD_LEN;
        if (pc_flush(r) || r->out_left < HEAD_RECORD_LEN) return;
        r->out_left = 0; /* not begun: the next pose is newer */
    }
    if (errno == EAGAIN) r->unsent++; /* else the PC has gone */
}

static void pc_close(struct rx *r, const char *why)
{
    if (r->pc < 0) return;
    close(r->pc);
    r->pc = -1;
    r->out_left = 0;
    r->status = -1;
    say("PC gone: %s", why);
}

static void pc_accept(struct rx *r, int64_t now)
{
    int one = 1, small = 4096; /* little room, so that a slow PC gets new poses and not a queue of old ones */
    int fd = accept4(r->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    pc_close(r, "another one came");
    say("PC connected");
    r->pc = fd;
    r->busy = 0;
    head_ctl_pc(&r->ctl, now, 1);
    pc_status(r, HEAD_READY);
}

static void pc_read(struct rx *r, int64_t now)
{
    char b[64];
    ssize_t n = recv(r->pc, b, sizeof b, MSG_DONTWAIT);
    if (n > 0) {
        head_ctl_ping(&r->ctl, now);
    } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
        const char *why = n == 0 ? "closed" : strerror(errno);
        head_ctl_pc(&r->ctl, now, 0);
        pc_close(r, why);
    }
}

static int listen_tcp(void)
{
    struct sockaddr_in a;
    int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(HEAD_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY); /* as on 5572: the PC comes over USB networking or adb forward */
    if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof a) == 0 && listen(fd, 2) == 0) return fd;
    say("ERROR: TCP port %d: %s", HEAD_PORT, strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}

/* DJI's message service sends the orientation to this abstract address. -1 and errno on failure. */
static int bus_open(void)
{
    static const char name[] = HEAD_BUS;
    struct sockaddr_un a;
    _Static_assert(sizeof name < sizeof a.sun_path, "HEAD_BUS is too long");
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path + 1, name, sizeof name - 1);
    if (bind(fd, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + sizeof name)) == 0) return fd;
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}

static void bus_close(struct rx *r)
{
    if (r->bus >= 0) close(r->bus);
    r->bus = -1;
}

static void bus_read(struct rx *r, int64_t now)
{
    for (int i = 0; i < 64; i++) {
        uint8_t m[HEAD_MSG_LEN + 1]; /* one more, so that a longer message shows */
        struct head_pose p;
        ssize_t n = recv(r->bus, m, sizeof m, MSG_DONTWAIT);
        if (n < 0) return;
        if (!head_parse(m, (size_t)n, &p)) {
            r->bad++;
            continue;
        }
        r->good++;
        head_ctl_msg(&r->ctl, now);
        pc_pose(r, &p);
    }
}

static void start_stream(struct rx *r, int64_t now)
{
    if (r->bus < 0) {
        r->bus = bus_open();
        if (r->bus < 0) {
            if (errno != EADDRINUSE) {
                say("ERROR: " HEAD_BUS ": %s", strerror(errno));
            } else if (!r->busy) {
                say(HEAD_BUS " is in use, no start");
                r->busy = 1;
                pc_status(r, HEAD_BUSY);
            }
            head_ctl_done(&r->ctl, now, HEAD_START, 0);
            return;
        }
        if (r->busy) head_ctl_new_count(&r->ctl); /* those were no refusals */
        r->busy = 0;
    }
    if (marker_write() < 0) {
        if (!r->owed) bus_close(r);
        head_ctl_done(&r->ctl, now, HEAD_START, 0);
        return;
    }
    r->owed = 1;
    r->good = r->bad = r->unsent = 0;
    if (cmd_begin(&r->cmd, CMD_START) < 0) head_ctl_done(&r->ctl, now, HEAD_START, 0);
}

static void stop_stream(struct rx *r, int64_t now)
{
    if (!r->owed) { /* the address was taken: nothing was sent, and a stop would end somebody else's stream */
        bus_close(r);
        head_ctl_done(&r->ctl, now, HEAD_STOP, 1);
    } else if (cmd_begin(&r->cmd, CMD_STOP) < 0) {
        head_ctl_done(&r->ctl, now, HEAD_STOP, 0);
    }
}

static void command_finished(struct rx *r, int64_t now)
{
    const int ok = head_answered(r->cmd.rc, &r->cmd.answer);
    if (r->act == HEAD_START) {
        say("start: %s", cmd_result(&r->cmd));
    } else {
        say("stop: %s, %lu messages, %lu ignored, %lu not passed on", cmd_result(&r->cmd), r->good, r->bad, r->unsent);
        if (ok) {
            r->owed = 0;
            marker_remove();
            bus_close(r); /* only now: without a listener every message writes error lines */
        }
    }
    head_ctl_done(&r->ctl, now, r->act, ok);
}

static void leave(struct rx *r, int64_t now, const char *why)
{
    say("ending: %s", why);
    r->quit = 1;
    if (r->listener >= 0) close(r->listener);
    r->listener = -1;
    head_ctl_pc(&r->ctl, now, 0);
    pc_close(r, "the reader ends");
}

static int serve(void)
{
    struct rx r;
    int64_t now = now_ms(), look_at = now;
    int asked = 0;
    memset(&r, 0, sizeof r);
    r.pc = r.bus = r.status = -1;
    cmd_init(&r.cmd);
    head_ctl_init(&r.ctl, now);
    if (access(FILE_ON, F_OK) == 0) { /* a reader before this one could not stop its stream */
        say("taking over a stream that was left on");
        marker_write();
        r.owed = r.ctl.stop_owed = 1;
    }
    r.listener = listen_tcp();
    if (r.listener < 0) leave(&r, now, "no port");

    for (;;) {
        struct pollfd p[4] = { /* poll skips the closed ones, they are -1 */
            {.fd = r.listener, .events = POLLIN},
            {.fd = r.pc, .events = (short)(POLLIN | (r.out_left ? POLLOUT : 0))},
            {.fd = r.bus, .events = POLLIN},
            {.fd = r.cmd.out, .events = POLLIN}, /* read in cmd_finished */
        };
        int status;
        poll(p, 4, POLL_MS);
        now = now_ms();
        if (p[2].revents) bus_read(&r, now);
        if (p[1].revents & POLLOUT) pc_flush(&r);
        if (p[1].revents & ~POLLOUT) pc_read(&r, now);
        if (p[0].revents) pc_accept(&r, now);
        if (r.cmd.pid && cmd_finished(&r.cmd, now)) command_finished(&r, now);
        if (now >= look_at) {
            look_at = now + LOOK_MS;
            if (!asked && access(FILE_STOP, F_OK) == 0) {
                asked = 1;
                if (!r.quit) leave(&r, now, "head_stop");
            }
        }
        if (g_quit && !r.quit) leave(&r, now, "signal");

        enum head_act act = head_ctl_tick(&r.ctl, now, &status);
        if (!r.ctl.pc) pc_close(&r, "silent");
        if (status >= 0 && !r.busy) pc_status(&r, status);
        if (act == HEAD_START || act == HEAD_STOP) r.act = act;
        if (act == HEAD_START) start_stream(&r, now);
        if (act == HEAD_STOP) stop_stream(&r, now);
        if (act == HEAD_EXIT || (r.quit && !r.ctl.stop_owed && r.ctl.cmd == HEAD_NONE)) break;
    }
    if (asked && !r.owed) unlink(FILE_STOP); /* else the parent still needs it: it brings its first try forward */
    say(r.owed ? "no answer to the stop" : "done");
    return r.owed ? EXIT_GAVE_UP : 0;
}

/* ---- parent ---- */

static int take_lock(int fd)
{
    for (int64_t until = now_ms() + LOCK_WAIT_MS;; usleep(20000)) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return 0;
        if (errno != EWOULDBLOCK && errno != EINTR) {
            say("ERROR: head_rx.lock: %s", strerror(errno));
            return 1;
        }
        if (now_ms() >= until) {
            say("another reader is running");
            return EXIT_OTHER_READER;
        }
    }
}

/* 1 once for each head_stop file: one that stays there must not cut every pause short. */
static int asked_to_stop(struct stat *seen)
{
    struct stat st;
    if (stat(FILE_STOP, &st) < 0) return 0;
    if (st.st_ino == seen->st_ino && st.st_mtim.tv_sec == seen->st_mtim.tv_sec &&
        st.st_mtim.tv_nsec == seen->st_mtim.tv_nsec) return 0;
    *seen = st;
    return 1;
}

static int still_ours(int held)
{
    return held ? access(FILE_ON, F_OK) == 0 || errno != ENOENT : marker_is_mine();
}

/* Without the lock, or with it (held) for as long as head_on cannot be written and names somebody else. Ends when a
 * stop was answered or head_on is no longer ours. */
static void stop_until_answered(int lock, int fails, int held)
{
    struct stat seen;
    memset(&seen, 0, sizeof seen);
    for (;; fails++) {
        if (fails)
            for (int64_t until = now_ms() + head_stop_wait(fails);
                 now_ms() < until && still_ours(held) && !asked_to_stop(&seen);) usleep(200000);
        if (!still_ours(held)) return;
        if (held && fails && marker_write() == 0) { /* there is room again: go on as normal */
            held = 0;
            flock(lock, LOCK_UN);
        }
        if (send_stop()) break;
    }
    /* No lock: a new reader is there and takes head_on over. */
    if (flock(lock, LOCK_EX | LOCK_NB) == 0 && still_ours(held)) {
        unlink(FILE_STOP); /* before head_on: left behind, it would end the next reader */
        marker_remove();
    }
}

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
    if (g_worker > 0) kill((pid_t)g_worker, SIGTERM); /* only the parent has one */
}

static void handle(int sig, void (*what)(int))
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = what;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
}

static int run_reader(int lock)
{
    const pid_t me = getpid();
    sigset_t term, none;
    int st = 0;
    prctl(PR_SET_CHILD_SUBREAPER, 1); /* a dead worker's command comes to this process, see below */
    sigemptyset(&none);
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    sigaddset(&term, SIGINT);
    sigprocmask(SIG_SETMASK, &term, NULL); /* until the handler knows the worker */
    handle(SIGTERM, on_signal);
    handle(SIGINT, on_signal);
    pid_t worker = fork();
    if (worker == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != me) g_quit = 1;
        sigprocmask(SIG_SETMASK, &none, NULL);
        _exit(serve());
    }
    if (worker < 0) {
        say("ERROR: fork: %s", strerror(errno));
        return 1;
    }
    g_worker = worker;
    sigprocmask(SIG_SETMASK, &none, NULL);
    while (waitpid(worker, &st, 0) < 0 && errno == EINTR) {}
    g_worker = 0;
    /* From here on only the stop matters. */
    handle(SIGTERM, SIG_IGN);
    handle(SIGINT, SIG_IGN);

    const int code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    if (!marker_is_mine()) return code;
    if (code != EXIT_GAVE_UP) say("the worker is gone, status 0x%x", (unsigned)st);
    /* Its last command dies with it. Wait for that, so that no start lands after the stop. */
    for (int64_t until = now_ms() + CMD_MS + 1000; waitpid(-1, NULL, WNOHANG) >= 0 && now_ms() < until;) usleep(10000);
    flock(lock, LOCK_UN);
    stop_until_answered(lock, code == EXIT_GAVE_UP ? HEAD_TRIES : 0, 0);
    return 0;
}

static int run_stop(int lock)
{
    if (access(FILE_ON, F_OK) != 0) return 0;
    const int held = marker_write() < 0; /* disk full: only the lock can show that somebody is at it */
    if (!held) flock(lock, LOCK_UN);
    stop_until_answered(lock, 0, held);
    return 0;
}

int main(int argc, char **argv)
{
    const int stop_only = argc == 2 && strcmp(argv[1], "--stop") == 0;
    if (argc != 1 && !stop_only) {
        fprintf(stderr, "usage: n3_head_rx [--stop]\n");
        return 64;
    }
    handle(SIGHUP, SIG_IGN);
    handle(SIGPIPE, SIG_IGN);
    handle(SIGCHLD, SIG_DFL); /* ignored by the caller, it would hide the exit codes */
    umask(022);
    int fd = open(FILE_LOG, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) g_log = fd;
    if (marker_init() < 0) {
        say("ERROR: no boot id: %s", strerror(errno));
        return 1;
    }
    int lock = open(FILE_LOCK, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
    if (lock < 0) {
        say("ERROR: head_rx.lock: %s", strerror(errno));
        return 1;
    }
    int rc = take_lock(lock);
    if (rc) return rc;
    return stop_only ? run_stop(lock) : run_reader(lock);
}
