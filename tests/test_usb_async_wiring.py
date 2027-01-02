# SPDX-License-Identifier: GPL-3.0-or-later
"""The receiver around the depth-N USB reader (--usb-async), compiled from its own source over a usbfs that fails,
and its temperature reading over sensor files that do.

Host only: the reader has not run on goggles yet. OpenDJI's tests of the reader itself run in test_analog_native.py."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
ANALOG = ROOT / "device" / "analog-sdr"
SDR = ANALOG / "sdr"
DAEMON = (ANALOG / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")


def _body(name: str) -> str:
    start = re.search(rf"^(?:static )?[\w ]+\**\b{name}\([^;{{]*?\)\s*\{{", DAEMON, re.M)
    assert start, name
    return DAEMON[start.start():DAEMON.index("\n}\n", start.start()) + 3]


def _between(start: str, end: str) -> str:
    at = DAEMON.index(start)
    return DAEMON[at:DAEMON.index(end, at)]


HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_rt_sig.h"
#define timespec n3_timespec
typedef unsigned char u8; typedef short s16; typedef unsigned int u32; typedef int s32; typedef unsigned long long u64; typedef long long s64;
#define CHECK(c) do { if (!(c)) { printf("%s line %d: %s\n", what, __LINE__, #c); exit(1); } } while (0)
static const char *what = "";
@DEFINES@
#define ODJI_MAGIC 0x494a444fu
#define IFACE_BULK10 10u
#define FM_FLG_LSCMA_SHIFT 24
struct odji_req { u32 magic, cmd, a0, a1, a2, a3; };
struct odji_rsp { u32 magic, cmd, status, len, r0, r1; };
static int g_pipe_epoch = 1, g_usb_2k_framing;
static u32 g_usb_halt_clears;
static void err_str(const char *s) { (void)s; }

/* ---- usbfs with one endpoint in and one out ---- */
#define FD 7
enum { MAXU = 64 };
static struct usbdevfs_urb *live[MAXU], *done[MAXU];     /* the kernel's; finished */
static int n_live, n_done, is_open, released;
static u64 clock_us;
static u32 dev_pos;                /* bytes the device has sent */
static int swap, out_after, in_done, eintr, eagain_row, syscalls, in_urbs, out_urbs, bulk_in, naps, polls, biggest_bulk;
static int fail_at, fail_status, lose_at, gone, refuse_at, zero_always, short_at;
static struct usbdevfs_urb *lost;
static int halted, bulk_fail_at, bulk_status, bulk_empty;   /* a stall stays, also over a close, until CLEAR_HALT */
static u8 pat(u32 at) { return (u8)(at * 37u + (at >> 8) * 11u + (at >> 16) + 0x5au); }
static u32 serve(u8 *to, u32 n) { for (u32 i = 0; i < n; i++) to[i] = pat(dev_pos++); return n; }

static void take(struct usbdevfs_urb **q, int *n, int at) { memmove(q + at, q + at + 1, (size_t)(--*n - at) * sizeof *q); }
static void finish(struct usbdevfs_urb *u, int status, u32 n) { u->status = status; u->actual_length = (s32)n; done[n_done++] = u; }
static int complete_one(void)      /* the oldest transfer of the endpoint in, or the queued request */
{
    for (int i = 0; i < n_live; i++) if (live[i]->endpoint == EP_OUT && in_done >= out_after) {
        struct usbdevfs_urb *u = live[i]; take(live, &n_live, i); finish(u, 0, (u32)u->buffer_length); return 1;
    }
    for (int i = 0; i < n_live; i++) if (live[i]->endpoint == EP_IN) {
        struct usbdevfs_urb *u = live[i];
        in_done++;
        if (in_done == lose_at) { lost = u; take(live, &n_live, i); return 1; }
        take(live, &n_live, i);
        if (in_done == fail_at) { halted |= fail_status == -32; finish(u, fail_status, 0); }
        else if (halted) finish(u, -32, 0);
        else if (zero_always) finish(u, 0, 0);
        else finish(u, 0, serve(u->buffer, in_done == short_at ? (u32)u->buffer_length / 2048u * 1024u : (u32)u->buffer_length));
        return 1;
    }
    return 0;
}
static int reads_up(void)
{
    int n = 0;
    for (int i = 0; i < n_live; i++) n += live[i]->endpoint == EP_IN;
    for (int i = 0; i < n_done; i++) n += done[i]->endpoint == EP_IN;
    return n;
}
static s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    (void)a3; (void)a4; (void)a5;
    syscalls++;
    if (nr == SYS_nanosleep) {
        const struct timespec *t = (struct timespec *)(size_t)a0;
        CHECK(t->tv_sec || t->tv_nsec >= 10000);
        clock_us += (u64)t->tv_sec * 1000000u + (u64)t->tv_nsec / 1000u; naps++; eagain_row = 0; return 0;
    }
    if (nr == SYS_ppoll) {
        struct pollfd *p = (struct pollfd *)(size_t)a0;
        const struct timespec *t = (struct timespec *)(size_t)a2;
        CHECK(p->fd == FD && a1 == 1 && a4 == 8 && t && (t->tv_sec || t->tv_nsec));
        polls++; p->revents = 0;
        if (gone) { p->revents = POLLERR | POLLHUP; return 1; }    /* at once, every time */
        eagain_row = 0;
        if (eintr && polls % 3 == 0) { clock_us += 10; return -4; }
        if (complete_one()) {
            if (swap && complete_one() && n_done > 1) {
                struct usbdevfs_urb *u = done[n_done - 1]; done[n_done - 1] = done[n_done - 2]; done[n_done - 2] = u;
            }
        }
        if (n_done) { clock_us += 270; p->revents = polls % 2 ? POLLOUT : POLLOUT | 0x100; return 1; }   /* 0x100: POLLWRNORM */
        clock_us += (u64)t->tv_sec * 1000000u + (u64)t->tv_nsec / 1000u;
        return 0;
    }
    CHECK(is_open && a0 == FD);
    if (nr == SYS_close) {
        CHECK(released);
        n_live = n_done = 0; lost = NULL; is_open = 0; return 0;
    }
    CHECK(nr == SYS_ioctl);
    void *arg = (void *)(size_t)a2;
    if (a1 == USBDEVFS_RELEASEINTERFACE) { released = 1; return 0; }
    if (a1 == USBDEVFS_CLEAR_HALT) { CHECK(*(u32 *)arg == EP_IN && !lost && reads_up() == 0); halted = 0; return 0; }
    if (a1 == USBDEVFS_SUBMITURB) {
        struct usbdevfs_urb *u = arg;
        if (gone) return -19;
        for (int i = 0; i < n_live; i++) CHECK(live[i] != u && live[i]->buffer != u->buffer);
        for (int i = 0; i < n_done; i++) CHECK(done[i] != u && done[i]->buffer != u->buffer);
        CHECK(!lost || (lost != u && lost->buffer != u->buffer));
        if (u->endpoint == EP_OUT) out_urbs++;
        else {
            if (++in_urbs == refuse_at) return -12;
            CHECK(u->endpoint == EP_IN && u->buffer_length > 0 && u->buffer_length % 1024 == 0);
        }
        CHECK(n_live < MAXU); live[n_live++] = u; return 0;
    }
    if (a1 == USBDEVFS_REAPURBNDELAY || a1 == USBDEVFS_REAPURB) {
        if (a1 == USBDEVFS_REAPURB && !n_done) { if (!n_live) CHECK(!"would wait for ever"); complete_one(); }
        if (n_done) {
            *(struct usbdevfs_urb **)arg = done[0]; take(done, &n_done, 0); eagain_row = 0; return 0;
        }
        if (gone) return -19;
        CHECK(++eagain_row < 3);     /* asked again and again without a wait: a FIFO thread would hold the core */
        return -11;
    }
    if (a1 == USBDEVFS_DISCARDURB) {
        for (int i = 0; i < n_live; i++) if (live[i] == arg) { take(live, &n_live, i); finish(arg, -2, 0); return 0; }
        return -22;
    }
    CHECK(a1 == USBDEVFS_BULK);
    struct usbdevfs_bulktransfer *b = arg;
    if (gone) return -19;
    for (int i = 0; i < n_live; i++) CHECK(b->ep != live[i]->endpoint);   /* two readers on one endpoint */
    clock_us += 1000;
    if (b->ep == EP_OUT) return b->len;
    bulk_in++;
    if (bulk_in == bulk_fail_at) { halted |= bulk_status == -32; return bulk_status; }
    if (halted) return -32;
    if (bulk_empty) return 0;
    if ((int)b->len > biggest_bulk) biggest_bulk = (int)b->len;
    return serve(b->data, b->len);
}
static u64 now_us(void) { return clock_us; }

/* ---- the ring ---- */
static u32 ring_at, ring_n;
static void bb_stream_push(const u8 *s, u32 n) { for (u32 i = 0; i < n; i++) CHECK(s[i] == pat(ring_at + i)); ring_at += n; ring_n += n; }
@CODE@

static const struct odji_req NEXT = { ODJI_MAGIC, 16, 1, 2, 3, 4 };
static void start(const char *name, int async, u32 chunk, u32 depth)
{
    what = name;
    if (is_open) { close_sparrow2_bulk10(FD); CHECK(!is_open); }
    memset(&g_usb_async_stats, 0, sizeof g_usb_async_stats);
    usb_async_config_init(&g_usb_async_cfg);
    g_usb_async_cfg.enabled = (u32)async; g_usb_async_cfg.chunk = chunk; g_usb_async_cfg.depth = depth;
    g_usb_async_off = g_usb_2k_framing = 0;
    is_open = 1; released = 0; g_spec_disabled = 0; g_spec_miss_us = 0; g_spec_pending = g_spec_urb_live = 0;
    dev_pos = ring_at = ring_n = 0; eagain_row = 0;
    swap = eintr = gone = zero_always = fail_at = lose_at = refuse_at = short_at = halted = bulk_fail_at = bulk_empty = 0; out_after = 1000000;
    in_done = syscalls = in_urbs = out_urbs = bulk_in = naps = polls = biggest_bulk = 0;
    clock_us = 1000000;
}
static int epoch(u32 n, const struct odji_req *next) { ring_n = 0; return bulk_read_stream_to_ring(FD, n, 3000, next); }
/* The next epoch's header on the synchronous path: the request must have left, and its URB must be accounted for. */
static void take_request(void) { spec_reap_out(FD); CHECK(!g_spec_urb_live); g_spec_pending = 0; }

#define EPOCH 212992u              /* 26 x 8 KiB: PAL at 10 MHz */
static void sync_again(void)       /* the main loop closes and opens the handle after a failed read */
{
    close_sparrow2_bulk10(FD);
    CHECK(!is_open && released && !usb_async_poisoned() && !g_spec_urb_live && !g_spec_pending);
    is_open = 1; released = 0; gone = 0; fail_at = lose_at = zero_always = bulk_fail_at = bulk_empty = 0;
    u8 pong[16];
    CHECK(bulk_read_exact(FD, pong, sizeof pong, 100) == 0);      /* the hook is asked first, and that read clears nothing */
    dev_pos = ring_at = 0; in_urbs = 0;
    CHECK(epoch(EPOCH, NULL) == 0 && ring_n == EPOCH && in_urbs == 0);
    CHECK(g_usb_async_off == 1);
}

int main(void)
{
    /* 1. without the option: the reads of the receiver as it was, and nothing else */
    start("default", 0, 8192, 8);
    CHECK(epoch(EPOCH, &NEXT) == 0 && ring_n == EPOCH);
    CHECK(in_urbs == 0 && polls == 0 && naps == 0 && g_usb_async_stats.calls == 0);
    CHECK(bulk_in == 1 + (int)((EPOCH - 65536u + 16383u) / 16384u) && biggest_bulk == 65536 && out_urbs == 1);
    take_request();

    /* 2. chunk and depth, completions out of order, signals, and the queued request finishing at any point */
    static const u32 chunks[] = { 1024, 8192, 16384, 65536 }, depths[] = { 1, 2, 8, 32 };
    for (int c = 0; c < 4; c++) for (int d = 0; d < 4; d++) for (int at = 0; at < 30; at++) {
        start("async", 1, chunks[c], depths[d]);
        swap = at & 1; eintr = at & 2; short_at = at % 5 == 4 ? at : 0;
        for (int e = 0; e < 3; e++) {
            out_after = in_done + at;
            CHECK(epoch(EPOCH, &NEXT) == 0 && ring_n == EPOCH && dev_pos == ring_at);
            CHECK(out_urbs == e + 1 && bulk_in == 0 && reads_up() == 0);
            take_request();
            CHECK(n_live == 0 && n_done == 0 && naps == 0);
        }
        CHECK(g_usb_async_stats.bytes == 3u * EPOCH && g_usb_async_stats.errors == 0 && g_usb_async_stats.fallbacks == 0);
    }

    /* 3. a transfer fails: the bytes before it and none after it, then the synchronous reads for good */
    static const int codes[] = { -71, -32, -75, -84, -104 };
    for (int k = 1; k <= 26; k++) for (int s = 0; s < 5; s++) for (int out = 0; out < 2; out++) {
        start("failed transfer", 1, 8192, 8);
        fail_at = k; fail_status = codes[s]; swap = k & 1; out_after = out ? 20 : 1000000;
        CHECK(epoch(EPOCH, &NEXT) == -1 && ring_n <= (u32)(k - 1) * 8192u);
        CHECK(g_stream_err_site == 18 && g_stream_err_rc == codes[s] && g_stream_err_got == ring_n && g_usb_async_off == 1);
        CHECK(!usb_async_poisoned() && reads_up() == 0 && g_spec_disabled);
        sync_again();
    }

    /* 4. the cable is pulled: ends at once, without holding the core */
    start("pulled", 1, 8192, 8);
    CHECK(epoch(EPOCH, NULL) == 0);
    gone = 1;
    CHECK(epoch(EPOCH, NULL) == -1 && syscalls < 400);
    sync_again();
    start("pulled while it waits", 1, 8192, 8);
    g_ua_fd = FD; gone = 1; naps = 0;
    for (int i = 0; i < 5; i++) ua_wait(50);
    CHECK(naps == 5);

    /* 5. a transfer never comes back: nothing is started until the handle is closed */
    for (int k = 1; k <= 20; k += 3) {
        start("lost transfer", 1, 8192, 8);
        lose_at = k; out_after = 5;
        const u64 t0 = clock_us;
        CHECK(epoch(EPOCH, &NEXT) == -1 && usb_async_poisoned() && ring_n <= (u32)(k - 1) * 8192u);
        CHECK(clock_us - t0 < 7000000u && g_stream_err_site == 18);
        u8 b[64];
        const int before = syscalls;
        CHECK(bulk_xfer(FD, EP_IN, b, 64, 100) == -16 && bulk_xfer(FD, EP_OUT, b, 24, 100) == -16);
        CHECK(epoch(EPOCH, &NEXT) == -1 && g_stream_err_rc == -16);
        g_usb_2k_framing = 1;
        CHECK(epoch(EPOCH, &NEXT) == -1);      /* the 2 KiB path starts without a bulk_xfer */
        g_usb_2k_framing = 0; g_spec_disabled = 0;
        const int pending = g_spec_pending; g_spec_pending = 0; const int up = g_spec_urb_live; g_spec_urb_live = 0;
        spec_submit(FD, &NEXT);
        CHECK(!g_spec_urb_live && syscalls == before);
        g_spec_pending = pending; g_spec_urb_live = up;
        CHECK(lost);
        sync_again();
    }

    /* 6. the kernel refuses a transfer: the rest synchronously, in the sizes of the synchronous path */
    for (int k = 1; k <= 26; k++) {
        start("refused submit", 1, 8192, 8);
        refuse_at = k; swap = k & 1;
        CHECK(epoch(EPOCH, &NEXT) == 0 && ring_n == EPOCH && dev_pos == EPOCH);
        CHECK(bulk_in > 0 && biggest_bulk <= 16384 && g_usb_async_stats.fallbacks == 1 && !g_usb_async_off);
        take_request();
    }

    /* the same, and then the synchronous rest fails too, or only gets empty packets: given up after a few reads */
    static const int rest[] = { -32, -71, -19, 0 };
    for (int k = 0; k < 4; k++) for (int out = 0; out < 2; out++) {
        start("refused, then failed", 1, 8192, 8);
        refuse_at = 10; bulk_status = rest[k]; out_after = out ? 3 : 1000000;
        if (rest[k]) bulk_fail_at = 2; else bulk_empty = 1;
        CHECK(epoch(EPOCH, &NEXT) == -1 && g_stream_err_site == 18 && g_usb_async_off == 1 && bulk_in < 20 && ring_n == dev_pos);
        sync_again();
    }

    /* 7. zero-length packets for ever */
    start("empty transfers", 1, 8192, 8);
    zero_always = 1;
    CHECK(epoch(EPOCH, NULL) == -1 && ring_n == 0 && g_stream_err_rc == -9 && !usb_async_poisoned() && in_done < 1100);
    sync_again();

    /* 8. epochs that are not whole packets, and Goggles 3's 2 KiB framing, keep their path */
    start("odd epoch", 1, 8192, 8);
    CHECK(epoch(EPOCH + 32u, NULL) == 0 && ring_n == EPOCH + 32u && in_urbs == 0);
    CHECK(epoch(8192u, NULL) == 0 && in_urbs == 0 && g_usb_async_stats.calls == 0);

    start("end", 0, 8192, 8);
    puts("usb async wiring ok");
    return 0;
}
"""


