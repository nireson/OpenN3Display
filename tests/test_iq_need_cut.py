# SPDX-License-Identifier: GPL-3.0-or-later
"""The I/Q thread publishes the sample the decoder waits for before it demodulates the rest of a USB read
(s2_sdr_daemon_n3.c: iq_cut_at_need). Compiled verbatim with the real ring, wait and futex code on host threads: random
read sizes and pauses, a decoder that starts to wait at any moment, NTSC and PAL strip ends. No wait may time out, the
bytes must not change, and once USB goes quiet every sample must be in the ring without a flush. Offline only."""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8").replace("\r\n", "\n")


def _between(start: str, end: str) -> str:
    a = DAEMON.index(start)
    return DAEMON[a:DAEMON.index(end, a)]


HARNESS = r'''
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/syscall.h>
#include <linux/futex.h>
#endif
typedef unsigned char u8; typedef signed char s8; typedef unsigned int u32; typedef unsigned long long u64;
typedef long long s64; typedef int s32;
#include "n3_iq_demod.h"
#include "n3_rt_budget.h"
#define BB_RING_SZ 1048576u
#define BB_RING_MASK (BB_RING_SZ - 1u)
static u8 g_bb_ring[BB_RING_SZ] __attribute__((aligned(64)));
static volatile u64 g_bb_wr, g_bb_wake_target = ~0ULL;
static volatile u32 g_bb_wake_seq, g_bb_epoch;
static volatile int g_bb_active = 1, g_bb_pause_req;
static volatile u32 g_gapfill = 1u, g_fill_byte;
static u8 *g_dump_buf; static u64 g_dump_len, g_dump_cap, g_dump_wr0;
static void out_str(const char *s) { (void)s; }
#ifdef _WIN32                          /* the same calls of Windows: wait while *a == e, wake, a clock in us */
static void futex_wait(volatile u32 *a, u32 e) { WaitOnAddress(a, &e, 4, INFINITE); }
static void futex_wait_us(volatile u32 *a, u32 e, u64 us) { WaitOnAddress(a, &e, 4, (DWORD)(us / 1000u + 1u)); }
static void futex_wake(volatile u32 *a, u32 n) { (void)n; WakeByAddressAll((void *)a); }
static u64 now_us(void) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (u64)((double)t.QuadPart * 1e6 / (double)f.QuadPart); }
static void nap(u32 us) { const u64 end = now_us() + us; while (us && now_us() < end) SwitchToThread(); }   /* Sleep is too coarse */
#else
static void futex_wait(volatile u32 *a, u32 e) { syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, e, NULL, NULL, 0); }
static void futex_wait_us(volatile u32 *a, u32 e, u64 us)
{ struct timespec t = { (time_t)(us / 1000000u), (long)(us % 1000000u) * 1000 }; syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, e, &t, NULL, 0); }
static void futex_wake(volatile u32 *a, u32 n) { syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0); }
static u64 now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000u + (u64)t.tv_nsec / 1000u; }
static void nap(u32 us) { struct timespec t = { 0, (long)us * 1000 }; if (us) nanosleep(&t, NULL); }
#endif
#define sc6(...) ((void)0)
#undef SYS_setpriority
#define SYS_setpriority 0
static void set_cpu_affinity(u64 m) { (void)m; }
static void set_rt_fifo(int p) { (void)p; }
static u64 thread_cpu_us(void) { return 0; }
static void rt_check(n3_rt_budget *b, int p) { (void)b; (void)p; }
@RING@
@STAGE@
@SPSC@
@WAIT@
#define N 6000000u                     /* samples: 0.39 s of 15.36 MSPS */
static u8 iq[2u * N], *ref;
static u32 rnd(u32 *r) { *r ^= *r << 13; *r ^= *r >> 17; *r ^= *r << 5; return *r; }
static int any_size, marks; static u32 seed;
static volatile int usb_done;
static volatile u32 checked;          /* the decoder is done with the samples before this one */
static int stall_ms;                   /* the decoder's thread gets no processor for this long, once */
static void *iq_thread(void *p) { (void)p; iq_demod_main(); return NULL; }
static void *usb_thread(void *p)       /* the slots of the AP hook: 2, 6, 8, 14, 16 KiB; or any size, odd ones too */
{
    (void)p;
    static const u32 sz[5] = { 2048u, 6144u, 8192u, 14336u, 16384u };
    u32 r = seed, off = 0u;
    while (off < 2u * N) {
        u32 len = any_size ? rnd(&r) % 16384u + 1u : sz[rnd(&r) % 5u];
        if (len > 2u * N - off) len = 2u * N - off;
        while (off / 2u > checked + 131072u) nap(50);   /* a third of a field over the longest wait: never a ring ahead on a busy PC */
        for (u32 t = 0u; g_iq_wr - __atomic_load_n(&g_iq_rd, __ATOMIC_ACQUIRE) > 500000u || g_bb_wr + 700000u < off / 2u; t++) {
            if (t > 20000u) { puts("0 1 0 0 1 0 0"); fflush(stdout); _exit(0); }   /* the thread is stuck */
            nap(50);
        }
        bb_stream_push(iq + off, len);
        off += len;
        if (rnd(&r) % 3u == 0u) nap(rnd(&r) % 300u);
    }
    usb_done = 1;
    return NULL;
}
int main(int argc, char **argv)
{
    const int pal = atoi(argv[1]); any_size = atoi(argv[2]); marks = atoi(argv[3]); seed = (u32)atoi(argv[4]) * 2654435u + 1u;
    const int dc = atoi(argv[5]);          /* the detector with DC tracking: looks ahead, holds samples back (QUAD) */
    if (argc > 6) stall_ms = atoi(argv[6]);
    u32 r = seed ^ 0x5a5a5a5au;
    n3_iq_demod_init(&g_iq_dem);
    n3_iqdc_init(&g_iq_dcs);
    g_iq_dc_run = dc;
    g_iq_dem.use_click = !any_size && !marks;   /* its windows follow the reads; exact for whole USB packets only */
    for (u32 k = 0; k < N; k++) {
        int i = (int)(50.0 * __builtin_cos(0.3 * k)) + (int)(rnd(&r) % 60u) - 30, q = (int)(50.0 * __builtin_sin(0.3 * k)) + (int)(rnd(&r) % 60u) - 30;
        iq[2 * k] = (u8)(s8)i; iq[2 * k + 1] = (u8)(s8)q;
    }
    for (int h = 0; h < marks; h++) {
        u32 a = rnd(&r) % (N - 9000u), n = h & 1 ? rnd(&r) % 60u + 1u : rnd(&r) % 8000u + 40u;
        for (u32 k = a; k < a + n; k++) { iq[2 * k] = 0x7f; iq[2 * k + 1] = 0x80; }
    }
    iq[2 * N - 1] = 1;                 /* not a marker: nothing is left in g_iq_hold at the end */
    ref = malloc(N);
    g_stream_iq = 1; g_iq_thread_ok = 0; g_iq_restart = 1;
    for (u32 o = 0; o < 2u * N; o += 16384u) {
        const u32 n = 2u * N - o < 16384u ? 2u * N - o : 16384u, w = (u32)g_bb_wr;
        bb_stream_push(iq + o, n);
        for (u32 k = w; k < (u32)g_bb_wr; k++) ref[k] = g_bb_ring[k & BB_RING_MASK];
    }
    for (u32 w = (u32)g_bb_wr, end = (iq_tail_out(), (u32)g_bb_wr); w < end; w++) ref[w] = g_bb_ring[w & BB_RING_MASK];
    if (g_bb_wr + 32u < N) return 2;
    g_bb_wr = 0; g_bb_hole_n = 0; g_bb_hole_open = 0; g_iq_restart = 1; memset(g_bb_ring, 0, sizeof g_bb_ring);
    pthread_t a, b;
    g_iq_thread_ok = 1;
    if (pthread_create(&a, NULL, iq_thread, NULL) || pthread_create(&b, NULL, usb_thread, NULL)) return 1;
    const double line = pal ? 983.04 : 976.195; const u32 strip = pal ? 72u : 64u, last = pal ? 72u : 48u, blank = pal ? 24u : 22u;
    const double field = pal ? 312.5 * line : 262.5 * line;
    u32 waits = 0, late = 0, bad = 0, over = 0;
    for (int t = 0; t < stall_ms; t++) nap(1000);
    for (u32 f = 0; ; f++) {
        u64 need = 0;
        for (u32 s = 0; s < 4u; s++) {
            need = (u64)(field * f + line * (blank + strip * s + (s == 3u ? last : strip)) + 17.0);
            if (need + (dc ? N3_DC_HOLD_MAX : 0u) >= N) break;
            if (rnd(&r) % 2u) nap(rnd(&r) % 1500u);      /* the decoder works: it starts to wait at any moment */
            const int waited = g_bb_wr < need;
            if (bb_wait_for_wr(need, 0u, now_us() + 2000000u) != 1) { late++; break; }
            const u64 w = g_bb_wr;
            waits += (u32)waited; over += waited && w - need < 1024u;
            for (u64 k = checked; k < need; k++) bad += !marks && g_bb_ring[k & BB_RING_MASK] != ref[k];
            checked = (u32)need;
        }
        if (need + (dc ? N3_DC_HOLD_MAX : 0u) >= N || late) break;
    }
    checked = N;
    pthread_join(b, NULL);
    /* no flush: the thread has to finish by itself. Count only then: while it works, a block of 64 samples is for a
     * moment neither held back nor in the ring yet, and a busy PC can stop this thread at just that moment. */
    for (int t = 0; t < 2000 && __atomic_load_n(&g_iq_rd, __ATOMIC_ACQUIRE) != g_iq_wr; t++) nap(1000);
    printf("%u %u %u %u %llu %u %u\n", waits, late, bad, over, (unsigned long long)(N - g_bb_wr - iq_tail_len()), g_iq_drops, g_bb_hole_n);
    fflush(stdout); _exit(0);
}
'''


