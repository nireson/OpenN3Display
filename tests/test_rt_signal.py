# SPDX-License-Identifier: GPL-3.0-or-later
"""Signal 37 of the kernel's real-time monitor must not end the receiver (issue 81). Host only, no hardware."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SDR = ROOT / "device" / "analog-sdr"
DAEMON = (SDR / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
HEADER = (SDR / "sdr" / "n3_rt_sig.h").read_text(encoding="utf-8")
FLAGS = ["-O2", "-Wall", "-Wextra", "-Werror"]


def _body(name: str) -> str:
    start = re.search(rf"^(?:static )?[\w ]+\**{name}\([^;{{]*?\)\s*\{{", DAEMON, re.M)
    assert start, name
    return DAEMON[start.start():DAEMON.index("\n}\n", start.start()) + 3]


def _line(start: str) -> str:
    at = DAEMON.index(start)
    return DAEMON[at:DAEMON.index("\n", at) + 1]


def _run(tmp: Path, source: Path, *extra: str) -> str:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    exe = tmp / f"{source.stem}.exe"
    subprocess.run([compiler, *FLAGS, *extra, *os.environ.get("N3_TEST_CFLAGS", "").split(), str(source), "-o", str(exe)],
                   check=True, timeout=120)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    assert run.returncode == 0, run.stdout + run.stderr
    return run.stdout


def test_handler_layout_and_retry(tmp_path: Path) -> None:
    """The _Static_asserts of struct k_sigaction are part of this build and of the ARM64 one."""
    assert "ALL PASS" in _run(tmp_path, SDR / "sdr" / "test_n3_rt_sig.c")
    for field, at in (("handler", 0), ("flags", 8), ("restorer", 16), ("mask", 24)):
        assert f"_Static_assert(offsetof(n3_k_sigaction, {field}) == {at}," in HEADER
    assert "_Static_assert(sizeof(n3_k_sigaction) == 32," in HEADER


# The daemon's own code, with usbfs and the clock behind its system call. Each REAPURB is interrupted `storm` times.
HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_rt_sig.h"
#define timespec n3_timespec                 /* the C library may have its own */
typedef unsigned char u8; typedef short s16; typedef unsigned int u32; typedef int s32; typedef unsigned long long u64; typedef long long s64;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define ODJI_DIR "."
@STRUCTS@
struct odji_req { u32 magic, cmd, a0, a1, a2, a3; };
static struct usbdevfs_urb g_spec_urb;
static struct odji_req g_spec_req;
static int g_spec_pending, g_spec_urb_live, g_spec_sent_ok;
static int storm, left, reaps, eintrs, discards, sleeps;
static struct usbdevfs_urb *queue[64];
static int queued_n, fail_urb;
static int usb_async_poisoned(void) { return 0; }   /* --usb-async: test_usb_async_wiring.py */
static u64 slept_ns;
static s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    (void)a3; (void)a4; (void)a5;
    if (nr == SYS_nanosleep) {
        struct timespec *want = (struct timespec *)(size_t)a0, *rest = (struct timespec *)(size_t)a1;
        const u64 ns = (u64)want->tv_sec * 1000000000ull + (u64)want->tv_nsec;
        sleeps++;
        if (left-- > 0) {                        /* a signal after a quarter of it */
            slept_ns += ns / 4;
            CHECK(rest);
            rest->tv_sec = (s64)((ns - ns / 4) / 1000000000ull);
            rest->tv_nsec = (s64)((ns - ns / 4) % 1000000000ull);
            return -4;
        }
        slept_ns += ns;
        return 0;
    }
    if (nr == SYS_read || nr == SYS_write) return left-- > 0 ? -4 : (s64)a2;
    if (nr == SYS_ppoll) return 1;
    CHECK(nr == SYS_ioctl && a0 == 7);
    if (a1 == USBDEVFS_BULK) {                   /* the first packet: 2 KiB framing */
        return 2048;
    }
    if (a1 == USBDEVFS_SUBMITURB) { queue[queued_n++] = (struct usbdevfs_urb *)(size_t)a2; return 0; }
    if (a1 == USBDEVFS_DISCARDURB) { discards++; return 0; }
    if (a1 == USBDEVFS_REAPURBNDELAY || a1 == USBDEVFS_REAPURB) {
        if (a1 == USBDEVFS_REAPURB && left-- > 0) { eintrs++; n3_on_rt_sig(37); return -4; }
        left = storm;
        if (!queued_n) return a1 == USBDEVFS_REAPURB ? -19 : -11;
        struct usbdevfs_urb *u = queue[0];
        memmove(queue, queue + 1, (size_t)--queued_n * sizeof *queue);
        u->status = fail_urb ? -71 : 0;
        u->actual_length = u->buffer_length < 2048 ? u->buffer_length : 2048;
        *(struct usbdevfs_urb **)(size_t)a2 = u;
        reaps++;
        return 0;
    }
    CHECK(!"another request");
    return -1;
}
@CODE@
int main(void)
{
    static u8 buf[65536];
    for (storm = 0; storm < 4; storm++) {
        /* a transfer that fails: every URB that was handed in comes back before the buffers are used again */
        left = storm; reaps = eintrs = discards = 0; fail_urb = 1;
        CHECK(bulk_read_exact(7, buf, sizeof buf, 100) == -1);
        CHECK(queued_n == 0 && discards == (int)ASYNC_URB_N && eintrs >= storm);
        /* the queued request: taken back, not given up while the kernel still has it */
        g_spec_urb_live = g_spec_pending = 1;
        g_spec_urb.buffer_length = (s32)sizeof g_spec_req;
        CHECK(sys_ioctl(7, USBDEVFS_SUBMITURB, &g_spec_urb) == 0);
        left = storm; fail_urb = 0; eintrs = 0;
        spec_reap_out(7);
        CHECK(!g_spec_urb_live && queued_n == 0 && g_spec_sent_ok && eintrs == storm);
        /* nothing there any more: the error still ends the wait */
        g_spec_urb_live = 1; left = storm;
        spec_reap_out(7);
        CHECK(!g_spec_urb_live);
        left = storm; CHECK(sys_read(7, buf, 40) == 40);
        left = storm; CHECK(sys_write(7, buf, 40) == 40);
        left = storm; sleeps = 0; slept_ns = 0;
        sleep_ms(1500);
        CHECK(sleeps == storm + 1 && slept_ns == 1500000000ull);
    }
    CHECK(g_sig37 > 0 && g_sig37 == g_rt_sigs);
    puts("signals ok");
    return 0;
}
"""