def _source() -> str:
    defines = "".join(m[0] + "\n" for m in re.finditer(
        r"^#define (?:SYS_(?:read|write|ppoll|ioctl|close|nanosleep)|USBDEVFS_\w+|EP_IN|EP_OUT|POLL\w+)\b.*", DAEMON, re.M))
    for name in ("struct usbdevfs_bulktransfer {", "struct usbdevfs_urb {", "struct timespec {", "struct pollfd {"):
        defines += _between(name, "};") + "};\n"
    calls = "".join(re.search(rf"^static s64 {n}\(.*\n", DAEMON, re.M)[0] for n in ("sys_close", "sys_ioctl", "sys_reap_urb"))
    mset = re.search(r"^static void mset\(.*\n", DAEMON, re.M)[0]
    code = (calls + mset + '#include "n3_usb_async.h"\n'
            + _between("static struct usbdevfs_urb g_spec_urb;", "static int s2_cmd(")
            + _between("static void spec_retry_check(", "#ifdef N3_FAST_GAIN_BENCH\n/* Only bench builds")
            + _body("spec_discard"))
    return HARNESS.replace("@DEFINES@", defines).replace("@CODE@", code)


def _run(tmp_path: Path, code: str, *sources: Path) -> str:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    source, exe = tmp_path / "t.c", tmp_path / "t.exe"
    source.write_text(code, encoding="utf-8")
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-pointer-to-int-cast", "-I", str(SDR),
                    *os.environ.get("N3_TEST_CFLAGS", "").split(), str(source), *map(str, sources), "-o", str(exe)], check=True, timeout=120)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
    return run.stdout


