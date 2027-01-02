# SPDX-License-Identifier: GPL-3.0-or-later
"""--pll-follow of the VIDEO0 receiver (an experiment, off by default): the part of n3_video0_rx.c around
v0_pll_follow.h, compiled from its own source over a fake page of registers, fake signals and a simulated LCD.

Host only: nothing of it has run on goggles. The rules themselves are tested by test_v0_pll_follow.c, which runs in
test_analog_native.py."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
RX_DIR = ROOT / "device" / "video0-rx"
RX = (RX_DIR / "n3_video0_rx.c").read_text(encoding="utf-8")
HEADER = (RX_DIR / "v0_pll_follow.h").read_text(encoding="utf-8")
START, END = "/* ----------------------------- --pll-follow", "/* ------------------------------------------------------- end of --pll-follow */"


def _function(name: str) -> str:
    start = re.search(rf"^(?:static )?[\w ]+\**\b{name}\([^;{{]*?\)\s*\{{", RX, re.M)
    assert start, name
    return RX[start.start():RX.index("\n}\n", start.start()) + 3]


ARM64 = {"SIGHUP": 1, "SIGINT": 2, "SIGQUIT": 3, "SIGILL": 4, "SIGTRAP": 5, "SIGABRT": 6, "SIGBUS": 7, "SIGFPE": 8, "SIGKILL": 9,
         "SIGSEGV": 11, "SIGTERM": 15, "SIGCHLD": 17, "SIGCONT": 18, "SIGSTOP": 19, "SIGTSTP": 20, "SIGTTIN": 21, "SIGTTOU": 22,
         "SIGURG": 23, "SIGXFSZ": 25, "SIGWINCH": 28}

HARNESS = r"""
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "v0_pll_follow.h"
#undef NDEBUG
static jmp_buf out;
#define longjmp_out() longjmp(out, 1)
static const char *what = "";
static void failed(int line, const char *c) { fflush(stderr); printf("%s line %d: %s\n", what, line, c); exit(1); }
#define CHECK(c) ((c) ? (void)0 : failed(__LINE__, #c))

/* ---- the system, faked ---- */
#undef sa_handler
#undef sigemptyset
#undef SIG_IGN
#undef SIG_DFL
@UNDEF@
#undef sa_sigaction
#undef SA_ONSTACK
#undef SA_NODEFER
#undef SA_SIGINFO
#undef SYS_rt_tgsigqueueinfo
#undef O_RDWR
#undef O_SYNC
#undef O_CLOEXEC
#undef PROT_READ
#undef PROT_WRITE
#undef MAP_SHARED
#undef MAP_FAILED
#undef RTLD_DEFAULT
#undef PROP_VALUE_MAX
#undef __aarch64__                       /* so that every barrier is the one below */
enum { @ENUM@ };                      /* arm64 Linux */
#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SA_ONSTACK 0x08000000
#define SA_NODEFER 0x40000000
#define SA_SIGINFO 4
#define SYS_rt_tgsigqueueinfo 240
#define O_RDWR 2
#define O_SYNC 0x101000
#define O_CLOEXEC 0x80000
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FAILED ((void *)-1)
#define RTLD_DEFAULT NULL
#define PROP_VALUE_MAX 92

typedef struct { int no, code; void *data; } f_siginfo;
struct f_sigaction { union { void (*sa_handler)(int); void (*sa_sigaction)(int, f_siginfo *, void *); }; int sa_mask, sa_flags; };
static struct f_sigaction act[65], act0[65];
static int sigactions, bad_set, bad_get, fail_requeue, raised, requeued, opens, maps, dlsyms, regs_cb, threads, joins, syncs, closes;
static void (*exit_fn[2])(void);
static int exits, fail_exit;
static int fail_open, fail_map, fail_sym, fail_cb, fail_thread;
static const char *device = "e3t_zv300", *firmware = "01.00.09.00", *build = "29024";
static _Alignas(4096) uint32_t page[1024], page0[1024];
static uint64_t clock_us = 5000000;
static int (*vsync_cb)(void *, void *, void *);
#define FRAC page[0x12c / 4]
#define FRAC0 0x00e00000u