def _code(daemon_loop=lambda s: s) -> str:
    ring = _between("#define BB_HOLES 32u", "/* FM flag FM_FLG_IQ_OUT")
    stage = _between("#define FM_FLG_IQ_OUT    (1u << 17)", "/* Read one epoch's samples")
    spsc = daemon_loop(_between("#define IQ_SPSC_SZ ", "static int bb_read_epoch("))
    wait = _between("static int bb_wait_for_wr(", "\n}\n") + "\n}\n"
    for k, v in (("@RING@", ring), ("@STAGE@", stage), ("@SPSC@", spsc), ("@WAIT@", wait)):
        assert v and HARNESS.count(k) == 1
    return HARNESS.replace("@RING@", ring).replace("@STAGE@", stage).replace("@SPSC@", spsc).replace("@WAIT@", wait)


def _build(tmp: Path, code: str) -> Path:
    gcc = shutil.which("gcc")
    win = sys.platform == "win32"
    if not gcc or not (win or Path("/usr/include/linux/futex.h").exists()):
        pytest.skip("needs gcc and Linux futexes or Windows")
    src, exe = tmp / "t.c", tmp / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-pthread", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-variable",
                    "-Werror", "-I", ROOT / "sdr", src, "-o", exe, "-lm", *(["-lsynchronization"] if win else [])], check=True, timeout=90)
    return exe