def test_receiver_with_a_failing_usb(tmp_path: Path) -> None:
    assert "usb async wiring ok" in _run(tmp_path, _source(), SDR / "usb_async.c", SDR / "usb_bulk.c")


TEMPERATURE = r"""
#include <stdio.h>
#include <string.h>
#include "soc_temp.h"
typedef int s32;
static const char *omc[6], *zone;      /* start, temp0 to temp4; NULL: the file cannot be read */
static int read_sys_str(const char *path, char *buf, size_t max)
{
    static const char dir[] = "/sys/bus/platform/drivers/omc-v1/f8046000.omc/";
    const char *text = NULL;
    if (!strcmp(path, "/sys/class/thermal/thermal_zone0/temp")) text = zone;
    else if (!strncmp(path, dir, sizeof dir - 1)) {
        const char *name = path + sizeof dir - 1;
        text = !strcmp(name, "start") ? omc[0] : !strncmp(name, "temp", 4) && name[4] < '5' && !name[5] ? omc[name[4] - '0' + 1] : NULL;
    }
    if (!text || !*text || strlen(text) >= max) return -1;
    strcpy(buf, text);
    return 0;
}
@CODE@
static void say(const char *s, const char *a, const char *b, const char *c, const char *d, const char *e, const char *z)
{
    s32 t = 777;
    omc[0] = s; omc[1] = a; omc[2] = b; omc[3] = c; omc[4] = d; omc[5] = e; zone = z;
    const int ok = read_soc_temp_c(&t);
    if (ok) printf("%d ", t); else printf("%s ", t == 777 ? "none" : "changed");
}
int main(void)
{
    say("2\n", "66000\n", "64000\n", "64000\n", "64000\n", "63000\n", "42000\n");   /* an N3 */
    say("2\n", "125000\n", "N/A\n", "64000\n", "", "-60000\n", "42000\n");          /* some sensors only */
    say("2\n", "", "N/A", "200000", NULL, "4 2", "42000\n");                          /* none of them */
    say("0\n", "66000\n", "64000\n", "64000\n", "64000\n", "63000\n", "42000\n");   /* stopped */
    say("junk\n", "66000\n", "64000\n", "64000\n", "64000\n", "63000\n", "42000\n");
    say(NULL, "66000\n", "64000\n", "64000\n", "64000\n", "63000\n", "51234\n");     /* another kernel */
    say(NULL, NULL, NULL, NULL, NULL, NULL, "0\n");
    say(NULL, NULL, NULL, NULL, NULL, NULL, "N/A\n");
    say(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    return 0;
}
"""