static int f_sigaction(int s, const struct f_sigaction *n, struct f_sigaction *o)
{
    CHECK(s >= 1 && s <= 64);
    if (s == (n ? bad_set : bad_get)) { errno = 22; return -1; }
    if (o) *o = act[s];
    if (n) { act[s] = *n; sigactions++; }
    return 0;
}
static void at_raise(int s);
static int f_raise(int s) { raised = s; at_raise(s); return 0; }
static f_siginfo sent = { 0, 1, &sent };
static long f_requeue(long nr, int pid, int tid, int s, f_siginfo *si)
{
    CHECK(nr == 240 && pid == 100 && tid == 200 && si == &sent && si->no == s && si->code == 1 && si->data == &sent);
    if (fail_requeue) return -1;
    requeued++;
    return f_raise(s);
}
static int f_open(const char *p, int flags)
{
    CHECK(!strcmp(p, "/dev/mem") && flags == (O_RDWR | O_SYNC | O_CLOEXEC));
    opens++;
    if (fail_open) { errno = 13; return -1; }
    return 77;
}
static void *f_mmap(void *a, size_t n, int prot, int flags, int fd, unsigned long long off)
{
    CHECK(!a && n == 4096 && prot == 3 && flags == MAP_SHARED && fd == 77 && off == 0xf5e44000ull);
    maps++;
    return fail_map ? MAP_FAILED : page;
}
static int f_register(void *inst, int8_t plane, void *cb, void *user)
{
    CHECK(inst == (void *)0x1234 && plane == 4 && !user);
    regs_cb++;
    if (fail_cb) return -5;
    vsync_cb = (int (*)(void *, void *, void *))cb;
    return 0;
}
static void *f_dlsym(void *lib, const char *name)
{
    CHECK(!lib && !strcmp(name, "duss_hal_display_register_vsync_callback"));
    dlsyms++;
    return fail_sym ? NULL : (void *)f_register;
}
static int f_prop(const char *name, char *out)
{
    const char *v = !strcmp(name, "ro.product.device") ? device : !strcmp(name, "dji.prop.external_version") ? firmware :
                    !strcmp(name, "ro.build.version.incremental") ? build : NULL;
    CHECK(v);
    strcpy(out, v);
    return (int)strlen(v);
}
static int f_atexit(int quick, void (*fn)(void)) { CHECK(!threads); if (fail_exit == 1 + quick) return -1; exit_fn[quick] = fn; exits++; return 0; }
static void *(*thread_fn)(void *);
static int f_create(pthread_t *t, const void *a, void *(*fn)(void *), void *u)
{
    (void)t; (void)a; CHECK(!u);
    threads++;
    if (fail_thread) return 11;
    thread_fn = fn;
    return 0;
}
static void at_sync(void);
static void in_nap(void);
static void f_sync(void) { syncs++; at_sync(); }
static int f_clock(struct timespec *ts) { ts->tv_sec = (time_t)(clock_us / 1000000); ts->tv_nsec = (long)(clock_us % 1000000) * 1000; return 0; }
static void f_nanosleep(const struct timespec *ts) { CHECK(ts->tv_sec == 0 && ts->tv_nsec == 1000000); clock_us += 1000; in_nap(); }
static void f_usleep(unsigned us);

