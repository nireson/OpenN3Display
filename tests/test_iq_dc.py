# SPDX-License-Identifier: GPL-3.0-or-later
"""FM detector with DC tracking for the coherent QUAD I/Q (sdr/n3_iq_dc.h, on by default, opt-out file no_iq_dc).

The detector itself: sdr/test_n3_iq_dc.c, built twice (plain C, and the NEON path on a plain-C model of the
intrinsics). The stage in the daemon: its I/Q code compiled verbatim, with the detector on and off, must give one
FM byte per sample with the marker runs at the same places, for any USB split, across epochs, ring overflow and
failed reads. Offline only: nothing here says how the picture looks on goggles."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8").replace("\r\n", "\n")
HEADER = (ROOT / "sdr" / "n3_iq_dc.h").read_text(encoding="utf-8").replace("\r\n", "\n")


def _between(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a)]


def _func(sig: str) -> str:
    return _between(DAEMON, sig, "\n}\n")


def _gcc() -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    return gcc


def _build_and_run(tmp_path: Path, name: str, src: Path, *flags: str) -> str:
    exe = tmp_path / f"{name}.exe"
    subprocess.run([_gcc(), "-std=gnu11", "-O2", "-pthread", "-Wall", "-Wextra", "-Wno-unused-function",
                    "-Wno-unused-variable", "-Werror", "-I", ROOT / "sdr", *flags, src, "-o", exe, "-lm"],
                   check=True, timeout=120)
    run = subprocess.run([exe], timeout=120, capture_output=True, text=True)
    assert run.returncode == 0, run.stdout
    return run.stdout


# ---------------------------------------------------------------- the detector

def test_detector_and_neon_gives_the_same_bytes(tmp_path: Path) -> None:
    src = ROOT / "sdr" / "test_n3_iq_dc.c"
    plain = _build_and_run(tmp_path, "plain", src)
    neon = _build_and_run(tmp_path, "neon", src, "-DN3_DC_NEON=1")
    assert "all ok" in plain and "all ok" in neon
    # the raw test in front of the full step fit saves time: without it the bytes are the same on these signals
    fits = _build_and_run(tmp_path, "fits", src, "-DN3_DC_CHI0_OFF")
    assert "all ok" in fits
    digest = [re.search(r"digest ([0-9a-f]{16})", out)[1] for out in (plain, neon, fits)]
    assert digest[0] == digest[1] == digest[2]


def test_header_is_freestanding_and_gates_fp16() -> None:
    assert HEADER.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")
    assert set(re.findall(r"#include <([^>]+)>", HEADER)) == {"stdint.h", "stddef.h", "arm_neon.h", "emmintrin.h"}
    code = re.sub(r"/\*.*?\*/", "", HEADER, flags=re.S)
    assert not re.search(r"(?<!__builtin_)\b(memcpy|memset|memmove|malloc|sqrtf?|fabsf?|floorf?|rintf?|printf)\s*\(", code)
    # every function with FP16 vector arithmetic carries the target attribute; the daemon is built for a plain A53
    tile = code.index("static void n3_dc_tile_neon(")
    assert code.rindex("N3_DC_FP16", 0, tile) > code.rindex("\n#", 0, tile)
    rest = code.replace(code[tile:code.index("\n}\n", tile)], "")
    # so do its inline parts
    rest = re.sub(r"static inline N3_DC_FP16I .*?\n}\n", "", rest, flags=re.S)
    assert not re.search(r"\bv(add|sub|mul|div|fma|fms|abs|max|min)q_f16\(", rest)


# ---------------------------------------------------------------- the stage in the daemon

STAGE = _between(DAEMON, "#define FM_FLG_IQ_OUT    (1u << 17)", "/* Read one epoch's samples")
SPSC = _between(DAEMON, "#define IQ_SPSC_SZ ", "static int bb_read_epoch(")
EPOCH = _func("static int bb_read_epoch(") + "\n}\n"

HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
typedef unsigned char u8; typedef signed char s8; typedef unsigned int u32; typedef unsigned long long u64;
typedef long long s64;
#include "n3_iq_demod.h"
#include "n3_rt_budget.h"
static u8 *g_out; static volatile u32 g_out_n;
static volatile u64 g_bb_wr, g_bb_wake_target = ~0ULL;   /* no decoder waits: iq_cut_at_need cuts nothing */
static void bb_ring_put(const u8 *src, u32 n) { for (u32 k = 0; k < n; k++) g_out[g_out_n++] = src[k]; }
static void out_str(const char *s) { (void)s; }
/* futex stand-ins: a wait returns once the word moved (the real one may also return early) */
static void futex_wait(volatile u32 *a, u32 e) { while (__atomic_load_n(a, __ATOMIC_ACQUIRE) == e) sched_yield(); }
static void futex_wake(volatile u32 *a, u32 n) { (void)a; (void)n; }
#define sc6(...) ((void)0)
#define SYS_setpriority 0
static void set_cpu_affinity(u64 m) { (void)m; }
static void set_rt_fifo(int p) { (void)p; }
static u64 now_us(void) { return 0; }
static u64 thread_cpu_us(void) { return 0; }
static void rt_check(n3_rt_budget *b, int p) { (void)b; (void)p; }
@STAGE@
@SPSC@
static int g_iq_dc, g_iq_lift; static u32 g_rf_bw = 4u, g_bw5_multi;
struct odji_req { u32 cmd; };
static const u8 *g_src; static u32 g_fail_at; static u32 g_split;
static u32 rng = 7u;
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
/* the epoch's bytes in random pieces; g_fail_at: the read fails after that many bytes */
static int bulk_read_stream_to_ring(int fd, u32 total, u32 tmo, const struct odji_req *next)
{
    (void)fd; (void)tmo; (void)next;
    for (u32 off = 0u; off < total; ) {
        if (g_fail_at && off >= g_fail_at) return -1;
        u32 n = g_split ? 1u + rnd() % g_split : total;
        if (n > total - off) n = total - off;
        if (g_fail_at && n > g_fail_at - off) n = g_fail_at - off;
        bb_stream_push(g_src + off, n);
        off += n;
    }
    return 0;
}
@EPOCH@
static void *consumer(void *p) { (void)p; iq_demod_main(); return NULL; }
#define N 120000u
static u8 iq[2u * N], mark[N], ref[2u * N], got[2u * N], one[2u * N];
static void make(void)
{
    double ph = 0.0;
    for (u32 k = 0; k < N; k++) {
        ph += 0.6 * __builtin_sin(k * 0.4) + 0.1;
        iq[2 * k] = (u8)(s8)((int)(50.0 * __builtin_cos(ph) + 8.0) + (int)(rnd() % 3u) - 1);
        iq[2 * k + 1] = (u8)(s8)((int)(50.0 * __builtin_sin(ph) - 6.0) + (int)(rnd() % 3u) - 1);
    }
    /* runs of (+127, -128): 1 .. 31 samples are signal, 32 and more are markers; some close together */
    for (u32 k = 700u; k < N - 3000u; k += 40u + rnd() % 3000u) {
        const u32 len = (rnd() & 1u) ? 1u + rnd() % 40u : 32u + rnd() % 900u;
        for (u32 i = 0; i < len; i++) { iq[2 * (k + i)] = 0x7f; iq[2 * (k + i) + 1] = 0x80; }
        k += len;
    }
    for (u32 k = 0; k < N; ) {
        u32 e = k;
        while (e < N && iq[2 * e] == 0x7f && iq[2 * e + 1] == 0x80) e++;
        if (e - k >= 32u) memset(mark + k, 1, e - k);
        k = e > k ? e : k + 1u;
    }
}
static u32 stream_end(void) { iq_demod_flush(0); iq_tail_out(); g_iq_restart = 1; return g_out_n; }   /* as bb_signal_epoch */
#define FLAGS_IQ FM_FLG_IQ_OUT
@MAIN@
'''

MAIN_TIMELINE = r'''
int main(void)
{
    pthread_t th;
    make();
    n3_iq_demod_init(&g_iq_dem);
    n3_iqdc_init(&g_iq_dcs);
    /* one push, no thread, detector off: the reference timeline */
    g_src = iq; g_iq_dc = 0; g_split = 0u;
    g_out = ref; g_out_n = 0u;
    bb_read_epoch(0, 2u * N, FLAGS_IQ, 0u, NULL);
    const u32 nold = stream_end();
    /* detector on, one push */
    g_iq_dc = 1;
    g_out = one; g_out_n = 0u;
    bb_read_epoch(0, 2u * N, FLAGS_IQ, 0u, NULL);
    const u32 held = iq_tail_len(), before = g_out_n;
    const u32 nnew = stream_end();
    u32 nm = 0u, badm = 0u; u64 sad[3] = { 0, 0, 0 };
    for (u32 k = 0; k < N; k++) {
        if (mark[k]) { nm++; badm += one[k] != ref[k]; }
        else if (k > 1u && k + 1u < N && !mark[k - 1u] && !mark[k + 1u])
            for (u32 s = 0u; s < 3u; s++) sad[s] += (u32)abs((s8)ref[k] - (s8)one[k + s - 1u]);
    }
    /* any split into pushes and epochs, on the I/Q thread */
    if (pthread_create(&th, NULL, consumer, NULL)) return 1;
    g_iq_thread_ok = 1;
    u32 diff = 0u, count = 0u;
    static const u32 splits[6] = { 3u, 700u, 1200u, 8192u, 20000u, 65536u };
    for (int t = 0; t < 6; t++) {
        g_out = got; g_out_n = 0u; g_split = splits[t];
        for (u32 off = 0u; off < 2u * N; ) {
            u32 len = 2u * (1u + rnd() % 30000u);
            if (len > 2u * N - off) len = 2u * N - off;
            g_src = iq + off;
            bb_read_epoch(0, len, FLAGS_IQ, 0u, NULL);
            off += len;
        }
        count += stream_end() == N;
        for (u32 k = 0; k < N; k++) diff += got[k] != one[k];
    }
    printf("%u %u %u %u %u %u %u %d\n", nold, nnew, before + held, nm, badm, count, diff,
           sad[1] < sad[0] / 2u && sad[1] < sad[2] / 2u);
    return 0;
}
'''

MAIN_ROUTES = r'''
/* QUAD, 20 MHz pair, FM from the CP, and failed reads one after the other: every byte in is one or half a byte out */
int main(void)
{
    pthread_t th;
    make();
    n3_iq_demod_init(&g_iq_dem);
    n3_iqdc_init(&g_iq_dcs);
    if (pthread_create(&th, NULL, consumer, NULL)) return 1;
    g_iq_thread_ok = 1; g_iq_dc = 1; g_iq_lift = 1; g_split = 9000u;
    g_out = got; g_out_n = 0u;
    u32 bad = 0u, lift_bad = 0u, pair_dc = 0u, fm_same = 1u, lost = 0u;
    for (int r = 0; r < 40; r++) {
        const u32 a = g_out_n + iq_tail_len();
        g_src = iq + 2u * (rnd() % 1000u);
        const u32 kind = (u32)r % 4u;
        g_rf_bw = kind == 1u ? 5u : 4u;
        if (kind == 2u) {                                    /* FM bytes pass unchanged, right behind the I/Q's last one */
            bb_read_epoch(0, 5000u, 0u, 0u, NULL);
            fm_same &= g_out_n == a + 5000u && !memcmp(got + a, g_src, 5000u);
            g_out_n = 0u;
            continue;
        }
        g_fail_at = kind == 3u ? 4000u : 0u;
        const int rc = bb_read_epoch(0, 12000u, FLAGS_IQ, 0u, NULL);
        g_fail_at = 0u;
        pair_dc += kind == 1u && g_iq_dc_run;
        lift_bad += g_iq_dcs.lift_on != (kind != 1u);        /* exp_iq_lift is there: 10 MHz I/Q only */
        if (kind == 3u) lost += rc != -1 || iq_tail_len() != 0u || g_out_n > a + 2000u || !g_iq_restart;
        else { iq_demod_flush(0); bad += g_out_n + iq_tail_len() != a + 6000u; }
        if (kind == 3u) g_out_n = 0u;
    }
    printf("%u %u %u %u\n", bad + lift_bad, pair_dc, fm_same, lost);
    return 0;
}
'''

MAIN_OFF = r'''
/* detector off: the bytes of n3_iq_demod_block, called as before, and the new state stays untouched */
int main(void)
{
    static n3_iqdc_t was;
    for (u32 k = 0; k < N; k++) { iq[2 * k] = (u8)(rnd() % 100u); iq[2 * k + 1] = (u8)(0u - rnd() % 100u); }
    n3_iq_demod_init(&g_iq_dem);
    n3_iqdc_init(&g_iq_dcs);
    memcpy(&was, &g_iq_dcs, sizeof was);
    g_out = got; g_out_n = 0u; g_src = iq;
    bb_read_epoch(0, 2u * N, FLAGS_IQ, 0u, NULL);
    const u32 n = stream_end();
    static n3_iq_demod_t d;
    n3_iq_demod_init(&d);
    for (u32 k = 0; k < N; k += IQ_FM_TILE)
        n3_iq_demod_block(&d, (const int8_t *)iq + 2u * k, (int8_t *)ref + k, N - k < IQ_FM_TILE ? N - k : IQ_FM_TILE);
    printf("%u %d %d\n", n, memcmp(got, ref, N) == 0, memcmp(&was, &g_iq_dcs, sizeof was) == 0);
    return 0;
}
'''

MAIN_OVERFLOW = r'''
int main(void)
{
    pthread_t th;
    for (u32 k = 0; k < sizeof iq; k++) iq[k] = (u8)(rnd() % 100u);   /* never (+127, -128) */
    n3_iq_demod_init(&g_iq_dem);
    n3_iqdc_init(&g_iq_dcs);
    if (pthread_create(&th, NULL, consumer, NULL)) return 1;
    g_iq_thread_ok = 1; g_stream_iq = 1; g_iq_dc_run = 1; g_iq_restart = 1;
    g_out = got; g_out_n = 0u;
    u32 off = 0u, pushes = 0u;
    while (off < sizeof iq) {
        u32 len = (pushes & 1u) ? 6000u : 2000u;   /* 6000 never fits the 4 KiB test ring */
        if (len > sizeof iq - off) len = sizeof iq - off;
        bb_stream_push(iq + off, len);
        off += len;
        if ((++pushes & 3u) == 0u) iq_demod_flush(0);
    }
    stream_end();
    u32 wrong = 0u;
    for (u32 k = 0; k < g_out_n; k++) {            /* 1000 samples of signal, then 3000 markers */
        const u32 m = k % 4000u;
        if (m > 1000u) wrong += !((got[k] == 0x7f && got[k - 1u] == 0x80) || (got[k] == 0x80 && got[k - 1u] == 0x7f));
    }
    printf("%u %u %u\n", g_out_n, g_iq_drops, wrong);
    return 0;
}
'''


def _stage(tmp_path: Path, main: str, spsc: str = SPSC) -> list[int]:
    code = HARNESS
    for key, text in (("@STAGE@", STAGE), ("@SPSC@", spsc), ("@EPOCH@", EPOCH), ("@MAIN@", main)):
        code = code.replace(key, text)
    src = tmp_path / "stage.c"
    src.write_text(code, encoding="utf-8")
    return [int(v) for v in _build_and_run(tmp_path, "stage", src).split()]


def test_one_byte_per_sample_with_markers_in_place_for_any_split(tmp_path: Path) -> None:
    nold, nnew, counted, marks, bad_marks, full, diff, aligned = _stage(tmp_path, MAIN_TIMELINE)
    assert nold == nnew == counted == 120000
    assert marks > 5000 and bad_marks == 0        # marker runs byte for byte where the old detector puts them
    assert full == 6 and diff == 0                # same bytes however the stream is cut, warm epochs included
    assert aligned == 1                           # same delay as the old detector


@pytest.mark.parametrize("multi", [0, 1])
def test_route_changes_and_failed_reads_lose_nothing(tmp_path: Path, multi: int) -> None:
    main = MAIN_ROUTES.replace("g_iq_dc = 1;", f"g_iq_dc = 1; g_bw5_multi = {multi}u;", 1)
    bad, pair_dc, fm_same, lost = _stage(tmp_path, main)
    assert bad == 0 and lost == 0
    assert pair_dc == (10 if multi else 0)        # on the 20 MHz pair stream only with exp_bw5_mrc / exp_bw5_4r
    assert fm_same == 1


def test_without_the_flag_the_bytes_are_those_of_the_old_detector(tmp_path: Path) -> None:
    n, same, untouched = _stage(tmp_path, MAIN_OFF)
    assert n == 120000 and same == 1 and untouched == 1


def test_overflow_keeps_the_timeline(tmp_path: Path) -> None:
    small = re.sub(r"#define IQ_SPSC_SZ\s+\d+u", "#define IQ_SPSC_SZ     4096u", SPSC, count=1)
    assert small != SPSC
    total, drops, wrong = _stage(tmp_path, MAIN_OVERFLOW, small)
    assert total == 120000 and drops == 30 and wrong == 0


# ---------------------------------------------------------------- wiring

def test_flag_is_read_once_and_needs_fp16() -> None:
    assert '#define PATH_NO_IQ_DC          ODJI_DIR "/no_iq_dc"' in DAEMON
    assert DAEMON.count("path_exists(PATH_NO_IQ_DC)") == 1 and "exp_iq_dc" not in DAEMON
    main = _func("int c_main(int argc, char **argv)")
    assert "g_iq_dc_ok = cpu_has_fp16();\n    g_iq_dc = g_iq_dc_ok && !path_exists(PATH_NO_IQ_DC);" in main
    assert main.index("path_exists(PATH_NO_IQ_DC)") < main.index("spawn_worker_thread(")
    assert re.search(r"^static int g_iq_dc\s+= 0;", DAEMON, re.M)
    assert len(re.findall(r"\bg_iq_dc = ", DAEMON)) == 1
    epoch = _func("static int bb_read_epoch(")
    assert "const int dc = iq && IQ_DC_ACTIVE();" in epoch
    # at 20 MHz with every session that may combine antennas (the weights leave DC steps to it), whatever no_iq_dc says;
    # g_bw5_multi stays 0 on a CPU without FP16
    assert "#define IQ_DC_ACTIVE()  (g_rf_bw == 5u ? g_bw5_multi != 0u : g_iq_dc != 0)" in DAEMON
    assert "g_bw5_multi = !g_iq_dc_ok ? 0u : " in _func("static void pick_startup_bw(void)")
    assert main.index("g_iq_dc_ok = cpu_has_fp16();") < main.index("pick_startup_bw")
    assert len(re.findall(r"\bg_iq_dc_run = ", DAEMON)) == 1 and "g_iq_dc_run = dc;" in epoch


def test_tip_lift_has_its_own_flag_and_is_off_by_default() -> None:
    assert '#define PATH_EXP_IQ_LIFT       ODJI_DIR "/exp_iq_lift"' in DAEMON
    main = _func("int c_main(int argc, char **argv)")
    line = "g_iq_lift = g_iq_dc && path_exists(PATH_EXP_IQ_LIFT);"
    assert main.index("n3_iqdc_init(&g_iq_dcs);") < main.index(line) < main.index("spawn_worker_thread(")
    # set where the I/Q thread is idle, and never at 20 MHz: the filter that weakens the tips is that of 10 MHz
    epoch = _func("static int bb_read_epoch(")
    assert "const u8 lift = dc && g_iq_lift && g_rf_bw == 4u;" in epoch and "|| lift != g_iq_dcs.lift_on) {" in epoch
    assert epoch.index("iq_tail_out();") < epoch.index("g_iq_dcs.lift_on = lift;")
    assert DAEMON.count("lift_on = ") == 1 and "st->lift_on = 0u;" in HEADER.split("n3_iqdc_init(n3_iqdc_t *st)")[1][:80]


def test_tail_goes_out_wherever_the_stream_ends() -> None:
    # behind the flush, so the I/Q thread is idle when the USB thread touches the detector
    for sig in ("static void bb_signal_epoch(int reset_demod)", "static void bb_pause_worker(void)"):
        body = _func(sig)
        assert body.index("iq_demod_flush(0);") < body.index("iq_tail_out();") < body.index("__atomic_store_n(&g_bb_pause_req"
                                                                                            if "pause" in sig else "g_iq_restart = 1;")
    epoch = _func("static int bb_read_epoch(")
    assert epoch.index("iq_demod_flush(0);") < epoch.index("iq_tail_out();") < epoch.index("g_iq_dc_run = dc;")
    assert epoch.index("if (rc != 0) iq_demod_flush(1);") < epoch.index("if (rc != 0) iq_tail_out();")
    assert "iq_tail_out();" in _func("static int iq_gap_at(u64 rd)")
    # bbdump: the event's place counts the samples still in the detector
    assert DAEMON.count("__ATOMIC_RELAXED) + (g_dump_buf ? iq_tail_len() : 0u), rsp") == 2


def test_perf_fields_only_where_the_stage_may_run() -> None:
    worker = _func("static void demod_worker_main(void)")
    part = worker[worker.index("if (g_iq_dc || (g_rf_bw == 5u && g_bw5_multi)) {"):]
    part = part[:part.index("\n                }\n")]
    assert re.findall(r'" (iqdc\w*)="', part) == ["iqdc", "iqdcst", "iqdcfit"] == re.findall(r'" (iqdc\w*)="', DAEMON)