def test_no_temperature_is_invented(tmp_path: Path) -> None:
    out = _run(tmp_path, TEMPERATURE.replace("@CODE@", _body("read_soc_temp_c")))
    assert out.split() == ["64", "94", "none", "none", "none", "51", "0", "none", "none"]


OPTIONS = r"""
#include <stdio.h>
#include <string.h>
#include "n3_usb_async.h"
#define ANALG3N_VERSION "0"
typedef unsigned int u32; typedef int s32;
static struct usb_async_config g_usb_async_cfg;
static int g_invert_fm, g_aspect_16_9;
static void out_str(const char *s) { (void)s; }
static void err_str(const char *s) { fputs(s, stderr); }
static int streq(const char *a, const char *b) { return !strcmp(a, b); }
static int starts_with(const char *a, const char *b) { return !strncmp(a, b, strlen(b)); }
static s32 parse_dec(const char *s) { return s[0] - '0'; }
int main(int argc, char **argv)
{
@CODE@
    printf("starts %u %u %u scan=%d all=%d resumed=%d wide=%d ppm=%s\n", g_usb_async_cfg.enabled, g_usb_async_cfg.chunk, g_usb_async_cfg.depth,
           mode_scan_once, scan_all, resumed, g_aspect_16_9, ppm_out ? ppm_out : "-");
    return 0;
}
"""