#define sigaction f_sigaction
#define sigemptyset(s) (*(s) = 0)
#define raise(s) f_raise(s)
#define siginfo_t f_siginfo
#define atexit(f) f_atexit(0, f)
#define at_quick_exit(f) f_atexit(1, f)
#define syscall(n, p, t, s, i) f_requeue(n, p, t, s, i)
#define getpid() 100
#define gettid() 200
#define open(p, f) f_open(p, f)
#define close(fd) (CHECK((fd) == 77), closes++)
#define mmap f_mmap
#define dlsym f_dlsym
#define __system_property_get f_prop
#define pthread_create(t, a, f, u) f_create(t, a, f, u)
#define pthread_join(t, r) (joins++, CHECK(g_follow.pll.closed))
#define clock_gettime(c, ts) f_clock(ts)
#define nanosleep(ts, r) f_nanosleep(ts)
#define usleep(us) f_usleep(us)
#define __sync_synchronize() f_sync()
#define write(fd, b, n) ((void)(b), (ssize_t)(n))

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_stop_by_signal = 0;
static int g_sig_pipe[2] = { -1, -1 };
@CODE@

/* ---- the world: an LCD at the rate of the register, a PC at src_ppm, 50 ms a call ---- */
static double src_ppm = -30.0, next_vsync, next_frame;
static uint64_t until_us;
static int pictures = 1;
static uint32_t seen;                    /* the fraction at the last look */
static uint32_t may_stay;                /* a clock that somebody else has set: the fraction in it */
static uint64_t moved_us;
static void (*every)(void);              /* called once a tick, between two steps */

static double trim_ppm(void) { return ((double)FRAC - FRAC0) / (61.875 * 16777216.0) * 1e6; }

static void look(void)
{
    /* one word of the page at most is not as it was, inside 100 ppm, and it moves by 4 ppm in 50 ms or back home */
    for (int i = 0; i < 1024; i++) CHECK(i == 0x12c / 4 || page[i] == page0[i]);
    CHECK(FRAC == may_stay || fabs(trim_ppm()) <= 100.0);
    if (FRAC != seen) {
        CHECK(FRAC == FRAC0 || fabs((double)FRAC - (double)seen) <= 4e-6 * 61.875 * 16777216.0);
        CHECK(FRAC == FRAC0 || moved_us == 0 || clock_us - moved_us >= 50000);
        seen = FRAC;
        moved_us = clock_us;
    }
}

static void f_usleep(unsigned us)
{
    CHECK(us == 50000);
    look();
    if (every) every();
    const uint64_t end = clock_us + us + 60;         /* a little late, like a real one */
    if (next_vsync == 0) { next_vsync = (double)clock_us + 5000; next_frame = (double)clock_us + 9000; }
    while (next_vsync < (double)end || next_frame < (double)end) {
        if (next_vsync < next_frame) {
            clock_us = (uint64_t)next_vsync;
            vsync_cb(NULL, NULL, NULL);
            next_vsync += 1e6 / 60.0 / (1 + trim_ppm() * 1e-6);
        } else {
            clock_us = (uint64_t)next_frame;
            if (pictures) pll_follow_frame();
            next_frame += 1e6 / 60.0 / (1 + src_ppm * 1e-6);
        }
    }
    clock_us = end;
    if (clock_us >= until_us) longjmp_out();
}
"""

SCENARIOS = r"""
static char line[160];
static const char *text(void) { return pll_follow_text(line, sizeof line); }
static int has(const char *s) { return strstr(text(), s) != NULL; }

/* The real thread function, for that many seconds. */
static void run(double s)
{
    until_us = clock_us + (uint64_t)(s * 1e6);
    if (!setjmp(out)) thread_fn(NULL);
}

/* ---- signals at a chosen moment ---- */
static int sig_at = -1, sig_no, in_signal;      /* at which barrier, counted from the next step on: 0 before its store,
                                                 * 1 after it, 2 after the read behind it, then the reads of the next tick */