def test_no_urb_is_lost_when_a_signal_interrupts_the_wait(tmp_path: Path) -> None:
    structs = "".join(DAEMON[m.start():DAEMON.index("\n", m.start()) + 1] for m in re.finditer(
        r"^#define (?:SYS_(?:read|write|ppoll|ioctl|nanosleep)|USBDEVFS_\w+|EP_IN|POLL\w+)\b", DAEMON, re.M))
    for name in ("struct usbdevfs_bulktransfer {", "struct usbdevfs_urb {", "struct timespec {", "struct pollfd {"):
        structs += DAEMON[DAEMON.index(name):DAEMON.index("};", DAEMON.index(name)) + 3]
    pipeline = DAEMON[DAEMON.index("#define ASYNC_URB_N "):DAEMON.index("static int bulk_read_exact(")]
    code = "".join([_line("static s64 sys_read("), _line("static s64 sys_write("), _line("static s64 sys_ioctl("),
                    _line("static s64 sys_reap_urb("), _line("static void mset("), _body("sleep_ms"), _body("spec_urb_reaped"), _body("bulk_xfer"),
                    pipeline, _body("bulk_read_exact"), _body("spec_reap_out")])
    source = tmp_path / "reap.c"
    source.write_text(HARNESS.replace("@STRUCTS@", structs).replace("@CODE@", code), encoding="utf-8")
    assert "signals ok" in _run(tmp_path, source, "-I", str(SDR / "sdr"))


