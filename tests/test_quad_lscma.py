# SPDX-License-Identifier: GPL-3.0-or-later
"""Antenna weights that null an interferer (sdr/n3_mrc4_ls.h in the AP hook) and the rule of the A55 that starts them
again when a loud signal is not video (sdr/n3_lscma_ctrl.h in the daemon).

All OFFLINE, on the real headers: synthetic rings, synthetic levels. The host builds trap on signed overflow, bad shifts,
array bounds and division by zero. What this cannot say: cycles, stack and the picture on goggles (docs/AGENT_KT.md 7.2)."""

from __future__ import annotations

import json
from pathlib import Path
import re
import shutil
import subprocess

import pytest

from test_quad_pi import HARNESS, HOOK, SHIPPED, SHIPPED_10, SRC

DAEMON = (SRC / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
LS_H = (SRC / "sdr" / "n3_mrc4_ls.h").read_text(encoding="utf-8")
PROBE_H = (SRC / "s2_quad_pi.h").read_text(encoding="utf-8")
TRAPS = ("-fsanitize=signed-integer-overflow,shift,bounds,integer-divide-by-zero", "-fsanitize-undefined-trap-on-error")


def _gcc() -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("no host C compiler")
    return gcc


def _build(tmp_path: Path, src: str, *flags: str) -> Path:
    c, exe = tmp_path / "t.c", tmp_path / "t.exe"
    c.write_text(src, encoding="utf-8")
    r = subprocess.run([_gcc(), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-attributes", "-Werror",
                        *TRAPS, *flags, "-I", str(SRC), "-I", str(SRC / "sdr"), str(c), "-o", str(exe), "-lm"],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return exe


def _run(tmp_path: Path, src: str, *args: str) -> list[dict]:
    r = subprocess.run([str(_build(tmp_path, src)), *args], capture_output=True, text=True, timeout=300)
    assert r.returncode == 0, f"trapped (overflow?) or failed: {r.returncode}\n{r.stdout[-2000:]}"
    return [json.loads(line) for line in r.stdout.splitlines()]


def _probe(tmp_path: Path, body: str) -> list[dict]:
    return _run(tmp_path, HARNESS.replace("@SHIPPED@", SHIPPED).replace("@SHIPPED_10@", SHIPPED_10).replace("@BODY@", body))


# ---------------------------------------------------------------- the rule of the A55

CTRL = r"""
#include <stdio.h>
#include <stdlib.h>
#include "n3_lscma_ctrl.h"
/* one stream epoch every 82 ms (PAL). Prints the time of every restart, ms since the start */
static struct n3_lscma_ctrl c;
static unsigned long long now = 5000000ull;
static unsigned long long t0 = 5000000ull;
static void run(int epochs, int dbm, int video, int settled)
{
    while (epochs--) {
        now += 82000ull;
        const unsigned was = c.count;
        const int hit = n3_lscma_step(&c, now, dbm, video, settled);
        if (hit != (c.count != was) || c.count > 7u || (hit && c.count != ((was + 1u) & 7u))) exit(3);
        if (hit) printf("{\"at\":%llu,\"n\":%u}\n", (now - t0) / 1000ull, c.count);
    }
}
int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    n3_lscma_reset(&c);
@BODY@
    return 0;
}
"""


def _ctrl(tmp_path: Path, body: str) -> list[dict]:
    return _run(tmp_path, CTRL.replace("@BODY@", body))


def test_a_loud_steady_signal_without_video_starts_the_weights_again(tmp_path: Path) -> None:
    """The first time after half a second, then each wait twice the last one, 8 s at most: four starts within 8 s."""
    at = [j["at"] for j in _ctrl(tmp_path, "run(500, -34, 0, 1);")]
    gaps = [b - a for a, b in zip([0] + at, at)]
    assert 500 <= gaps[0] <= 700
    for want, got in zip((1000, 2000, 4000, 8000, 8000), gaps[1:]):
        assert want <= got <= want + 100, gaps
    assert [j["n"] for j in _ctrl(tmp_path, "run(1000, -34, 0, 1);")][:9] == [1, 2, 3, 4, 5, 6, 7, 0, 1]


@pytest.mark.parametrize("body", [
    "run(5000, -34, 1, 1);",                                        # a picture
    "run(5000, -66, 0, 1);",                                        # nothing but receiver noise
    "run(5000, -59, 0, 1);",                                        # a weak transmitter that has just been lost
    "run(5000, -34, 0, 0);",                                        # the gain is still on its way, or the input is overloaded
    "for (int i = 0; i < 900; i++) { run(4, -34, 0, 1); run(1, -34, 1, 1); }",      # gaps of 330 ms in the picture
    "for (int i = 0; i < 900; i++) { run(4, -34, 0, 1); run(1, -34, 0, 0); }",      # a gain step every 400 ms
    "for (int i = 0; i < 900; i++) { run(3, -30, 0, 1); run(3, -45, 0, 1); }",      # a level that comes and goes
    "for (int i = 0; i < 900; i++) { run(4, -40, 0, 1); n3_lscma_reset(&c); }"])    # channel changes
def test_it_leaves_these_alone(tmp_path: Path, body: str) -> None:
    assert _ctrl(tmp_path, body) == []


def test_a_picture_that_holds_makes_the_first_wait_short_again(tmp_path: Path) -> None:
    out = _ctrl(tmp_path, "run(60, -34, 0, 1); t0 = now; run(6, -34, 1, 1); run(20, -34, 0, 1); printf(\"{}\\n\");"
                          "run(20, -34, 1, 1); t0 = now; run(20, -34, 0, 1);")
    at = out.index({})
    assert len(out[:at]) == 3                                       # half a second of picture: the wait stays at 4 s
    assert out[at + 1]["at"] < 700


def test_a_reset_keeps_the_count(tmp_path: Path) -> None:
    """The hook compares the count with that of its last job: going back to 0 would be a restart of its own."""
    out = _ctrl(tmp_path, "run(20, -34, 0, 1); n3_lscma_reset(&c); printf(\"{\\\"n\\\":%u}\\n\", c.count); t0 = now; run(8, -34, 0, 1);")
    assert [j["n"] for j in out] == [1, 1, 2] and out[2]["at"] < 700


def test_the_rule_on_random_input(tmp_path: Path) -> None:
    """300,000 epochs with any level, any state and gaps of up to 3 s: never a restart in an epoch with a picture, below the
    level or not settled, and never two within half a second."""
    out = _run(tmp_path, r"""
#include <stdio.h>
#include "n3_lscma_ctrl.h"
static unsigned rs = 1u;
static unsigned R(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
int main(void)
{
    struct n3_lscma_ctrl c = { 0 };
    n3_lscma_reset(&c);
    unsigned long long now = 0ull, last = 0ull;
    int hits = 0, bad = 0, level = -40, video = 0, settled = 1;
    for (int i = 0; i < 300000; i++) {
        now += R() % 50u ? 60000u + R() % 40000u : R() % 3000000u;
        if (R() % 40u == 0u) level = -115 + (int)(R() % 96u);
        if (R() % 25u == 0u) video = !video;
        if (R() % 12u == 0u) settled = R() % 4u != 0u;
        const int dbm = R() % 500u ? level + (int)(R() % 5u) - 2 : (int)R();
        if (R() % 700u == 0u) n3_lscma_reset(&c);
        if (n3_lscma_step(&c, now, dbm, video, settled)) {
            hits++;
            bad += video || !settled || dbm < N3_LSCMA_DBM_MIN || (last && now - last < N3_LSCMA_WAIT_US);
            last = now;
        }
        bad += c.count > 7u || c.wait_us < N3_LSCMA_WAIT_US || c.wait_us > N3_LSCMA_WAIT_MAX_US;
    }
    printf("{\"hits\":%d,\"bad\":%d}\n", hits, bad);
    return 0;
}""")[0]
    assert out["bad"] == 0 and out["hits"] > 500, out


# ---------------------------------------------------------------- the weights

# On top of HARNESS: a second signal on the four chains, FM or noise, in bursts or all the time, and what the output is
# worth: power of the video over that of the interferer and the noise, with the true channels. jobs() goes on where it was.
JAM = r"""
static double jamp[4], jph[4] = { 2.2, 0.4, 5.1, 3.0 };
static int jfm = 1;
static double jon = 1, joff = 0;                    /* ms */
static int jact(double t) { return joff <= 0 || fmod(t * 1000, jon + joff) >= joff; }
static uint32_t count_;                             /* the A55's restart count, QUAD_PI_REQ */
static int jno;
static void jobs(int n, uint32_t mode)
{
    static double phi, pj, f, fj;
    while (n--) {
        int8_t *b = (int8_t *)ring;
        const long at = 2048L * jno;
        for (long k = 0; k < 2048; k++) {
            const double t = (at + k) / 15.36e6;
            if (k % 40 == 0) { f = (k % 976 < 72) ? -2.4e6 : -0.4e6 + 3.4e6 * rnd(); fj = -3e6 + 6e6 * rnd(); }
            phi += PI2 * f / 15.36e6; pj += PI2 * fj / 15.36e6;
            const int on = jact(t);
            const double jr = on ? (jfm ? cos(pj) : gauss() * 0.7) : 0, ji = on ? (jfm ? sin(pj) : gauss() * 0.7) : 0;
            for (int c = 0; c < 4; c++) {
                double hr, hi;
                h_at(c, at + k, &hr, &hi);
                const double gr = jamp[c] * cos(jph[c]), gi = jamp[c] * sin(jph[c]);
                b[8 * k + 2 * c]     = s8(hr * cos(phi) - hi * sin(phi) + gr * jr - gi * ji + dci[c] + sigma * nz[c] * gauss());
                b[8 * k + 2 * c + 1] = s8(hr * sin(phi) + hi * cos(phi) + gr * ji + gi * jr + dcq[c] + sigma * nz[c] * gauss());
            }
        }
        const uint32_t drop = mode & QUAD_PI_DROP;
        if (!jno) (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD | drop);
        const uint32_t ma = quad_pi_probe(ring, 2048u, mode | (jno ? 0u : QUAD_PI_COLD) | QUAD_PI_IQ | QUAD_PI_SLOW | count_);
        double sr = 0, si = 0, qr = 0, qi = 0, nn = 0;
        for (int c = 0; c < 4; c++) {
            double hr, hi;
            const double wr = half(g_pi.w.par + 4, c, 0), wi = half(g_pi.w.par + 4, c, 1);
            const double gr = jamp[c] * cos(jph[c]), gi = jamp[c] * sin(jph[c]);
            h_at(c, at + 1024, &hr, &hi);
            sr += wr * hr - wi * hi; si += wr * hi + wi * hr;
            qr += wr * gr - wi * gi; qi += wr * gi + wi * gr;
            nn += (wr * wr + wi * wi) * 2 * sigma * sigma * nz[c] * nz[c];
        }
        const int on = jact((at + 1024) / 15.36e6);
        printf("{\"db\":%.2f,\"jam\":%d,\"ma\":%u,\"w\":[%d,%d,%d,%d,%d,%d,%d,%d]}\n",
               10 * log10((sr * sr + si * si + 1e-9) / ((on ? qr * qr + qi * qi : 0) + nn + 1e-9)), on, ma,
               half(g_pi.w.par + 4, 0, 0), half(g_pi.w.par + 4, 1, 0), half(g_pi.w.par + 4, 2, 0), half(g_pi.w.par + 4, 3, 0),
               half(g_pi.w.par + 4, 0, 1), half(g_pi.w.par + 4, 1, 1), half(g_pi.w.par + 4, 2, 1), half(g_pi.w.par + 4, 3, 1));
        jno++;
    }
}
"""


def _jam(tmp_path: Path, body: str) -> list[dict]:
    return _probe(tmp_path, JAM + "int main(void) {" + body + " return 0; }")


VIDEO = "for (int c = 0; c < 4; c++) amp[c] = 9; sigma = 0.8;"
LOUD = "for (int c = 0; c < 4; c++) jamp[c] = 45;"             # 14 dB over the video, on all four chains


def _mean(v: list[float]) -> float:
    return sum(v) / len(v)


@pytest.mark.parametrize("fm", [0, 1])
@pytest.mark.parametrize("amp,jam", [(9, 45), (5, 60)])
def test_bursts_are_nulled_from_their_first_job_on(tmp_path: Path, amp: int, jam: int, fm: int) -> None:
    """2.5 ms on, 4 ms off, 14 and 22 dB louder than the video on every chain. The weights of v0.7.0 follow the burst, and
    at 22 dB so do these without the second pass (25 dB under it, instead of 16 over)."""
    loud = f"for (int c = 0; c < 4; c++) {{ amp[c] = {amp}; jamp[c] = {jam}; }}"
    body = f"{VIDEO} jobs(20, 0u); {loud} jfm = {fm}; jon = 2.5; joff = 4; jobs(400, 0u);"
    out = _jam(tmp_path, body)[20:]
    hit = [j["db"] for j in out if j["jam"]]
    first = [b["db"] for a, b in zip(out, out[1:]) if b["jam"] and not a["jam"]]
    assert len(hit) > 120 and _mean(hit) > 13 and sum(x < 6 for x in hit) < 0.05 * len(hit), (_mean(hit), sum(x < 6 for x in hit))
    assert _mean(first) > 11, first
    assert _mean([j["db"] for j in out if not j["jam"]]) > 15
    src = HARNESS.replace("@SHIPPED@", SHIPPED).replace("@SHIPPED_10@", SHIPPED_10).replace("@BODY@", JAM + "int main(void) {" + body + " return 0; }")
    r = subprocess.run([str(_build(tmp_path, src, "-DODJI_QUAD_POWER_WEIGHTS"))], capture_output=True, text=True, timeout=60)
    old = [json.loads(x) for x in r.stdout.splitlines()][20:]
    assert _mean([j["db"] for j in old if j["jam"]]) < 0


def test_a_steady_carrier_that_was_there_first_needs_the_restart(tmp_path: Path) -> None:
    """The weights hold on to it until the A55 counts up; then the video is there within 12 jobs (1.6 ms) and stays."""
    for n in (1, 2, 3, 4):                                      # the count names the chain the search starts from
        out = _jam(tmp_path, f"{VIDEO} {LOUD} count_ = {(n - 1) * 256}u; jobs(100, 0u); count_ = {n % 8 * 256}u; jobs(100, 0u);")
        assert max(j["db"] for j in out[20:100]) < -10
        assert min(j["db"] for j in out[112:]) > 6, (n, [j["db"] for j in out[100:115]])


@pytest.mark.parametrize("n", [1, 2, 3, 4])
def test_a_restart_on_a_clean_picture_is_over_in_a_few_jobs(tmp_path: Path, n: int) -> None:
    """Counted up by mistake: with nothing else on the channel the weights come back to the video."""
    out = _jam(tmp_path, f"{VIDEO} count_ = {(n - 1) * 256}u; jobs(60, 0u); count_ = {n * 256}u; jobs(60, 0u);")
    assert min(j["db"] for j in out[72:]) > min(j["db"] for j in out[30:60]) - 1.0, [j["db"] for j in out[58:75]]


def test_the_same_count_never_restarts(tmp_path: Path) -> None:
    """Whatever the count is: only a change counts, and a new stream takes it over without a restart."""
    ref = _jam(tmp_path, f"{VIDEO} jobs(40, 0u);")
    for count in (1, 5, 7):
        assert _jam(tmp_path, f"{VIDEO} count_ = {count * 256}u; jobs(40, 0u);") == ref


@pytest.mark.parametrize("keep", [0x4, 0x8, 0x1, 0x2, 0xC])
def test_the_count_goes_with_dual_and_one_antenna_too(tmp_path: Path, keep: int) -> None:
    """The daemon sends it on, unchanged. Chains left out keep the weight 0, and QUAD comes back without a restart."""
    drop = 16 * (15 & ~keep)
    out = _jam(tmp_path, f"{VIDEO} count_ = 0x300u; jobs(20, 0u); jobs(20, {drop}u); jobs(20, 0u);")
    for j in out[20:40]:
        for c in range(4):
            assert bool(j["w"][c] or j["w"][c + 4]) == bool(keep >> c & 1), j
    assert min(j["db"] for j in out[50:]) > 19


@pytest.mark.parametrize("keep", [0x4, 0x2, 0xC])
def test_another_count_with_chains_left_out_gives_them_no_weight(tmp_path: Path, keep: int) -> None:
    """A daemon that starts again during DUAL begins to count at 0. With nothing on the chains in use, weight given to
    another chain would stay there."""
    drop = 16 * (15 & ~keep)
    silent = "".join(f"amp[{c}] = 0;" for c in range(4) if keep >> c & 1)
    out = _jam(tmp_path, f"{VIDEO} count_ = 0x300u; jobs(20, {drop}u); sigma = 0; {silent} count_ = 0u; jobs(20, {drop}u);")
    assert all(not j["w"][c] and not j["w"][c + 4] for j in out for c in range(4) if not keep >> c & 1)


def test_a_stream_that_starts_without_a_signal_finds_it_later(tmp_path: Path) -> None:
    """Zeros give no direction. The weights must not become 0: nothing would ever come out of the combiner again."""
    out = _jam(tmp_path, "for (int c = 0; c < 4; c++) amp[c] = 0; jobs(300, 0u);" + VIDEO + "jobs(40, 0u);")
    assert all(any(j["w"]) for j in out)
    assert min(j["db"] for j in out[312:]) > 18, [j["db"] for j in out[298:320]]


def test_after_a_gap_the_video_is_back_within_two_milliseconds(tmp_path: Path) -> None:
    """Receiver noise alone turns the weights away. The power method had them back in one job."""
    out = _jam(tmp_path, "sigma = 5; jobs(30, 0u); for (int c = 0; c < 4; c++) amp[c] = 0; jobs(60, 0u);"
                         "for (int c = 0; c < 4; c++) amp[c] = 40; jobs(40, 0u);")
    best = _mean([j["db"] for j in out[15:30]])
    assert min(j["db"] for j in out[90 + 15:]) > best - 1.0, [j["db"] for j in out[88:106]]


def test_a_gain_step_under_interference_keeps_the_null(tmp_path: Path) -> None:
    out = _jam(tmp_path, f"{VIDEO} jobs(20, 0u); {LOUD} jobs(100, 0u);"
                         "for (int c = 0; c < 4; c++) { amp[c] /= 2; jamp[c] /= 2; } sigma /= 2; jobs(1, QUAD_PI_COLD); jobs(60, 0u);")
    assert min(j["db"] for j in out[24:]) > 5, [j["db"] for j in out[116:130]]


# ---------------------------------------------------------------- integers

def test_no_ring_content_overflows(tmp_path: Path) -> None:
    """120,000 jobs of rails, zeros, single live or stuck chains, random bytes and loud carriers, with cold seeds, other
    antennas, restarts, both rates and every length: traps on overflow, a bad shift, a bad index or a division by zero.
    The weights stay in the range of the CP's arithmetic, never all become 0, and a chain left out has none."""
    out = _run(tmp_path, r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "s2_dcf.h"
static struct { int32_t dc_q10[8]; uint32_t ma[4]; uint32_t idle[4]; } g_qdc;
#include "s2_quad_pi.h"
static uint32_t rs = 1u, ring[2 * 4096 + 16];
static uint32_t R(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static int32_t half(const uint32_t *w, int c, int im) { return ((const int16_t *)w)[c + (c & 2) + 2 * im]; }
int main(void)
{
    int bad = 0, restarts = 0;
    uint32_t base = QUAD_PI_IQ, req = 0u, kind[4] = { 0 };
    for (int j = 0; j < 120000; j++) {
        if (R() % 40u == 0u || !j) {
            base = QUAD_PI_IQ | (R() & (QUAD_PI_SLOW | QUAD_PI_X2)) | (R() % 3u ? 0u : R() & QUAD_PI_DROP);
            for (int c = 0; c < 4; c++) kind[c] = R() % 9u;
            if (R() % 4u == 0u) kind[1] = kind[2] = kind[3] = kind[0];
        }
        if (R() % 16u == 0u) kind[R() & 3u] = R() % 9u;
        if (R() % 10u == 0u) { req = (req + 0x100u * (1u + R() % 7u)) & QUAD_PI_REQ; restarts++; }
        const uint32_t n = R() % 6u ? 2048u : 4u * (1u + R() % 512u), slots = base & QUAD_PI_X2 ? 2u * n : n;
        int8_t *b = (int8_t *)ring;
        /* only what the probe reads matters: a pattern of 64 slots, repeated, keeps this quick */
        for (uint32_t k = 0; k < 64u; k++) for (uint32_t c = 0; c < 4u; c++) for (uint32_t h = 0; h < 2u; h++) {
            const uint32_t s = R();
            b[8 * k + 2 * c + h] = (int8_t)(kind[c] == 0u ? 0 : kind[c] == 1u ? 127 : kind[c] == 2u ? -128 : kind[c] == 3u ? (s & 1u ? 127 : -128)
                : kind[c] == 4u ? (int)(s & 0xffu) - 128 : kind[c] == 5u ? -(int)(s & 1u) : kind[c] == 6u ? (k & 4u ? 127 : -128)
                : kind[c] == 7u ? (h ? -128 : 127) : (int)(s % 9u) - 4);
        }
        for (uint32_t k = 64u; k < slots; k++) memcpy(&ring[2 * k], &ring[2 * (k & 63u)], 8u);
        (void)quad_pi_probe(ring, n, base | req | (R() % 20u ? 0u : QUAD_PI_COLD));
        int sum = 0, dcs = 0;
        for (int c = 0; c < 4; c++) {
            const int w = abs(half(g_pi.w.par + 4, c, 0)) + abs(half(g_pi.w.par + 4, c, 1));
            sum += w;
            if ((base & QUAD_PI_DROP) >> 4 >> c & 1u) bad += w != 0 && n >= 108u;
            for (int i = 0; i < 2; i++) if (abs(half(g_pi.w.par, c, i)) > dcs) dcs = abs(half(g_pi.w.par, c, i));
        }
        /* the CP: w x (sample + DC word), summed in 32 bits */
        bad += sum > 1448 || dcs > 256 || g_pi.w.gain < 0 || g_pi.w.gain > N3_PI_GMAX;
        uint32_t any = 0u;
        for (int c = 0; c < 4; c++) any |= g_pi.w.u[c];
        bad += n >= 108u && (base & QUAD_PI_DROP) != QUAD_PI_DROP && !any;
    }
    printf("{\"bad\":%d,\"restarts\":%d}\n", bad, restarts);
    return 0;
}""")[0]
    assert out["bad"] == 0 and out["restarts"] > 10000, out


def test_no_probe_and_no_dc_word_overflows(tmp_path: Path) -> None:
    """300,000 steps on probes and DC words that a ring cannot even give together: rails against a DC word at the other
    end (+-256 codes), changing from step to step. Without the halving of the probes this traps."""
    out = _run(tmp_path, r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "s2_dcf.h"
#define N3_PI_SHARED_ONLY
#include "sdr/n3_mrc4_ls.h"
static uint32_t rs = 3u;
static uint32_t R(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static int32_t end(int32_t lo, int32_t hi) { const uint32_t r = R() % 5u; return r < 2u ? lo : r < 4u ? hi : lo + 16 * (int32_t)(R() % (uint32_t)((hi - lo) / 16 + 1)); }
int main(void)
{
    static n3_mrc4_pi_t st;
    static n3_ls_t ls;
    int bad = 0, big = 0;
    for (int t = 0; t < 300000; t++) {
        uint32_t z[5][N3_PI_PROBES];
        const int still = R() % 3u == 0u;
        for (int c = 0; c < 4; c++) {
            const int32_t di = end(-4096, 4096), dq = end(-4096, 4096);
            if (t % 7 == 0 || !t) st.dc[c] = (uint32_t)(uint16_t)di | (uint32_t)(uint16_t)dq << 16;
            for (uint32_t k = 0; k < N3_PI_PROBES; k++)
                z[c][k] = still && k ? z[c][0] : (uint32_t)(uint16_t)end(-2048, 2032) | (uint32_t)(uint16_t)end(-2048, 2032) << 16;
        }
        if (R() % 50u == 0u) st.nb = 0;
        n3_mrc4_ls_update(&st, &ls, z, (R() % 20u ? 0u : N3_LS_COLD) | (R() % 9u ? ls.req : R() & N3_LS_REQ));
        int l1 = 0;
        for (int c = 0; c < 4; c++) { l1 += n3_pi_abs((int16_t)st.u[c]) + n3_pi_abs((int32_t)st.u[c] >> 16); big += ls.c[c][c][0] > 800000000; }
        bad += l1 > 256 || l1 == 0 || st.gain < 0 || st.gain > N3_PI_GMAX;
    }
    printf("{\"bad\":%d,\"big\":%d}\n", bad, big);
    return 0;
}""")[0]
    assert out["bad"] == 0 and out["big"] > 100, out            # and the top of the range was reached


def test_the_solver_on_any_covariance_the_probes_can_give(tmp_path: Path) -> None:
    """200,000 covariances: the sum over two sets of 24 probes at the largest size there is (3072 = rail less the furthest DC
    word), of rank 1 to 4, down to 0. Every division, shift and 32-bit store is trapped. The result is held against the
    same system solved in floating point; and it only comes out as 0 where that has no direction either."""
    out = _run(tmp_path, r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <complex.h>
#include "s2_dcf.h"
#define N3_PI_SHARED_ONLY
#include "sdr/n3_mrc4_ls.h"
static uint32_t rs = 7u;
static uint32_t R(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static double U(void) { return (R() >> 8) / 16777216.0; }
int main(void)
{
    double worst = 1.0, sum = 0.0;
    int n = 0, over = 0;
    for (int t = 0; t < 200000; t++) {
        n3_ls_t ls;
        n3_ls_vec_t b;
        memset(&ls, 0, sizeof ls);
        const int rank = 1 + (int)(R() % 4u), rails = R() % 3u == 0u;
        const double size = R() % 3u ? 3072.0 : pow(3072.0, U());
        double mix[4][4][2];
        for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) for (int h = 0; h < 2; h++) mix[c][r][h] = r < rank ? 2 * U() - 1 : 0;
        for (int set = 0; set < 2; set++) {
            uint32_t z[4][N3_PI_PROBES];
            for (int k = 0; k < (int)N3_PI_PROBES; k++) {
                double s[4][2];
                for (int r = 0; r < 4; r++) for (int h = 0; h < 2; h++) s[r][h] = 2 * U() - 1;
                for (int c = 0; c < 4; c++) {
                    double v[2] = { 0, 0 };
                    for (int r = 0; r < rank; r++) { v[0] += mix[c][r][0] * s[r][0] - mix[c][r][1] * s[r][1]; v[1] += mix[c][r][0] * s[r][1] + mix[c][r][1] * s[r][0]; }
                    for (int h = 0; h < 2; h++) v[h] = rails ? (v[h] < 0 ? -size : size) : fmax(-size, fmin(size, v[h] * size));
                    z[c][k] = (uint32_t)(uint16_t)(int16_t)v[0] | (uint32_t)(uint16_t)(int16_t)v[1] << 16;
                }
            }
            for (int a = 0; a < 4; a++) for (int c = 0; c < 4; c++) n3_ls_dot(ls.c[a][c], z[a], z[c], N3_PI_PROBES);
        }
        int32_t p[4][2];
        for (int c = 0; c < 4; c++) for (int h = 0; h < 2; h++) p[c][h] = (int32_t)((2 * U() - 1) * (R() % 5u ? 2.2e8 : 900.0));
        n3_ls_pack(&b, p[0], 2u);
        uint32_t u[4] = { 1u, 2u, 3u, 4u };
        n3_ls_solve(u, &ls, &b);
        int l1 = 0;
        double complex w[4], x[4], a[4][5];
        for (int c = 0; c < 4; c++) { const int r = (int16_t)u[c], i = (int32_t)u[c] >> 16; l1 += abs(r) + abs(i); w[c] = r + I * i; }
        over += l1 > 256;
        /* the same in floating point, with the loads as the header gives them */
        double load = b.sig + 128.0, lo = 0, mx = 0;
        for (int c = 0; c < 4; c++) mx = fmax(mx, ls.c[c][c][0]);
        for (int pass = 0; pass < 2; pass++) {
            load += mx / 8192 + lo / 2; lo = 1e300;
            for (int r = 0; r < 4; r++) { for (int c = 0; c < 4; c++) a[r][c] = ls.c[r][c][0] + I * (double)ls.c[r][c][1] + (r == c ? load : 0);
                                          a[r][4] = (int16_t)b.v[r] + I * (double)((int32_t)b.v[r] >> 16); }
            for (int j = 0; j < 4; j++) { lo = fmin(lo, creal(a[j][j])); for (int r = j + 1; r < 4; r++) { const double complex m = a[r][j] / a[j][j]; for (int c = j; c < 5; c++) a[r][c] -= m * a[j][c]; } }
        }
        for (int j = 3; j >= 0; j--) { x[j] = a[j][4]; for (int c = j + 1; c < 4; c++) x[j] -= a[j][c] * x[c]; x[j] /= a[j][j]; }
        double complex d = 0; double ww = 0, xx = 0;
        for (int c = 0; c < 4; c++) { d += conj(w[c]) * x[c]; ww += creal(w[c] * conj(w[c])); xx += creal(x[c] * conj(x[c])); }
        const double cs = creal(d * conj(d)) / (ww * xx + 1e-300);
        if (cs < worst) worst = cs;
        sum += cs; n++;
    }
    printf("{\"worst\":%.4f,\"mean\":%.5f,\"over\":%d,\"n\":%d}\n", worst, sum / n, over, n);
    return 0;
}""")[0]
    assert out["n"] == 200000 and out["over"] == 0
    assert out["mean"] > 0.998 and out["worst"] > 0.95, out        # 0.9988 and 0.966


# ---------------------------------------------------------------- daemon and hook together

def _def(text: str, name: str) -> str:
    m = re.search(rf"#define {name}\s+(\(1u << \d+\)|\w+)", text)
    assert m, name
    return m[1]


def test_daemon_and_hook_mean_the_same_capability_and_bits() -> None:
    offload = (SRC / "sdr" / "s2_cp_offload.h").read_text(encoding="utf-8")
    assert _def(DAEMON, "ODJI_CAP_LSCMA") == _def(offload, "ODJI_CAP_LSCMA") == "(1u << 10)"
    shift = int(_def(DAEMON, "FM_FLG_LSCMA_SHIFT").rstrip("u"))
    assert (7 << shift) >> 16 == int(_def(PROBE_H, "QUAD_PI_REQ").rstrip("u"), 16) == int(_def(LS_H, "N3_LS_REQ").rstrip("u"), 16)
    # no other flag of the request lies on these bits, in the daemon or in the hook
    for text in (DAEMON, HOOK):
        for name, bit in re.findall(r"#define (\w*(?:FM_FL\w+|FAST_REQUEST|FM_FLAG)) +\(?1u << (\d+)\)?", text):
            assert not shift <= int(bit) <= shift + 2, name
    assert int(_def(DAEMON, "FM_FLG_DROP_SHIFT").rstrip("u")) + 4 <= shift
    # reported only together with coherent I/Q, and not by the two comparison builds
    caps = HOOK[HOOK.index("static uint32_t hook_caps(void)"):]
    caps = caps[:caps.index("\n}\n")]
    new, old = caps[caps.index("#ifndef ODJI_QUAD_OLD_WEIGHTS"):].split("#else")[:2]
    assert "HOOK_CAP_LSCMA" in new and "LSCMA" not in old
    assert "#ifdef ODJI_QUAD_POWER_WEIGHTS\n#define HOOK_CAP_LSCMA 0u" in HOOK


def _step(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a) + len(end)]


# The lines of the stream loop that put the count into a request and that ask the rule, as they are in the daemon.
SEND = _step(DAEMON, "            if ((fm_flags & FM_FLG_IQ_OUT) && asel == 0x0fu && (g_hook_caps & ODJI_CAP_LSCMA))", "FM_FLG_LSCMA_SHIFT;")
ASK = _step(DAEMON, "                    if (!g_no_lscma_restart && (g_hook_caps & ODJI_CAP_LSCMA)", "g_rf_gain_idx <= 0)));")
EPOCH = _step(DAEMON, "static void lscma_epoch(u32 pk, int settled)", "\n}\n")


def _daemon(tmp_path: Path, body: str) -> list[dict]:
    return _run(tmp_path, r"""
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "n3_agc_step.h"
#include "n3_lscma_ctrl.h"
typedef uint32_t u32; typedef int32_t s32; typedef uint64_t u64; typedef int64_t s64;
#define ODJI_CAP_LSCMA (1u << 10)
#define FM_FLG_LSCMA_SHIFT 24u
#define FM_FLG_IQ_OUT (1u << 17)
#define ANT_DUAL 5u
#define ANT_QUAD 6u
static u32 g_hook_caps = 0x7ffu;
static int g_no_lscma_restart, g_rf_gain_idx = 12, g_rf_gain_mode, logged;
static struct n3_agc g_agc;
static struct n3_lscma_ctrl g_lscma;
static u64 g_video_us, clock_ = 9000000ull;
static u64 now_us(void) { return clock_; }
static s32 compute_rssi_dbm(u32 pk) { return pk > 400u ? -40 : -66; }
static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
static char *buf_u64(char *p, u64 v) { return p + sprintf(p, "%llu", (unsigned long long)v); }
static char *buf_s64(char *p, s64 v) { return p + sprintf(p, "%lld", (long long)v); }
static void log_write(int fd, const char *b, size_t n) { (void)fd; logged += n > 20u && !strncmp(b, "[lscma] restart n=", 18); }
""" + EPOCH + r"""
/* one epoch: the request that is built, then the answer to it */
static u32 epoch(u32 sel_ant, u32 asel, u32 fm_flags, u32 cur_pk_iq)
{
""" + SEND + "\n" + ASK + r"""
    clock_ += 82000ull;
    return fm_flags;
}
static u32 many(int n, u32 sel_ant, u32 asel, u32 fm_flags, u32 pk) { u32 f = 0; while (n--) f = epoch(sel_ant, asel, fm_flags, pk); return f >> 24; }
int main(void)
{
    n3_lscma_reset(&g_lscma);
""" + body + r"""
    return 0;
}""")


def test_the_daemon_counts_up_only_for_quad(tmp_path: Path) -> None:
    out = _daemon(tmp_path, r"""
#define SAY(x) do { const u32 n_ = (x); printf("{\"n\":%u,\"log\":%d}\n", n_, logged); } while (0)
    SAY(many(40, ANT_DUAL, 15u, FM_FLG_IQ_OUT, 500u));                      /* 0: DUAL on QUAD's path */
    SAY(many(40, 1u, 15u, FM_FLG_IQ_OUT, 500u));                            /* 1: one antenna on it */
    SAY(many(40, ANT_QUAD, 15u, 0u, 500u));                                 /* 2: QUAD on the CP's detector */
    SAY(many(40, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 100u));                      /* 3: receiver noise */
    SAY(many(40, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 900u));                      /* 4: overloaded, the gain can still go down */
    g_agc.stale = 1u; SAY(many(40, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 500u)); g_agc.stale = 0u;      /* 5: level of the last gain */
    g_no_lscma_restart = 1; SAY(many(40, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 500u)); g_no_lscma_restart = 0;    /* 6: the opt-out file */
    g_hook_caps = 0x3ffu; SAY(many(40, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 500u)); g_hook_caps = 0x7ffu;        /* 7: hook of v0.7.0 */
    for (int i = 0; i < 40; i++) { g_video_us = clock_ - 20000u; (void)many(1, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 500u); }
    SAY(g_lscma.count);                                                     /* 8: a picture */
    SAY(many(12, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 500u));                      /* 9: now it counts */
    SAY(many(3, ANT_DUAL, 15u, FM_FLG_IQ_OUT, 500u));                       /* 10: the count goes with DUAL too, unchanged */
    SAY(many(3, 1u, 0u, FM_FLG_IQ_OUT, 500u));                              /* 11: not with a request for one antenna's ring */
    g_hook_caps = 0x3ffu; SAY(many(3, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 500u)); /* 12: nor to a hook that does not know it */
""")
    assert [j["n"] for j in out] == [0] * 9 + [1, 1, 0, 0], out
    assert [j["log"] for j in out] == [0] * 9 + [1] * 4


def test_the_overload_rule_ends_where_the_gain_loop_does(tmp_path: Path) -> None:
    """At the lowest gain, or with a gain picked by hand, an overload is what it is: the restart may help."""
    for setup in ("g_rf_gain_idx = 0;", "g_rf_gain_mode = 104; g_agc.stale = 1u;"):
        out = _daemon(tmp_path, setup + ' printf("{\\"n\\":%u}\\n", many(10, ANT_QUAD, 15u, FM_FLG_IQ_OUT, 1300u));'.replace("\\\\", "\\"))
        assert out[0]["n"] == 1


def test_where_the_daemon_gets_the_state_from() -> None:
    # a true picture: a lock that a few false edges hold is none
    assert "if (o.locked && o.hsync_on_time >= N3_LSCMA_ON_TIME) __atomic_store_n(&g_video_us, t1, __ATOMIC_RELAXED);" in DAEMON
    assert DAEMON.count("g_video_us,") == 3 and "g_last_good_us" not in EPOCH
    # every new route starts the rule again; the count is only ever changed by the rule
    epoch = _step(DAEMON, "static void bb_signal_epoch(int reset_demod)\n{", "\n}\n")
    assert "\n    }\n    n3_lscma_reset(&g_lscma);" in epoch          # outside the block for reset_demod
    assert not re.search(r"g_lscma\.count\s*(=|\+)", DAEMON)
    # the level goes with the gain it was measured at: before the gain loop moves
    assert DAEMON.index("lscma_epoch(cur_pk_iq,") < DAEMON.index("s32 agc_idx = n3_agc_step(&g_agc")
    # opt-out file, read once at the start, with a line in the log
    assert '#define PATH_NO_LSCMA_RESTART  ODJI_DIR "/no_lscma_restart"' in DAEMON
    assert DAEMON.count("path_exists(PATH_NO_LSCMA_RESTART)") == 1
    # the queued request stays the next epoch when only the count differs
    assert "((a->a3 ^ b->a3) & ~(7u << FM_FLG_LSCMA_SHIFT)) == 0u" in DAEMON
    # the hook takes the count only with I/Q out
    assert "(iq_out ? QUAD_PI_IQ | ((flags >> 16) & (QUAD_PI_SLOW | QUAD_PI_DROP | QUAD_PI_REQ)) : 0u)" in HOOK


# What the decoder says about signals that are not video: the reason for N3_LSCMA_ON_TIME.
DECODER = r"""
#define main cvbs_main
#include "cvbs/test_cvbs.c"
#undef main
#include "n3_iq_dc.h"
#include "n3_lscma_ctrl.h"
static uint32_t s_ = 7;
static double U(void) { s_ = s_ * 1664525u + 1013904223u; return (s_ >> 8) / 16777216.0; }
static double N(void) { return sqrt(-2 * log(U() + 1e-12)) * cos(2 * M_PI * U()); }
int main(int argc, char **argv)
{
    const int kind = atoi(argv[1]), pal = argc > 2 && atoi(argv[2]);
    const double jam = pow(10, atof(argv[3]) / 20), T1 = 0.4, T2 = 1.4;       /* video alone, then with the other signal */
    const gen_t g = { std_of(pal), 15.36e6, 0, 1, 0, 1 };
    const double blank = -29, gain = 22 * g.S->span_ratio, sg = pow(10, -25 / 20.0) / sqrt(2);
    static n3_iqdc_t dc;
    static int8_t iq[2 * 8192], fm[8192 + 4096];
    n3_iqdc_init(&dc);
    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t cfg = { 15360000u, CVBS_AUTO, CVBS_MODE_COLOR, CVBS_DEINT_WEAVE, 0, 1, 0 };
    cfg.sat_pct = 100; cfg.preset = CVBS_PRESET_HYBRID;
    cvbs_init(d, &cfg);
    cvbs_view_t w = { ring, RING - 1, 0, 0, 0, 0 };
    uint64_t wr = 0;
    double ph = 0, pj = 0, fj = 0;
    int locked[2] = { 0 }, video[2] = { 0 }, fields[2] = { 0 };
    for (long k = 0; k < (long)(T2 * 15.36e6); k += 8192) {
        for (int i = 0; i < 8192; i++) {
            const double t = (k + i) / 15.36e6;
            ph += M_PI * (blank + gain * level(&g, 3e-3 + t)) / 127;
            double x = cos(ph) + sg * N(), y = sin(ph) + sg * N(), J = 0;
            if (t >= T1) {
                J = jam;
                if ((k + i) % 40 == 0) fj = -3e6 + 6e6 * U();
                pj += 2 * M_PI * (kind == 2 ? 1.1e6 : fj) / 15.36e6;
                x += J * (kind == 0 ? N() * 0.7 : cos(pj)); y += J * (kind == 0 ? N() * 0.7 : sin(pj));
            }
            iq[2 * i] = (int8_t)fmax(-128, fmin(127, floor(40 / (1 + J) * x)));
            iq[2 * i + 1] = (int8_t)fmax(-128, fmin(127, floor(40 / (1 + J) * y)));
        }
        const uint32_t n = n3_iqdc_push(&dc, iq, 8192, fm);
        for (uint32_t i = 0; i < n; i++) ring[(wr + i) & (RING - 1)] = (uint8_t)fm[i];
        wr += n; w.wr = wr;
        for (int it = 0; it < 64 && cvbs_need(d) <= w.wr; it++) {
            cvbs_out_t o;
            cvbs_step(d, &w, &o);
            const double t = wr / 15.36e6;
            const int part = t > T1 + 0.06 ? 1 : 0;
            if (o.field_done && t > 0.15 && (part || t < T1)) { fields[part]++; locked[part] += o.locked; video[part] += o.locked && o.hsync_on_time >= N3_LSCMA_ON_TIME; }
            if (o.rows_to == o.rows_from && !o.field_done) break;
        }
    }
    printf("{\"fields\":[%d,%d],\"locked\":[%d,%d],\"video\":[%d,%d]}\n", fields[0], fields[1], locked[0], locked[1], video[0], video[1]);
    return 0;
}
"""


def test_only_the_lines_with_sync_tell_a_picture_from_a_foreign_signal(tmp_path: Path) -> None:
    """Noise, a carrier with other modulation and a plain carrier, 15 dB over the video: the decoder goes on closing fields,
    the first few of them locked, and none has sync. Interference as loud as the video: every field has."""
    cvbs = SRC / "sdr" / "cvbs"
    c, exe = tmp_path / "d.c", tmp_path / "d.exe"
    c.write_text(DECODER, encoding="utf-8")
    subprocess.run([_gcc(), "-std=gnu11", "-O2", "-w", "-pthread", "-I", str(SRC / "sdr"), str(c),
                    *(str(cvbs / f"{n}.c") for n in ("cvbs", "cvbs_sync", "cvbs_line", "cvbs_field", "cvbs_yuv")),
                    "-o", str(exe), "-lm"], check=True, capture_output=True)
    for pal in "01":
        for kind, db, picture in (("0", "15", False), ("1", "15", False), ("2", "15", False), ("0", "0", True)):
            out = json.loads(subprocess.run([str(exe), kind, pal, db], check=True, capture_output=True, text=True, timeout=120).stdout)
            before, during = out["fields"]
            assert before >= 10 and during >= 40 and out["video"][0] == before, (kind, pal, out)
            assert picture or 1 <= out["locked"][1] <= 6, (kind, pal, out)
            assert out["video"][1] == (during if picture else 0), (kind, pal, out)