static int in_step, by_exit;                    /* by_exit: 1 exit(), 2 quick_exit() instead of a signal */
static int home(void) { return FRAC == (may_stay ? may_stay : FRAC0); }
static int skipped(int s)                       /* 9, 19: can't be caught. 17 to 23, 28: end nobody. 2, 15: on_sig */
{
    return s == 2 || s == 9 || s == 15 || (s >= 17 && s <= 23) || s == 28;
}
static void at_sync(void)
{
    if (in_signal || sig_at < 0) return;
    in_step |= g_follow.pll.busy;
    if (!in_step || sig_at-- != 0) return;
    in_signal = 1;
    errno = 4711;
    if (by_exit) { exit_fn[by_exit - 1](); errno = 4711; }
    else if (sig_no == SIGTERM) on_sig(SIGTERM);
    else {
        CHECK(act[sig_no].sa_sigaction == on_fatal);
        CHECK(act[sig_no].sa_flags == (SA_ONSTACK | SA_SIGINFO | (sig_no >= 32 ? SA_NODEFER : 0)));
        sent.no = sig_no;
        act[sig_no].sa_sigaction(sig_no, &sent, NULL);
    }
    CHECK(errno == 4711);
    CHECK(home());                               /* also when the program ends right here */
    in_signal = 0;
}
static void old_handler(int s) { (void)s; }
static void at_raise(int s)
{
    CHECK(home());                               /* the clock comes first */
    CHECK(!memcmp(&act[s], &act0[s], sizeof act[s]));  /* and then the action from before */
}

static void setup(int asked)
{
    memset(page, 0x5a, sizeof page);
    page[0x124 / 4] = 0xbd24103du;
    FRAC = FRAC0;
    page[0x1dc / 4] = 0x030f0703u;
    memcpy(page0, page, sizeof page);
    seen = FRAC0;
    act[SIGHUP].sa_handler = SIG_IGN;            /* nohup */
    act[SIGXFSZ].sa_handler = SIG_IGN;
    act[SIGSEGV].sa_handler = old_handler;       /* bionic's crash report */
    act[40].sa_handler = old_handler;            /* a timer of a library */
    act[40].sa_flags = SA_SIGINFO;
    memcpy(act0, act, sizeof act);
    g_follow.asked = asked;
}
static void start(void) { pll_follow_start((void *)0x1234, 4); }
static void untouched(void) { CHECK(!memcmp(page, page0, sizeof page)); }

static void off(void)
{
    setup(0);
    start();
    pll_follow_client(1);
    pll_follow_frame();
    CHECK(!strcmp(text(), ""));
    pll_follow_client(0);
    on_sig(SIGTERM);
    pll_follow_end();
    CHECK(g_stop && g_stop_by_signal);
    CHECK(!opens && !maps && !dlsyms && !regs_cb && !threads && !joins && !exits && !sigactions && !syncs && !raised);
    CHECK(clock_us == 5000000);                  /* and nobody waited */
    untouched();
}

static void refused(const char *why)
{
    char want[80];
    snprintf(want, sizeof want, " pll_follow=refused why=%s", why);
    start();
    CHECK(!strcmp(text(), want));
    CHECK(!g_follow.running);
    CHECK(!memcmp(act, act0, sizeof act));        /* no handler of ours stays */
    pll_follow_client(1);
    pll_follow_frame();
    pll_follow_client(0);
    on_sig(SIGTERM);
    pll_follow_end();
    CHECK(!joins && opens == closes + fail_open);
    CHECK(!memcmp(page, page0, sizeof page));
}