def test_the_options_of_the_receiver(tmp_path: Path) -> None:
    """c_main's own loop over the arguments: a --usb-async option is understood or refused, wherever it stands."""
    main = _body("c_main")
    code = main[main.index("    int mode_scan_once = 0;"):main.index('    out_str("[sdr] AnalG3N v"')]
    exe = tmp_path / "t.exe"
    _run(tmp_path, OPTIONS.replace("@CODE@", code), SDR / "usb_async.c", SDR / "usb_bulk.c")

    def start(*args: str) -> tuple[int, str]:
        run = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=30)
        assert (run.returncode == 2) == run.stderr.startswith("ERROR: "), (args, run.stderr)
        return run.returncode, run.stdout.strip()

    off = "starts 0 8192 8 scan=0 all=0 resumed=0 wide=0 ppm=-"
    assert start() == start("--daemon") == start("--what-is-this") == (0, off)
    assert start("--resume") == (0, off.replace("resumed=0", "resumed=1"))
    assert start("--resume", "--usb-async", "--aspect", "16:9") == (0, "starts 1 8192 8 scan=0 all=0 resumed=1 wide=1 ppm=-")
    assert start("--usb-async-depth", "4", "--scan-once", "all", "--usb-async", "--usb-async-chunk", "16384", "--ppm", "f") == (
        0, "starts 1 16384 4 scan=1 all=1 resumed=0 wide=0 ppm=f")
    assert start("--scan-once", "--usb-async") == (0, "starts 1 8192 8 scan=1 all=0 resumed=0 wide=0 ppm=-")
    assert start("--help") == start("--version") == start("--help", "--usb-async") == (0, "")
    for wrong in (["--usb-async-chunk=16384"], ["--usb-async=1"], ["--usb-async-chunks", "16384"], ["--usb-async-chunk"], ["--usb-async-depth", "33"]):
        for before in ([], ["--usb-async"], ["--resume"], ["--help"], ["--version"], ["--scan-once"]):
            assert start(*before, *wrong)[0] == 2, (before, wrong)
    for takes_a_value in ("--aspect", "--invert", "--ppm"):
        assert start(takes_a_value, "--usb-async")[0] == 2
        assert start(takes_a_value, "--usb-async-chunk", "8192", "--usb-async")[0] == 2