def test_every_blocking_reap_is_asked_again() -> None:
    assert DAEMON.count("sys_ioctl(fd, USBDEVFS_REAPURB, ") == 1      # in sys_reap_urb only
    assert "N3_RETRY_EINTR(sys_ioctl(fd, USBDEVFS_REAPURB, urb))" in _line("static s64 sys_reap_urb(")
    assert DAEMON.count("sys_reap_urb(fd, &") == 3
    for name in ("bulk_read_exact", "spec_reap_out", "bulk_read_stream_to_ring"):
        assert "sys_reap_urb(fd, &" in _body(name), name
    # ppoll and wait4 looked for it before; nothing else calls them
    assert DAEMON.count("if (pr == -4) continue;") == 2 and DAEMON.count("sc6(SYS_ppoll,") == 3
    assert "pr == -4 ||" in _body("ua_wait")   # the third: its caller (usb_async.c) looks again in a loop
    assert DAEMON.count("sc6(SYS_wait4,") == DAEMON.count("if (w == -4) continue;") == 1


def test_handler_is_there_before_any_thread() -> None:
    main = _body("c_main")
    install = main.index("n3_rt_sig_install(set_rt_action)")
    assert install < main.index("sys_mkdir(") < main.index("spawn_worker_thread(")
    assert "sc6(SYS_rt_sigaction, (u64)sig, (u64)act, 0, N3_SIGSET_SIZE, 0, 0)" in DAEMON
    assert "#define SYS_rt_sigaction  134\n" in DAEMON
    code = re.sub(r"/\*.*?\*/", "", HEADER, flags=re.S)
    assert "SIG_IGN" not in code
    # async-signal-safe: two atomic additions and nothing else
    handler = code[code.index("static void n3_on_rt_sig(int s)\n{"):]
    handler = handler[:handler.index("\n}")]
    assert set(re.findall(r"(\w+)\s*\(", handler)) == {"n3_on_rt_sig", "__atomic_add_fetch", "if"}


def test_the_numbers_are_logged_by_the_background_thread_only() -> None:
    line = _body("log_rt_line")
    assert '"[perf] sig37="' in line and '" rtsig="' in line and '" usb%="' in line
    assert DAEMON.count("log_rt_line(") == 2 and "log_rt_line(now_us());" in _body("aux_worker_main")
    assert _body("aux_worker_main").count("log_use_ring") == 0
    # The decoder's own [perf] line stays as it is for everything that reads it.
    demod = _body("demod_worker_main")
    assert "sig37" not in demod and "g_rt_sigs" not in demod


def test_a_resumed_receiver_is_not_ended_by_the_start_limit() -> None:
    main = _body("c_main")
    assert 'streq(argv[i], "--resume")' in main
    assert main.count("start_wait = !resumed;") == 1 and "start_wait = 1;" not in main
    # only the first set-mode: a later one starts a session of its own
    assert re.search(r"start_wait = !resumed;\s*resumed = 0;", main)


def test_priorities_and_cores_are_unchanged() -> None:
    """Moving the decoder off Core 0 waits for a latency measurement on goggles."""
    assert "set_rt_fifo(45);" in _body("c_main") and "set_cpu_affinity(1u);" in _body("c_main")
    budget = (SDR / "sdr" / "n3_rt_budget.h").read_text(encoding="utf-8")
    for name, value in (("N3_RT_DRAIN_PCT", 65), ("N3_RT_IQ_DRAIN_PCT", 75), ("N3_RT_DEC_DRAIN_PCT", 75)):
        assert re.search(rf"#define {name} {value}\b", budget)
    assert "sum under 950 ms" in budget and "kills a thread that uses" not in budget