static void follow(void)
{
    setup(1);
    start();
    CHECK(g_follow.running && opens == 1 && closes == 1 && maps == 1 && regs_cb == 1 && threads == 1);
    for (int s = 1; s <= 64; s++) {
        const int ours = act[s].sa_sigaction == on_fatal;
        CHECK(ours == (!skipped(s) && s != SIGHUP && s != SIGXFSZ));
        if (!ours) CHECK(!memcmp(&act[s], &act0[s], sizeof act[s]));
    }
    CHECK(sigactions == 64 - 11 - 2);
    run(20);
    untouched();                                 /* nobody is connected */
    CHECK(!strcmp(text(), " pll_follow=disarmed lock=none trim_ppm=+0.00 phase_us=0"));
    pll_follow_client(1);
    run(5);
    CHECK(has(" pll_follow=armed lock=measuring trim_ppm=+0.00 "));
    untouched();
    run(400);
    CHECK(has(" pll_follow=armed lock=following trim_ppm=-") && !has("why="));
    CHECK(fabs(trim_ppm() + 30.0) < 3.0);
    const char *ph = strstr(text(), "phase_us=");
    CHECK(ph && abs(atoi(ph + 9) - 4000) < 300);

    /* the client goes: the original is back before the call returns, and late pictures change nothing */
    pll_follow_client(0);
    untouched();
    run(30);
    untouched();
    CHECK(has("disarmed lock=none trim_ppm=+0.00"));

    /* the next one */
    pll_follow_client(1);
    run(40);
    CHECK(FRAC != FRAC0);
    pictures = 0;                                /* it is there, but sends nothing */
    run(0.7);
    untouched();
    pictures = 1;
    run(40);
    CHECK(FRAC != FRAC0);
    pll_follow_client(0);                        /* a handover: one goes, one comes */
    untouched();
    pll_follow_client(1);
    run(40);
    CHECK(FRAC != FRAC0);

    /* the renderer or the session ends without a signal */
    pll_follow_end();
    untouched();
    CHECK(joins == 1 && !g_stop);                /* the other threads of the receiver are not its business */
    thread_fn(NULL);                             /* what the thread still does: nothing */
    untouched();
}

static void far_away(double ppm)
{
    setup(1);
    src_ppm = ppm;
    start();
    pll_follow_client(1);
    run(60);
    untouched();
    CHECK(has("armed lock=out_of_range trim_ppm=+0.00"));
}

/* While the handler waits for the step under way, the kernel sends the same signal once more. */
static int again;
static void in_nap(void)
{
    if (!in_signal || !again || !g_follow.pll.busy) return;
    again = 0;
    sig_at = 0;
    in_signal = 0;
    at_sync();
    CHECK(raised == sig_no);
    act[sig_no] = (struct f_sigaction){ .sa_sigaction = on_fatal, .sa_flags = SA_ONSTACK | SA_SIGINFO | SA_NODEFER };
    in_signal = 1;
    errno = 4711;
}

/* A signal at each barrier of the ticks from here on: before the store, after it, after the reads. */
static void signal_case(int s, int at, int twice)
{
    setup(1);
    start();
    pll_follow_client(1);
    for (int i = 0; i < 200 && FRAC == FRAC0; i++) run(0.1);
    CHECK(FRAC != FRAC0 && fabs(trim_ppm()) < 20.0);     /* on its way to the limit: a step in every tick */
    sig_no = s;
    sig_at = at;
    again = twice;
    run(3);
    CHECK(sig_at < 0 && !again);
    CHECK(FRAC == FRAC0);
    if (s == SIGTERM) CHECK(!raised && !requeued);
    else CHECK(raised == s && requeued == ( fail_requeue ? 0 : 1 + twice));
    run(3);                                      /* a thread that goes on for a while */
    CHECK(FRAC == FRAC0);
    pll_follow_end();
    untouched();
}

static int meddle_tick;
static uint32_t meddle_off, meddle_val;
static void meddle(void) { if (++meddle_tick == 20) { page[meddle_off / 4] = meddle_val; memcpy(page0, page, sizeof page); seen = may_stay = FRAC; } }
/* end: how the program goes. 0: on its own, else the signal. */
static void changed(uint32_t off_, uint32_t val, int end)
{
    setup(1);
    start();
    pll_follow_client(1);
    run(40);
    CHECK(FRAC != FRAC0);
    meddle_off = off_; meddle_val = val;
    every = meddle;
    src_ppm = 60;
    run(20);
    untouched();                                 /* nothing was written over it */
    CHECK(has(" pll_follow=disarmed ") && has(" why=register_changed"));
    pll_follow_client(0);
    untouched();
    if (end) {
        sig_no = end;
        sig_at = 0;
        in_step = 1;
        f_sync();
        CHECK(raised == (end == SIGTERM ? 0 : end));
    }
    pll_follow_end();
    untouched();
}