def _run(exe: Path, *a: int) -> list[int]:
    return [int(v) for v in subprocess.run([exe, *map(str, a)], check=True, timeout=90, capture_output=True, text=True).stdout.split()]


@pytest.mark.parametrize("any_size", (0, 1))
@pytest.mark.parametrize("dc", (0, 1))
@pytest.mark.parametrize("pal", (0, 1))
def test_decoder_never_waits_for_a_sample_the_thread_holds(tmp_path: Path, pal: int, dc: int, any_size: int) -> None:
    exe = _build(tmp_path, _code())
    for marks in (0, 12):
        with ThreadPoolExecutor(3) as pool:
            runs = list(pool.map(lambda seed: _run(exe, pal, any_size, marks, seed, dc), (1, 2, 3)))
        for seed, (waits, late, bad, near, left, drops, holes) in enumerate(runs, 1):
            assert (late, bad, left, drops) == (0, 0, 0, 0), (any_size, marks, seed, late, bad, left, drops)
            assert waits >= 8 and near >= waits // 2 and (holes > 0) == (marks > 0)


def test_a_busy_pc_does_not_fail_the_check(tmp_path: Path) -> None:
    """The decoder's thread starts 300 ms late: the writer waits for it instead of filling the ring a second time."""
    waits, late, bad, _near, left, drops, _holes = _run(_build(tmp_path, _code()), 0, 0, 0, 1, 0, 300)
    assert (late, bad, left, drops) == (0, 0, 0, 0) and waits >= 8


def test_the_check_sees_a_chunk_that_is_left_behind(tmp_path: Path) -> None:
    """The same run with a thread that sleeps after a cut until the next USB read must fail."""
    def broken(s: str) -> str:
        a = "            __atomic_store_n(&g_iq_rd, rd, __ATOMIC_RELEASE);\n            continue;\n"
        assert s.count(a) == 1
        return s.replace(a, "            __atomic_store_n(&g_iq_rd, rd, __ATOMIC_RELEASE);\n            if (rd != wr) { "
                         "__atomic_store_n(&g_iq_idle, 1u, __ATOMIC_SEQ_CST); futex_wait(&g_iq_wake, seq); }\n            continue;\n")
    exe = _build(tmp_path, _code(broken))
    assert any(r[1] or r[4] for r in (_run(exe, 0, 0, 0, s, 0) for s in range(1, 9)))


def test_only_a_known_need_cuts_a_chunk() -> None:
    cut = _between("static u32 iq_cut_at_need(u32 n)", "\n}\n")
    assert "if (need == ~0ULL || need <= pos) return n;" in cut and "return cut < n ? (u32)cut : n;" in cut
    assert re.search(r"IQ_FILL_RUN \+ N3_IQ_TILE - 1u\) / N3_IQ_TILE \* N3_IQ_TILE", cut)
    assert DAEMON.count("iq_cut_at_need(") == 2