def test_wiring() -> None:
    main = _body("c_main")
    # the options end the program before it touches the radio, and before any other option is looked at
    assert main.index("n3_ua_options(argc, argv,") < main.index("for (int i = 1; i < argc; i++)") < main.index("if (ua_left)")
    assert main.index("if (ua_left)") < main.index("ensure_analog_rf(") < main.index("probe_hook_live(&fd)")
    assert "usb_async_config_init(&g_usb_async_cfg);" in main and "g_usb_async_cfg.enabled = " not in DAEMON
    # on the goggles only the launcher turns it on, in the one function that looks for the file exp_usb_async first
    # (its behaviour: test_usb_async_flag.py)
    for script in ANALOG.glob("*.sh"):
        text = script.read_text(encoding="utf-8")
        if script.name == "n3_analog_launcher.sh":
            at = text.index("\nusb_async_args() {\n")
            args = text[at:text.index("\n}\n", at)]
            assert args.index('ua_file="$RUN_DIR/exp_usb_async"') < args.index("return 0") < args.index("--usb-async")
            code = "\n".join(line for line in text.replace(args, "").splitlines() if not line.lstrip().startswith("#"))
            assert code.count("usb_async_args") == 1
            text = code
        assert "usb-async" not in text, script.name
    # every close of the handle goes through the function that ends the poisoned state, after the close
    close = _body("close_sparrow2_bulk10")
    assert close.index("sys_close(fd);") < close.index("usb_async_reset();")
    assert DAEMON.count("usb_async_reset();") == 1
    # only the live stream uses it
    assert DAEMON.count("usb_async_stream(") == 1 and "usb_async_stream(" in _body("ua_read_stream")
    assert DAEMON.count("ua_read_stream(") == 2 and "ua_read_stream(" in _body("bulk_read_stream_to_ring")


def test_the_userspace_build_and_the_licence_list_name_the_files() -> None:
    build = (ANALOG / "build_userspace.ps1").read_text(encoding="utf-8")
    assert '"$d/sdr/usb_async.c" "$d/sdr/usb_bulk.c"' in build