int main(int argc, char **argv)
{
    CHECK(argc > 1);
    what = argv[1];
    const char *a = argc > 2 ? argv[2] : "", *b = argc > 3 ? argv[3] : "0";
    if (!strcmp(what, "off")) off();
    else if (!strcmp(what, "follow")) follow();
    else if (!strcmp(what, "far")) far_away(atof(a));
    else if (!strcmp(what, "signal") || !strcmp(what, "twice") || !strcmp(what, "norequeue")) {
        fail_requeue = what[0] == 'n';
        signal_case(atoi(a), atoi(b), what[0] == 't');
    }
    else if (!strcmp(what, "exit")) { by_exit = 1 + atoi(a); signal_case(SIGTERM, atoi(b), 0); }
    else if (!strcmp(what, "changed")) changed((uint32_t)strtoul(a, NULL, 0), (uint32_t)strtoul(b, NULL, 0), argc > 4 ? atoi(argv[4]) : 0);
    else if (!strcmp(what, "refuse")) {
        setup(1);
        const char *why = a;
        if (!strcmp(b, "device")) device = "e3t_zv300x";
        else if (!strcmp(b, "nodevice")) device = "";
        else if (!strcmp(b, "firmware")) firmware = "01.00.10.00";
        else if (!strcmp(b, "build")) build = "32056";      /* with the old version text */
        else if (!strcmp(b, "open")) fail_open = 1;
        else if (!strcmp(b, "map")) fail_map = 1;
        else if (!strcmp(b, "sym")) fail_sym = 1;
        else if (!strcmp(b, "cb")) fail_cb = 1;
        else if (!strcmp(b, "thread")) fail_thread = 1;
        else if (!strcmp(b, "atexit")) fail_exit = 1;
        else if (!strcmp(b, "quick")) fail_exit = 2;
        else if (!strncmp(b, "set", 3)) bad_set = atoi(b + 3);
        else if (!strncmp(b, "get", 3)) bad_get = atoi(b + 3);
        else {                                   /* offset of a register: each single bit, then none and all */
            const int i = (int)strtoul(b, NULL, 0) / 4;
            const uint32_t good = page[i];
            for (int bit = 0; bit < 34; bit++) {
                page[i] = page0[i] = bit < 32 ? good ^ (1u << bit) : bit == 32 ? 0u : 0xffffffffu;
                g_follow.pll = (v0_pll_t){ 0 };
                refused(why);
                CHECK(!sigactions && !threads && !regs_cb);
            }
            puts("ok");
            return 0;
        }
        refused(why);
        if (!strcmp(b, "device") || !strcmp(b, "nodevice") || !strcmp(b, "firmware") || !strcmp(b, "build")) CHECK(!opens && !dlsyms);
        if (strcmp(b, "thread")) CHECK(!threads);
        if (strcmp(b, "thread") && strcmp(b, "atexit") && strcmp(b, "quick") && strncmp(b, "set", 3) && strncmp(b, "get", 3)) CHECK(!sigactions);
    } else if (!strcmp(what, "late")) {          /* the signal came before the start */
        setup(1);
        on_sig(SIGTERM);
        start();
        CHECK(!g_follow.running && !threads);
        untouched();
    } else return 2;
    puts("ok");
    return 0;
}
"""


@pytest.fixture(scope="module")
def glue(tmp_path_factory: pytest.TempPathFactory) -> Path:
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        pytest.skip("Host C compiler unavailable")
    tmp = tmp_path_factory.mktemp("pll_follow")
    code = _function("now_us") + RX[RX.index(START):RX.index(END)] + _function("on_sig")
    head = HARNESS.replace("@UNDEF@", "\n".join(f"#undef {n}" for n in ARM64)).replace("@ENUM@", ", ".join(f"{n} = {v}" for n, v in ARM64.items()))
    (tmp / "glue.c").write_text(head.replace("@CODE@", code) + SCENARIOS, encoding="utf-8")
    exe = tmp / "glue.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    subprocess.run([cc, "-O1", "-Wall", "-Wextra", *extra, "-I", str(RX_DIR), str(tmp / "glue.c"), "-lm", "-pthread", "-o", str(exe)],
                   check=True, timeout=90)
    return exe


def _run(exe: Path, *args: str) -> subprocess.CompletedProcess[str]:
    run = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, (args, run.stdout, run.stderr)
    return run


def test_without_the_option_nothing_is_opened_registered_or_written(glue: Path) -> None:
    run = _run(glue, "off")
    assert run.stdout == "ok\n" and run.stderr == ""


@pytest.mark.parametrize("why, fault", [
    ("other_goggles_or_firmware", "device"), ("other_goggles_or_firmware", "nodevice"), ("other_goggles_or_firmware", "firmware"),
    ("other_goggles_or_firmware", "build"),
    ("no_vsync_callback", "sym"), ("dev_mem_open", "open"), ("dev_mem_map", "map"),
    ("registers", "0x124"), ("registers", "0x12c"), ("registers", "0x1dc"), ("vsync_callback", "cb"), ("thread", "thread"),
    ("signals", "set3"), ("signals", "set37"), ("signals", "get64"), ("exit_handler", "atexit"), ("exit_handler", "quick")])
def test_refusals_write_nothing(glue: Path, why: str, fault: str) -> None:
    run = _run(glue, "refuse", why, fault)
    assert run.stdout == "ok\n"
    assert f"pll_follow: refused ({why}" in run.stderr and "nothing was written" in run.stderr


def test_follows_and_gives_the_clock_back_for_every_way_a_client_can_go(glue: Path) -> None:
    run = _run(glue, "follow")
    assert run.stdout == "ok\n"
    lines = run.stderr.splitlines()
    assert lines[0] == "pll_follow: armed, pixel clock fraction 0x00e00000"
    assert re.fullmatch(r"pll_follow: ended after \d+ steps, pixel clock fraction 0x00e00000 \(original\)", lines[1])
    assert len(lines) == 2  # nothing on the way: the state is in the stats line


@pytest.mark.parametrize("ppm", ["-1000", "-150", "333", "1000"])
def test_a_source_too_far_away_keeps_the_native_clock(glue: Path, ppm: str) -> None:
    _run(glue, "far", ppm)


# 15 goes to on_sig, 1 and 25 are ignored in this test's world, the others left out end no process or can't be caught
SIGNALS = [15, *(s for s in range(1, 65) if s not in (1, 2, 9, 15, 17, 18, 19, 20, 21, 22, 23, 25, 28))]


@pytest.mark.parametrize("signo", SIGNALS)
def test_a_signal_at_any_moment_of_a_step_leaves_the_original_clock(glue: Path, signo: int) -> None:
    for at in range(9):  # the store and what is around it, the reads of the next tick, the next store
        assert _run(glue, "signal", str(signo), str(at)).stdout == "ok\n"


@pytest.mark.parametrize("quick", ["0", "1"])
def test_a_library_that_calls_exit_leaves_the_original_clock(glue: Path, quick: str) -> None:
    for at in range(9):
        assert _run(glue, "exit", quick, str(at)).stdout == "ok\n"


def test_a_second_real_time_signal_while_the_first_one_waits(glue: Path) -> None:
    """The kernel's force_sig(37) ends a process that has the signal blocked, so it must not be (n3_rt_sig.h)."""
    for at in range(3):  # a step is under way, so the handler waits
        assert _run(glue, "twice", "37", str(at)).stdout == "ok\n"


def test_a_signal_that_cannot_be_sent_again_with_its_data_is_raised(glue: Path) -> None:
    for signo in ("11", "37"):
        assert _run(glue, "norequeue", signo, "1").stdout == "ok\n"


@pytest.mark.parametrize("end", ["0", "15", "11", "37"])
@pytest.mark.parametrize("off, value", [("0x124", "0xbd24103c"), ("0x1dc", "0x030f0803"), ("0x12c", "0x00d00000")])
def test_a_clock_that_somebody_else_has_set_is_left_alone(glue: Path, off: str, value: str, end: str) -> None:
    run = _run(glue, "changed", off, value, end)
    assert "NOT THE ORIGINAL: somebody else has set the clock, left alone" in run.stderr.splitlines()[-1]


def test_a_stop_before_the_start_keeps_it_off(glue: Path) -> None:
    _run(glue, "late")


def test_only_the_option_or_the_file_turns_it_on() -> None:
    assert RX.count("g_follow.asked = 1") == 2
    assert 'strcmp(argv[i], "--pll-follow") == 0) {\n            g_follow.asked = 1;' in RX
    assert "if (access(V0_PLL_FLAG_PATH, F_OK) == 0) g_follow.asked = 1;" in RX
    assert '#define V0_PLL_FLAG_PATH   "/data/local/tmp/odji/exp_pll_follow"' in HEADER
    # nothing we ship asks for it
    for top in ("src", "host", "device"):
        for p in (ROOT / top).rglob("*"):
            if p.suffix in (".py", ".sh", ".cpp", ".c", ".h", ".ps1") and p.parent != RX_DIR:
                text = p.read_text(encoding="utf-8", errors="replace")
                assert "pll-follow" not in text and "exp_pll_follow" not in text, p


def test_the_receiver_calls_it_in_the_right_places() -> None:
    main = _function("main")
    # not in the smoke test, before the first client, and over before the DJI UI is asked for
    order = ["init_osd(c);", "SMOKE_TEST_OK", "_exit(0);", "V0_PLL_FLAG_PATH", "pll_follow_start(c->disp_inst, c->plane);",
             "serve_tcp(c,", "pll_follow_end();", "spawn_stock_ui_restore();", "_exit(0);"]
    at = -1
    for step in order:
        at = main.index(step, at + 1)
    client = _function("serve_client")
    assert client.index("pll_follow_client(1);") < client.index("v0_rx_serve_client(") < client.index("pll_follow_client(0);")
    assert client.count("return") == 1  # no way around the last one
    full = _function("cb_frame_full")
    assert full.index("st_decoded") < full.index("pll_follow_frame();") < full.index("present_frame(c, idx);")
    # the callbacks of the decoder and the display never wait for a lock of it
    assert "pthread_mutex_trylock" in _function("pll_follow_frame") and "pthread_mutex_lock" not in _function("pll_follow_frame")
    assert "mutex" not in _function("on_vsync")
    assert "v0_pll_close(&g_follow.pll, nap_1ms);" in _function("on_sig")
    # the log: at the end of the line that was there, once per line
    assert 'idr_req=%lu%s\\n"' in _function("log_stats")


def test_one_store_to_one_register() -> None:
    assert RX.count('"/dev/mem"') == 1 and RX.count("mmap(") == 1
    assert RX.count("g_follow.regs +") == 2 and "(g_follow.regs + V0_PLL_OFF_FRAC) = value;" in RX
    assert not re.search(r"write_frac\(", RX.replace("pll_reg_write_frac(", ""))
    assert "void (*write_frac)(void *user, uint32_t value);" in HEADER


def test_the_header_is_pure_and_our_own() -> None:
    assert HEADER.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")
    assert re.findall(r"^\s*#\s*include\s*(\S+)", HEADER, re.M) == ["<stddef.h>", "<stdint.h>"]
    assert re.findall(r'^\s*#\s*include\s*"([^"]+)"', RX, re.M) == ["v0_link.h", "v0_pll_follow.h", "v0_rx_serve.h"]
