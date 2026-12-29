# SPDX-License-Identifier: GPL-3.0-or-later
"""Probe, DC, scale and antenna weights of the AP hook (s2_quad_pi.h) at 10 and 20 MHz. The shipped hook has the weights of
sdr/n3_mrc4_ls.h; what they do against interference is in test_quad_lscma.py. What has to hold for any weights runs here
on both: the shipped ones and those of v0.7.0 (sdr/n3_mrc4_pi.h), which the comparison build -DODJI_QUAD_POWER_WEIGHTS
still has. Tests of the power method alone run on that build. -DODJI_QUAD_OLD_WEIGHTS has those of v0.6.3 at 10 MHz.

Host tests of the real headers on synthetic i8x4 rings, all OFFLINE. The host build
traps on signed overflow, bad shifts and array bounds, so every scenario is also an overflow check. The source must
give the shipped binary, byte for byte."""

from __future__ import annotations

import hashlib
import json
import math
from pathlib import Path
import re
import shutil
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "device" / "analog-sdr"
PREBUILT = ROOT / "device" / "prebuilt" / "analog" / "s2_ap_hook.bin"
HOOK = (SRC / "s2_ap_hook.c").read_text(encoding="utf-8")
PROBE_H = (SRC / "s2_quad_pi.h").read_text(encoding="utf-8")
AP_ITCM = 24 * 1024
JOBS = (256, 512, 1024, 2048)
POWER = "-DODJI_QUAD_POWER_WEIGHTS"
# (build flags, jobs until the weights have settled after a start or a jump): the shipped ones take 8 jobs, 1 ms
both = pytest.mark.parametrize("flags,settle", [((), 8), ((POWER,), 0)], ids=["shipped", "power"])

HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "s2_dcf.h"
#include "n3_mrc4_iq.h"
@SHIPPED@
#include "s2_quad_pi.h"
@SHIPPED_10@
#define PI2 6.283185307179586
#define NMAX (2048 * 400)
static uint32_t ring[NMAX * 2];
static int8_t iq[NMAX * 2];
static uint32_t rs = 1u;
static double rnd(void) { rs = rs * 1664525u + 1013904223u; return (rs >> 8) / 16777216.0; }
static double gauss(void) { return sqrt(-2.0 * log(rnd() + 1e-12)) * cos(PI2 * rnd()); }
static double amp[4] = { 40, 40, 40, 40 }, ph0[4] = { 0.3, 1.9, 4.0, 5.3 }, dci[4], dcq[4], hz[4], sigma;
static double nz[4] = { 1, 1, 1, 1 };         /* noise of each chain, x sigma */
/* amplitude of chain c over the run: 1 unless a test changes it */
static double (*env)(int c, double t);
static void h_at(int c, long n, double *re, double *im)
{
    const double t = n / 15.36e6, a = amp[c] * (env ? env(c, t) : 1.0), p = ph0[c] + PI2 * hz[c] * t;
    *re = a * cos(p); *im = a * sin(p);
}
static int8_t s8(double v) { v = floor(v + 0.5); return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v); }
/* an FM carrier with sync-like and picture-like parts, -2.4 to +3 MHz */
static void make(long n)
{
    double phi = 0.0, f = 0.0;
    int8_t *b = (int8_t *)ring;
    for (long k = 0; k < n; k++) {
        if (k % 40 == 0) f = (k % 976 < 72) ? -2.4e6 : -0.4e6 + 3.4e6 * rnd();
        phi += PI2 * f / 15.36e6;
        for (int c = 0; c < 4; c++) {
            double hr, hi;
            h_at(c, k, &hr, &hi);
            b[8 * k + 2 * c]     = s8(hr * cos(phi) - hi * sin(phi) + dci[c] + sigma * nz[c] * gauss());
            b[8 * k + 2 * c + 1] = s8(hr * sin(phi) + hi * cos(phi) + dcq[c] + sigma * nz[c] * gauss());
        }
    }
}
static int fastdc;      /* 1: the daemon runs the shipped detector (FM flag bit 18 clear) */
static int32_t half(const uint32_t *w, int c, int im) { return ((const int16_t *)w)[c + (c & 2) + 2 * im]; }
/* one job as run_iq_field_fm() does it, then the CP kernel's arithmetic; prints a JSON line */
static void job(long pos, uint32_t n, uint32_t mode)
{
    const uint32_t ma = quad_pi_probe(ring + 2 * pos, n, mode | ((mode & QUAD_PI_IQ) && !fastdc ? QUAD_PI_SLOW : 0u));
    n3_mrc4_state_t cp;
    cp.wr[0] = g_pi.w.par[4]; cp.wi[0] = g_pi.w.par[5]; cp.wr[1] = g_pi.w.par[6]; cp.wi[1] = g_pi.w.par[7];
    n3_mrc4_combine_15m_ref(&cp, ring + 2 * pos, iq + 2 * pos, n, g_pi.w.par);
    long clip = 0, peak = 0;
    for (long k = 2 * pos; k < 2 * (pos + (long)n); k++) {
        clip += iq[k] >= 127 || iq[k] <= -127;
        if (labs((long)iq[k]) > peak) peak = labs((long)iq[k]);
    }
    /* share of the ideal combining gain the weights reach at the middle of the job */
    double sr = 0, si = 0, hh = 0, ww = 0, m[4], ms = 0;
    for (int c = 0; c < 4; c++) {
        double hr, hi;
        const double wr = half(g_pi.w.par + 4, c, 0), wi = half(g_pi.w.par + 4, c, 1);
        h_at(c, pos + n / 2, &hr, &hi);
        sr += wr * hr - wi * hi; si += wr * hi + wi * hr;
        hh += hr * hr + hi * hi; ww += wr * wr + wi * wi;
        m[c] = sqrt(wr * wr + wi * wi); ms += m[c];
    }
    printf("{\"ma\":%u,\"gain\":%d,\"eff\":%.4f,\"clip\":%.5f,\"peak\":%ld,\"share\":[%.3f,%.3f,%.3f,%.3f],"
           "\"w\":[%d,%d,%d,%d,%d,%d,%d,%d],\"dc\":[%d,%d,%d,%d,%d,%d,%d,%d],\"id\":%u}\n",
           ma, g_pi.w.gain, (sr * sr + si * si) / (hh * ww + 1e-9), clip / (2.0 * n), peak,
           m[0] / (ms + 1e-9), m[1] / (ms + 1e-9), m[2] / (ms + 1e-9), m[3] / (ms + 1e-9),
           half(g_pi.w.par + 4, 0, 0), half(g_pi.w.par + 4, 1, 0), half(g_pi.w.par + 4, 2, 0), half(g_pi.w.par + 4, 3, 0),
           half(g_pi.w.par + 4, 0, 1), half(g_pi.w.par + 4, 1, 1), half(g_pi.w.par + 4, 2, 1), half(g_pi.w.par + 4, 3, 1),
           -half(g_pi.w.par, 0, 0), -half(g_pi.w.par, 1, 0), -half(g_pi.w.par, 2, 0), -half(g_pi.w.par, 3, 0),
           -half(g_pi.w.par, 0, 1), -half(g_pi.w.par, 1, 1), -half(g_pi.w.par, 2, 1), -half(g_pi.w.par, 3, 1), g_pi.w.id);
}
static void stream(uint32_t n, int jobs)      /* as a new stream starts: the 256-sample seed, then a cold job */
{
    make((long)n * jobs);
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    for (int j = 0; j < jobs; j++) job((long)n * j, n, QUAD_PI_IQ | (j ? 0u : QUAD_PI_COLD));
}
@BODY@
"""


def _between(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a) + len(end)]


# The 10 MHz QUAD probe as it was up to v0.6.2, frozen here: what the shared probe has to give at 10 MHz, bit for bit.
OLD_PROBE = r"""
static void old_dc_probe(const uint32_t *src, uint32_t n_samps,
                         int cold_seed, uint32_t out_dc[4], uint32_t *out_ma)
{
    uint32_t z[4][24];
    uint32_t n = dcf_count(n_samps, 80u);
    if (n > 24u) n = 24u;
    if (cold_seed) {
        uint32_t *zp = (uint32_t *)&g_qdc;
        for (uint32_t i = 0u; i < sizeof(g_qdc) / 4u; i++) zp[i] = 0u;
    }
    const uint32_t *p = src;
    uint32_t step = DCF_SHORT * 2u;
    for (uint32_t k = 0u; k < n; k++) {
        uint32_t ww[2];
#if defined(__ARM_FEATURE_DSP)
        __asm__("ldrd %0, %1, [%2]" : "=r"(ww[0]), "=r"(ww[1]) : "r"(p), "m"(*(const uint32_t (*)[2])p));
#else
        ww[0] = p[0]; ww[1] = p[1];
#endif
        const int8_t *b = (const int8_t *)ww;
        for (uint32_t c = 0u; c < 4u; c++) {
            z[c][k] = ((uint32_t)(uint16_t)(b[2u * c] * 16)) | ((uint32_t)(uint16_t)(b[2u * c + 1u] * 16) << 16);
        }
        p += step;
        step = (80u * 2u) - step;
    }
    int32_t dc[8];
    uint32_t max_ma = 0u;
    for (uint32_t c = 0u; c < 4u; c++) {
        const uint32_t d = dcf_fit(z[c], n, &g_qdc.dc_q10[2u * c], &g_qdc.dc_q10[2u * c + 1u],
                                   &g_qdc.ma[c], &g_qdc.idle[c]);
        dc[2u * c]      = ((int16_t)(d & 0xffffu) + 8) >> 4;
        dc[2u * c + 1u] = (((int32_t)d >> 16) + 8) >> 4;
        if (g_qdc.ma[c] > max_ma) max_ma = g_qdc.ma[c];
    }
    for (uint32_t w = 0u; w < 4u; w++) {
        const uint32_t c = 4u * (w >> 1) + (w & 1u);
        out_dc[w] = (uint32_t)(uint16_t)(-dc[c]) | ((uint32_t)(uint16_t)(-dc[c + 2u]) << 16);
    }
    *out_ma = max_ma;
}
"""

# Its state, and the shipped hook's 10 MHz probe, both cut from the hook source.
SHIPPED = _between(HOOK, "static struct {\n    int32_t  dc_q10[8];", "} g_qdc;\n") + OLD_PROBE
SHIPPED_10 = _between(HOOK, "static __attribute__((noinline)) uint32_t quad_dc_probe(", "\n}\n")


def _run(tmp_path: Path, body: str, *flags: str) -> list[dict]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("no host C compiler")
    c = tmp_path / "t.c"
    exe = tmp_path / "t.exe"
    c.write_text(HARNESS.replace("@SHIPPED@", SHIPPED).replace("@SHIPPED_10@", SHIPPED_10).replace("@BODY@", body), encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-attributes", "-Werror",
                    "-fsanitize=signed-integer-overflow,shift,bounds,integer-divide-by-zero",
                    "-fsanitize-undefined-trap-on-error", *flags, "-I", str(SRC), "-I", str(SRC / "sdr"), str(c), "-o", str(exe),
                    "-lm"], check=True, capture_output=True, text=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, f"trapped (overflow?) or failed: {r.returncode}"
    return [json.loads(line) for line in r.stdout.splitlines()]


@pytest.mark.parametrize("n", JOBS)
def test_weights_match_the_channel_from_the_first_job(tmp_path: Path, n: int) -> None:
    out = _run(tmp_path, "int main(void) { amp[0] = 12; amp[1] = 40; amp[2] = 25; amp[3] = 6; sigma = 1.0;"
                         f" stream({n}u, 12); return 0; }}", POWER)
    assert min(j["eff"] for j in out) > 0.98, [j["eff"] for j in out]
    assert out[0]["id"] == 0x31495051


@pytest.mark.parametrize("n", JOBS)
def test_weights_follow_a_rotating_phase(tmp_path: Path, n: int) -> None:
    """Chains turning against each other by up to 500 Hz: a fast flight with reflections."""
    out = _run(tmp_path, "int main(void) { hz[0] = 300; hz[1] = -200; hz[3] = 150; sigma = 3.0;"
                         f" stream({n}u, {204800 // n}); return 0; }}", POWER)
    assert min(j["eff"] for j in out) > 0.93
    assert sum(j["eff"] for j in out) / len(out) > 0.98


@both
def test_a_fading_strongest_chain_loses_weight(tmp_path: Path, flags: tuple, settle: int) -> None:
    out = _run(tmp_path, r"""
static double fade(int c, double t) { return c != 2 ? 1.0 : t < 0.004 ? 1.0 : t < 0.014 ? 1.0 - 0.098 * (t - 0.004) * 1000 : 0.02; }
int main(void) { amp[0] = amp[1] = amp[3] = 25; amp[2] = 60; env = fade; sigma = 2.0; stream(1024u, 260); return 0; }""", *flags)
    share = [j["share"][2] for j in out]
    assert share[20] > 0.38
    assert share[-1] < 0.06
    mid = share[60:210]                                     # the fade itself: down all the way, no bump up
    assert all(b < a + 0.03 for a, b in zip(mid, mid[5:]))
    assert min(j["eff"] for j in out[settle:]) > 0.96


def _snr(job: dict, amp: list[float], nz: list[float]) -> float:
    """Combined carrier / noise power, 1 = the best any weights can give (chains with noise nz, phases as in HARNESS)."""
    ph = (0.3, 1.9, 4.0, 5.3)
    w = [complex(job["w"][c], job["w"][c + 4]) for c in range(4)]
    s = sum(w[c] * amp[c] * complex(math.cos(ph[c]), math.sin(ph[c])) for c in range(4))
    n = sum(abs(w[c]) ** 2 * nz[c] ** 2 for c in range(4))
    return abs(s) ** 2 / n / sum((a / b) ** 2 for a, b in zip(amp, nz))


# The four situations below come from the tests of feat/quad4r-tracking-decode, put to this combiner.

@pytest.mark.parametrize("bad", range(4))
def test_a_loud_chain_with_nothing_but_noise_is_turned_down(tmp_path: Path, bad: int) -> None:
    """Noise of 40 codes a component, twice the power of the three 40-code carriers."""
    out = _run(tmp_path, f"int main(void) {{ sigma = 4.0; amp[{bad}] = 0; nz[{bad}] = 10; stream(2048u, 150); return 0; }}", POWER)
    assert max(j["share"][bad] for j in out[50:]) < 0.08
    amp, nz = [40.0] * 4, [1.0] * 4
    amp[bad], nz[bad] = 0.0, 10.0
    tail = [_snr(j, amp, nz) for j in out[50:]]
    assert sum(tail) / len(tail) > 0.85, sum(tail) / len(tail)


@pytest.mark.parametrize("n", [512, 2048])
def test_a_noisy_chain_with_the_strongest_carrier_does_not_lead(tmp_path: Path, n: int) -> None:
    out = _run(tmp_path, f"int main(void) {{ sigma = 3.0; amp[1] = 60; nz[1] = 7; stream({n}u, 160); return 0; }}", POWER)
    tail = [_snr(j, [40, 60, 40, 40], [1, 7, 1, 1]) for j in out[60:]]
    assert sum(tail) / len(tail) > 0.85, sum(tail) / len(tail)


@pytest.mark.parametrize("sigma", [2, 3, 4, 6])
@pytest.mark.parametrize("kind", ["silent", "stuck", "quiet"])
def test_a_chain_without_any_noise_does_not_silence_the_others(tmp_path: Path, kind: str, sigma: int) -> None:
    """It has the lowest noise of all. The factor of the live chains must not reach 0: that lost the whole signal."""
    nz = 1 / sigma if kind == "quiet" else 0.0
    dc = "dci[3] = dcq[3] = 127;" if kind == "stuck" else ""
    out = _run(tmp_path, f"int main(void) {{ sigma = {sigma}; amp[3] = 0; nz[3] = {nz}; {dc} stream(2048u, 380); return 0; }}", POWER)
    snr = [_snr(j, [40, 40, 40, 0], [1, 1, 1, nz or 0.01]) for j in out[1:]]
    assert min(snr) > 0.85 and sum(snr) / len(snr) > 0.98, (min(snr), sum(snr) / len(snr))


def test_chains_alike_keep_the_full_gain_of_all_four(tmp_path: Path) -> None:
    """The noise estimate itself is noisy: 2x between chains is taken as alike."""
    out = _run(tmp_path, "int main(void) { sigma = 5.0; stream(2048u, 200); return 0; }", POWER)
    eff = [j["eff"] for j in out]
    assert min(eff) > 0.95 and sum(eff) / len(eff) > 0.985


@both
def test_eight_to_one_paths_keep_their_ratio(tmp_path: Path, flags: tuple, settle: int) -> None:
    out = _run(tmp_path, "int main(void) { amp[0] = 80; amp[1] = 10; amp[2] = amp[3] = 0; stream(2048u, 20); return 0; }", *flags)
    for j in out[max(settle, 1):]:
        assert 6.5 < j["share"][0] / j["share"][1] < 9.5, j["share"]


def test_the_strongest_of_two_rising_chains_wins(tmp_path: Path) -> None:
    out = _run(tmp_path, r"""
static double up(int c, double t) { return c == 0 ? 0.25 : c == 3 ? 0.0 : t < 0.004 ? 0.0 : c == 1 ? 1.6 : 1.8; }
int main(void) { env = up; sigma = 1.0; stream(2048u, 60); return 0; }""", POWER)
    assert out[20]["share"][0] > 0.6
    for j in out[34:]:
        assert j["share"][2] == max(j["share"]) and j["eff"] > 0.97


def test_a_quarter_turn_of_one_path_is_followed(tmp_path: Path) -> None:
    out = _run(tmp_path, r"""
int main(void) { static uint32_t old[2 * 20 * 2048];
    amp[0] = 60; amp[1] = 40; amp[2] = amp[3] = 0; sigma = 1.0; make(2048l * 40); memcpy(old, ring, sizeof old);
    ph0[1] += PI2 / 4; rs = 1u; make(2048l * 40); memcpy(ring, old, sizeof old);
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    for (int j = 0; j < 40; j++) job(2048l * j, 2048u, QUAD_PI_IQ | (j ? 0u : QUAD_PI_COLD));
    return 0; }""", POWER)
    # From the first job after it. Not 1: a dead chain reads 2.6x less noisy than one with a carrier, just past the 2x
    # dead zone, so the live chains are turned down a little, unevenly. It costs 0.1 dB.
    assert min(j["eff"] for j in out[21:]) > 0.96


@pytest.mark.parametrize("dead", ["amp[1] = 0;", "amp[0] = 0; amp[1] = 0;"])
@pytest.mark.parametrize("noise", [0.0, 4.0])
def test_a_dead_or_noise_only_chain_gets_little_weight(tmp_path: Path, dead: str, noise: float) -> None:
    out = _run(tmp_path, f"int main(void) {{ {dead} sigma = {noise}; stream(2048u, 60); return 0; }}")
    tail = out[4:]
    assert sum(j["share"][1] for j in tail) / len(tail) < (0.08 if noise else 0.01)
    assert min(j["eff"] for j in tail) > 0.93


def test_no_signal_at_all_stays_bounded_and_recovers(tmp_path: Path) -> None:
    out = _run(tmp_path, r"""
static double gap(int c, double t) { (void)c; return t > 0.004 && t < 0.010 ? 0.0 : 1.0; }
int main(void) { sigma = 5.0; env = gap; stream(2048u, 120);
                 sigma = 0.0; env = 0; for (int c = 0; c < 4; c++) amp[c] = 0;
                 memset(&g_pi, 0, sizeof g_pi); memset(&g_qdc, 0, sizeof g_qdc);
                 stream(2048u, 40); return 0; }""", POWER)
    assert all(0 < j["gain"] <= 1024 and max(map(abs, j["w"])) <= 1024 for j in out)
    assert min(j["eff"] for j in out[78:120]) > 0.95        # second job after the gap onwards
    assert all(j["peak"] == 0 for j in out[120:])


@both
@pytest.mark.parametrize("mode", ["QUAD_PI_IQ", "0u"])
@pytest.mark.parametrize("dc", [-73, 95])
@pytest.mark.parametrize("a", [10, 20])
def test_a_static_dc_larger_than_the_carrier_is_found_at_once(tmp_path: Path, flags: tuple, settle: int, mode: str, dc: int, a: int) -> None:
    """One chain with a DC of 3.6 to 9.5 carrier radii: the first job has it, in coherent I/Q and in mode 7."""
    out = _run(tmp_path, f"""
int main(void) {{ for (int c = 0; c < 4; c++) amp[c] = {a}; dcq[1] = {dc}; dci[1] = 11; sigma = 0.6; make(2048 * 16);
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    for (int j = 0; j < 16; j++) job(2048 * j, 2048u, ({mode}) | (j ? 0u : QUAD_PI_COLD));
    return 0; }}""", *flags)
    for j in out:
        assert abs(j["dc"][5] - dc) <= 3 and abs(j["dc"][1] - 11) <= 3, j["dc"]
        assert abs(j["ma"] - 10.19 * a) < 0.15 * 10.19 * a    # 16 x (2 / pi) x radius, as the gain loop reads it
    if mode == "QUAD_PI_IQ":
        assert min(j["eff"] for j in out[settle:]) > 0.98


@both
@pytest.mark.parametrize("db,least,most", [(6, 10, 25), (10, 25, 40), (12, 30, 45)])
def test_the_scale_recovers_from_a_drop_as_slowly_as_the_header_says(tmp_path: Path, flags: tuple, settle: int, db: int, least: int, most: int) -> None:
    """The held peak falls 0.27 dB a job and sets the pace, not the 1 dB step of the scale."""
    out = _run(tmp_path, f"""
static double drop(int c, double t) {{ (void)c; return t < 0.008 ? 1.0 : {10 ** (-db / 20):.5f}; }}
int main(void) {{ for (int c = 0; c < 4; c++) amp[c] = 80; env = drop; sigma = 0.5; stream(2048u, 160); return 0; }}""", *flags)
    refill = next(i for i in range(62, 160) if out[i]["peak"] >= 84 or out[i]["gain"] == 1024) - 60
    assert least <= refill <= most, refill


@both
@pytest.mark.parametrize("n", [512, 972, 1200, 1600])
def test_a_reseed_on_a_standing_carrier_keeps_the_dc(tmp_path: Path, flags: tuple, settle: int, n: int) -> None:
    """A gain change inside a flat line at the receive centre: all probes are one point of the circle, and their mean is
    that point, not the DC. Taken as the DC it would remove the carrier from the I/Q of this job."""
    out = _run(tmp_path, f"""
int main(void) {{
    const long at = 40l * {n};
    dci[1] = 24; dcq[3] = -15; sigma = 1.0; make(at + 6l * {n});
    int8_t *const b = (int8_t *)ring;
    for (long k = at; k < at + {n}; k++) for (int c = 0; c < 4; c++) {{
        b[8 * k + 2 * c]     = s8(amp[c] * cos(ph0[c] + 0.7) + dci[c] + sigma * gauss());
        b[8 * k + 2 * c + 1] = s8(amp[c] * sin(ph0[c] + 0.7) + dcq[c] + sigma * gauss());
    }}
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    for (int j = 0; j < 46; j++) job({n}l * j, {n}u, QUAD_PI_IQ | (j == 0 || j == 40 ? QUAD_PI_COLD : 0u));
    return 0; }}""", *flags)
    want = [0, 24, 0, 0, 0, 0, 0, -15]
    for j in out[36:]:
        assert max(abs(a - b) for a, b in zip(j["dc"], want)) <= 5, j["dc"]
        assert j["peak"] > 60 and j["eff"] > 0.95


def _gain_step(tmp_path: Path, n: int, before: int, after: int, dc0: int, dc1: int, fast: int, *flags: str) -> list[dict]:
    """20 jobs at one level and DC of ANT2, then a reseed on the other: 60 jobs, the step at job 20."""
    return _run(tmp_path, f"""
int main(void) {{
    static uint32_t old[2 * 20 * 2048];
    sigma = 1.0;
    for (int c = 0; c < 4; c++) amp[c] = {before};
    dcq[2] = {dc0}; make({n}l * 60); memcpy(old, ring, 8u * 20u * {n}u);
    for (int c = 0; c < 4; c++) amp[c] = {after};
    dcq[2] = {dc1}; make({n}l * 60); memcpy(ring, old, 8u * 20u * {n}u);
    fastdc = {fast};
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    for (int j = 0; j < 60; j++) job({n}l * j, {n}u, QUAD_PI_IQ | (j == 0 || j == 20 ? QUAD_PI_COLD : 0u));
    return 0; }}""", *flags)


@both
@pytest.mark.parametrize("n", [512, 1024, 2048])
@pytest.mark.parametrize("before,after", [(40, 28), (28, 40), (40, 20), (20, 40)])
def test_a_gain_step_gives_the_new_level_at_once_and_the_dc_soon(tmp_path: Path, flags: tuple, settle: int, n: int, before: int, after: int) -> None:
    """3 and 6 dB, with a static DC of one radius that scales along."""
    out = _gain_step(tmp_path, n, before, after, before, after, 0, *flags)
    assert abs(out[20]["ma"] - 10.19 * after) < 0.12 * 10.19 * after
    assert all(abs(j["dc"][6] - after) <= 4 for j in out[45:]), [j["dc"][6] for j in out[20:]]
    assert all(j["clip"] < 0.002 and j["eff"] > (0.95 if settle else 0.97) for j in out[20:])


@both
@pytest.mark.parametrize("n", [512, 1024, 2048])
@pytest.mark.parametrize("before,after,dc0,dc1", [(20, 20, -40, 50), (20, 20, -80, 80), (40, 14, -42, 42), (40, 14, -56, 56)])
def test_a_reseed_finds_a_dc_far_from_the_one_in_use(tmp_path: Path, flags: tuple, settle: int, n: int, before: int, after: int, dc0: int,
                                                     dc1: int) -> None:
    """4.5 to 8 radii: from the mean at once, or after 4 jobs in which the fit found nothing (gain step down, where the
    old envelope says that the DC in use is still near)."""
    out = _gain_step(tmp_path, n, before, after, dc0, dc1, 1, *flags)
    assert all(abs(j["dc"][6] - dc1) <= 4 for j in out[26:]), [j["dc"][6] for j in out[20:]]
    if before == after:
        assert abs(out[20]["dc"][6] - dc1) <= 4


@both
def test_mixed_job_lengths(tmp_path: Path, flags: tuple, settle: int) -> None:
    """The read loop takes any backlog over 512 samples once the CP is free, so jobs come in every length up to 2048
    (tails and ring ends are shorter still). Fading, turning chains, DC steps and noise with random lengths."""
    out = _run(tmp_path, r"""
static double fade(int c, double t) { return c == 2 ? 0.55 + 0.45 * cos(PI2 * 60 * t) : c == 0 ? 0.7 + 0.3 * sin(PI2 * 90 * t) : 1.0; }
int main(void) {
    hz[0] = 150; hz[1] = -100; hz[3] = 80; env = fade; sigma = 3.0; dci[1] = 40; make(700000);
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    long pos = 0; uint32_t r = 7u, left = 4096u;
    for (int j = 0; pos < 690000; j++) {
        r = r * 1664525u + 1013904223u;
        uint32_t n = 512u + ((r >> 12) % 1537u);
        if (n > left) n = left;                              /* a job never crosses its 4096-sample TX slot */
        n &= ~3u;
        if (n) job(pos, n, QUAD_PI_IQ | (j == 0));
        pos += n; left -= n; if (left < 4u) left = 4096u;
    }
    return 0; }""", *flags)
    assert len(out) > 500
    eff = [j["eff"] for j in out[settle:]]
    assert min(eff) > 0.85 and sum(eff) / len(eff) > 0.98
    assert sum(j["clip"] for j in out) / len(out) < 0.002
    assert max(abs(j["dc"][1] - 40) for j in out) <= 5
    assert min(j["peak"] for j in out) > 45


def test_the_shipped_seed_finds_no_dc_and_the_variant_does(tmp_path: Path) -> None:
    """The fault this fixes: 256 samples give the shipped probe 8 probes, dcf_fit() wants more and returns 0."""
    out = _run(tmp_path, r"""
int main(void) { for (int c = 0; c < 4; c++) amp[c] = 20; dcq[1] = -73; make(4096);
    uint32_t dc[4], ma;
    old_dc_probe(ring, 256u, 1, dc, &ma);
    printf("{\"dc\":%d,\"ma\":%u}\n", -((int32_t)dc[1] >> 16), ma);
    ma = quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    printf("{\"dc\":%d,\"ma\":%u}\n", -((int32_t)g_pi.w.par[1] >> 16), ma);
    return 0; }""")
    assert out[0] == {"dc": 0, "ma": 0}
    assert abs(out[1]["dc"] + 73) <= 3 and 160 < out[1]["ma"] < 250


@both
def test_level_steps_up_and_down(tmp_path: Path, flags: tuple, settle: int) -> None:
    out = _run(tmp_path, r"""
static double steps(int c, double t) { (void)c; return t < 0.008 ? 0.25 : t < 0.016 ? 1.0 : 0.25; }
int main(void) { for (int c = 0; c < 4; c++) amp[c] = 60; env = steps; sigma = 0.5; stream(2048u, 180); return 0; }""", *flags)
    up, down = 60, 120                                      # both steps fall on a job edge
    assert all(j["clip"] < 0.002 for j in out)
    assert 50 <= out[up - 1]["peak"] <= 80 and 85 <= out[up]["peak"] <= 127 and out[up]["gain"] < out[up - 1]["gain"]
    # after the drop the scale climbs in steps of 1 dB as the held peak fades
    assert out[down]["gain"] == out[down - 1]["gain"] and out[-1]["gain"] == out[up - 1]["gain"] == 1024
    assert all(b["gain"] <= a["gain"] * 1.13 + 1 for a, b in zip(out[down:], out[down + 1:]))
    assert min(j["eff"] for j in out[settle:]) > (0.88 if settle else 0.98)     # 0.89 in the job with the step up


@both
@pytest.mark.parametrize("a,noise", [(40, 0.0), (40, 7.0), (90, 0.0), (90, 10.0), (8, 1.0)])
def test_a_still_scene_keeps_one_scale_and_fills_int8(tmp_path: Path, flags: tuple, settle: int, a: int, noise: float) -> None:
    out = _run(tmp_path, f"int main(void) {{ for (int c = 0; c < 4; c++) amp[c] = {a}; dci[0] = 9; sigma = {noise};"
                         " stream(2048u, 300); return 0; }", *flags)
    gains = [j["gain"] for j in out[8:]]
    assert sum(x != y for x, y in zip(gains, gains[1:])) <= 4
    assert sum(j["clip"] for j in out) / len(out) < 0.002    # at most 0.2 % of the int8 values at the rail
    if a >= 40:
        assert min(j["peak"] for j in out) >= 85


@both
def test_full_scale_input_stays_inside_the_integers(tmp_path: Path, flags: tuple, settle: int) -> None:
    """Rails, alternating rails (the longest chords), all chains in phase, random bytes: traps on overflow."""
    out = _run(tmp_path, r"""
int main(void) {
    int8_t *b = (int8_t *)ring;
    for (int k = 0; k < 4; k++) {
        for (int p = 0; p < 5; p++) {
            const uint32_t n = 256u << k;
            for (long i = 0; i < 8l * (long)n * 8; i++) {
                const long smp = i >> 3;
                const long pair = smp % (n / 12u);          /* first probe of a pair at one rail, second at the other */
                b[i] = p == 0 ? 127 : p == 1 ? -128 : p == 2 ? (int8_t)(pair < 4 ? 127 : -128)
                     : p == 3 ? (int8_t)((smp / 700) & 1 ? 127 : -128) : (int8_t)(rnd() * 256);
            }
            memset(&g_pi, 0, sizeof g_pi);
            for (int j = 0; j < 8; j++) job((long)n * j, n, QUAD_PI_IQ | (j == 0 || j == 5 ? QUAD_PI_COLD : 0u));
            /* a DC word as far off as dcf_pack() allows */
            for (int c = 0; c < 4; c++) g_pi.w.dc[c] = 0xf000f000u;
            for (int j = 0; j < 3; j++) { uint32_t z[QUAD_PI_ROWS][24]; for (int i = 0; i < 96; i++) z[i / 24][i % 24] = 0x07f007f0u;
#ifdef QUAD_PI_LS
                                          n3_mrc4_ls_update(&g_pi.w, &g_pi.ls, z, 0u); }
#else
                                          n3_mrc4_pi_update(&g_pi.w, z, g_pi.noise); }
#endif
        }
    }
    return 0; }""", *flags)
    assert len(out) == 4 * 5 * 8
    for j in out:
        assert max(map(abs, j["w"])) <= 1024
        # the CP kernel: sum of w x (sample + DC word) in 32 bits, DC words int16
        assert sum(map(abs, j["w"])) * 384 < 2**31 and max(map(abs, j["dc"])) <= 256


@both
def test_short_jobs_keep_the_state_and_pass_the_cold_seed_on(tmp_path: Path, flags: tuple, settle: int) -> None:
    out = _run(tmp_path, r"""
int main(void) { for (int c = 0; c < 4; c++) amp[c] = 15;
    dcq[3] = 60; make(16384); stream(2048u, 2);
    for (uint32_t n = 4u; n <= 104u; n += 20u) job(4096, n, QUAD_PI_IQ);
    dcq[3] = -60; make(16384);
    for (uint32_t n = 4u; n <= 104u; n += 20u) job(4096, n, QUAD_PI_IQ | QUAD_PI_COLD);
    job(4200, 108u, QUAD_PI_IQ);                             /* first job long enough: cold without being told */
    return 0; }""", *flags)
    ref = out[1]
    for j in out[2:14]:
        assert (j["w"], j["dc"], j["gain"], j["ma"]) == (ref["w"], ref["dc"], ref["gain"], ref["ma"])
    assert abs(out[1]["dc"][7] - 60) <= 4 and abs(out[14]["dc"][7] + 60) <= 6 and out[14]["eff"] > 0.95


def test_mode_7_is_the_shipped_probe_apart_from_the_cold_seed(tmp_path: Path) -> None:
    out = _run(tmp_path, r"""
int main(void) { long pos = 0; int bad = 0, jobs = 0;
    amp[0] = 9; amp[1] = 70; hz[1] = 90; dci[2] = 20; sigma = 4.0; make(300000);
    (void)quad_pi_probe(ring, 2048u, QUAD_PI_COLD);
    while (pos < 290000) {
        const uint32_t n = jobs % 3 ? 2048u : 4u + 4u * (uint32_t)(rnd() * 511);
        uint32_t dc[4], ma;
        const __typeof__(g_qdc) before = g_qdc;
        const uint32_t mine = quad_pi_probe(ring + 2 * pos, n, 0u);
        const __typeof__(g_qdc) after = g_qdc;
        g_qdc = before;
        old_dc_probe(ring + 2 * pos, n, 0, dc, &ma);
        bad += ma != mine || memcmp(dc, g_pi.w.par, 16) || memcmp(&after, &g_qdc, sizeof g_qdc);
        jobs++; pos += n;
    }
    printf("{\"bad\":%d,\"jobs\":%d}\n", bad, jobs); return 0; }""")
    assert out[0]["bad"] == 0 and out[0]["jobs"] > 150


def test_the_shipped_hook_probes_10_mhz_as_before(tmp_path: Path) -> None:
    """quad_dc_probe() of the shipped hook runs on the shared probe now. Same DC words, same level for the gain loop and
    same state as the frozen old probe for any job length, with cold seeds in between, whatever a 20 MHz stream left in
    g_pi, and also right after the 256-sample seed."""
    out = _run(tmp_path, r"""
int main(void) { long pos = 0; int bad = 0, jobs = 0, colds = 0, found = 0;
    amp[0] = 9; amp[1] = 70; hz[1] = 90; dci[2] = 20; dcq[1] = -30; sigma = 4.0; make(300000);
    job(0, 2048u, QUAD_PI_IQ | QUAD_PI_COLD);                    /* leftovers of a stream with the fast weights */
    while (pos < 290000) {
        const uint32_t cold = jobs == 0 || jobs % 17 == 5, n = cold ? 256u : jobs % 3 ? 2048u : 4u + 4u * (uint32_t)(rnd() * 511);
        uint32_t dc[4], ma;
        const __typeof__(g_qdc) before = g_qdc;
        const uint32_t mine = quad_dc_probe(ring + 2 * pos, n, cold);
        const __typeof__(g_qdc) after = g_qdc;
        g_qdc = before;
        old_dc_probe(ring + 2 * pos, n, (int)cold, dc, &ma);
        bad += ma != mine || memcmp(dc, g_pi.w.par, 16) || memcmp(&after, &g_qdc, sizeof g_qdc);
        found += labs((long)((int32_t)dc[1] >> 16) - 30) < 8; colds += cold; jobs++; pos += n;
    }
    printf("{\"bad\":%d,\"jobs\":%d,\"colds\":%d,\"found\":%d}\n", bad, jobs, colds, found); return 0; }""")[-1]
    assert out["bad"] == 0 and out["jobs"] > 150 and out["colds"] > 8 and out["found"] > 100
    # and the weights of 10 MHz stay those of sdr/n3_mrc4_iq.h, behind that DC
    assert re.search(r"else \{\s+qma = quad_dc_probe\(chunk_src, take, g_cp_need_reseed\);[^}]*"
                     r"if \(iq_out\) mrc4_iq_weights\(chunk_src, take, qdc, 0\);\s+\}", HOOK)
    assert "else init_mean_abs = quad_dc_probe(psrc, 256u, 1u);" in HOOK


def test_an_empty_chain_does_not_set_the_noise_floor(tmp_path: Path) -> None:
    """DUAL at 20 MHz: RX0 and RX1 are empty. With zeros there or a last bit that toggles, the two live chains keep the
    weights, also after a gain step down."""
    body = r"""
static double drop(int c, double t) { (void)c; return t < 0.004 ? 1.0 : 0.5; }
int main(void) { amp[0] = amp[1] = 0; amp[2] = 9; amp[3] = 6; sigma = 1.6; nz[0] = nz[1] = 0; env = drop;
    make(2048 * 80);
    int8_t *b = (int8_t *)ring;
    for (long k = 0; k < 2048 * 80; k++) for (int i = 0; i < 4; i++) b[8 * k + i] = @LSB@ ? (int8_t)-(rnd() < 0.5) : 0;
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD | QUAD_PI_X2);
    for (int j = 0; j < 80; j++) job(2048l * j, 2048u, QUAD_PI_X2 | QUAD_PI_IQ | (j == 0 || j == 30 ? QUAD_PI_COLD : 0u));
    return 0; }"""
    for lsb in "01":
        out = _run(tmp_path, body.replace("@LSB@", lsb), POWER)
        tail = out[10:30] + out[45:]
        assert sum(j["share"][0] + j["share"][1] for j in tail) / len(tail) < 0.01, lsb      # 0.000; 0.06 without the rule
        assert sum(j["eff"] for j in tail) / len(tail) > 0.9, lsb


def test_faint_chains_are_still_rated_by_their_noise(tmp_path: Path) -> None:
    """All four under 1.5 codes: none of them is empty, and the noisy one is turned down as at any other level."""
    out = _run(tmp_path, """int main(void) { amp[0] = amp[1] = amp[2] = 1.3; amp[3] = 0.3; sigma = 0.3; nz[3] = 5;
        stream(2048u, 200); return 0; }""", POWER)
    tail = out[60:]
    assert max(j["ma"] for j in tail) < 24
    assert sum(j["share"][3] for j in tail) / len(tail) < 0.2      # 0.11; 0.35 with every faint chain taken as empty


@pytest.mark.parametrize("carrier,noise,faint,floor", [
    (0, 8, 2.2, 0.8), (0, 20, 2.2, 0.65), (8, 8, 2.2, 0.6), (12, 3, 2.2, 0.55),      # 0.00 to 0.15 with a limit of 24
    (0, 8, 1.5, 0.65), (8, 8, 1.5, 0.35), (12, 3, 1.5, 0.52)])                       # 0.38, 0.24, 0.49 with one of 12
def test_live_chains_are_not_empty_beside_a_loud_noisy_one(tmp_path: Path, carrier: int, noise: int, faint: float,
                                                           floor: float) -> None:
    """10 MHz. The gain follows the loud chain, so the three with the clean carrier sit at a few codes. Taken as empty
    they would leave the sum to the noise. The floors are 0.05 to 0.1 under what the weights without the rule reach."""
    got = []
    for seed in (1, 7, 99):
        out = _run(tmp_path, f"""int main(void) {{ rs = {seed}; amp[0] = {carrier}; amp[1] = amp[2] = amp[3] = {faint};
            sigma = 0.4; nz[0] = {noise / 0.4}; stream(2048u, 200); return 0; }}""", POWER)
        got += [_snr(j, [carrier, faint, faint, faint], [noise / 0.4, 1, 1, 1]) for j in out[80:]]
    assert sum(got) / len(got) > floor, sum(got) / len(got)


def test_the_empty_rule_is_for_20_mhz_only() -> None:
    header = (SRC / "s2_quad_pi.h").read_text(encoding="utf-8")
    assert "((mode & QUAD_PI_X2) && ma < QUAD_PI_EMPTY && ma * 4u < max_ma) ? 1 << 30" in header
    assert header.count("QUAD_PI_EMPTY &&") == 1 and "#define QUAD_PI_EMPTY 12u" in header


def test_a_new_stream_starts_from_equal_weights(tmp_path: Path) -> None:
    """The lines of the cold arm, from the hook: what the last stream left must not steer the first job of the next."""
    arm = _between(HOOK, "            g_cp_need_reseed = 1u;\n#if defined(ENABLE_CP_OFFLOAD) && !defined(TARGET_G3_1400)\n",
                   "#ifdef ODJI_QUAD_OLD_WEIGHTS\n")
    arm = arm[arm.index("TARGET_G3_1400)\n") + len("TARGET_G3_1400)\n"):arm.rindex("#ifdef")]
    out = _run(tmp_path, """int main(void) { sigma = 1.0; stream(2048u, 40); ph0[0] += 3.1; ph0[2] += 1.7;
""" + arm + """        stream(2048u, 4); return 0; }""", POWER)
    assert out[40]["eff"] > 0.995, out[40]                          # 0.983 from the old weights


def test_gain_loop_input_has_the_shipped_scale(tmp_path: Path) -> None:
    """*out_ma of the shipped probe against the variant's return value on the same ring, both modes."""
    out = _run(tmp_path, r"""
int main(void) { amp[2] = 75; dci[2] = 12; sigma = 2.0; make(2048 * 60);
    double a = 0, b = 0, c = 0;
    uint32_t dc[4], ma;
    for (int j = 0; j < 60; j++) { old_dc_probe(ring + 4096 * j, 2048u, j == 0, dc, &ma); if (j > 9) a += ma; }
    for (int j = 0; j < 60; j++) { ma = quad_pi_probe(ring + 4096 * j, 2048u, QUAD_PI_IQ | (j == 0)); if (j > 9) b += ma; }
    for (int j = 0; j < 60; j++) { ma = quad_pi_probe(ring + 4096 * j, 2048u, j == 0); if (j > 9) c += ma; }
    printf("{\"iq\":%.4f,\"m7\":%.4f}\n", b / a, c / a); return 0; }""")
    assert abs(out[0]["iq"] - 1) < 0.02 and abs(out[0]["m7"] - 1) < 0.005


def test_dc_words_are_slow_with_a_dead_band_or_fast_on_request(tmp_path: Path) -> None:
    body = r"""
int main(void) { sigma = 0.5; make(2048 * 60); fastdc = @F@;
    for (int j = 0; j < 60; j++) {
        if (j == 30) { dcq[0] = 14; make(2048 * 60); }
        job(2048l * j, 2048u, QUAD_PI_IQ | (j == 0));
    }
    return 0; }"""
    slow = [j["dc"][4] for j in _run(tmp_path, body.replace("@F@", "0"))]
    fast = [j["dc"][4] for j in _run(tmp_path, body.replace("@F@", "1"))]
    assert max(slow[:30]) - min(slow[:30]) <= 1 and slow[30] <= 2 and 3 <= slow[36] <= 8 and abs(slow[-1] - 14) <= 3
    assert abs(fast[31] - 14) <= 2


# ---------------------------------------------------------------- the hook itself

def _arm(tool: str) -> str:
    exe = shutil.which(f"arm-none-eabi-{tool}")
    if not exe:
        pytest.skip("arm-none-eabi-gcc not installed")
    return exe


def _link(tmp_path: Path, *flags: str) -> tuple[bytes, dict[str, int]]:
    """The command of build_hooks.ps1 for s2_ap_hook, into tmp_path."""
    gcc = _arm("gcc")
    ps = (SRC / "build_hooks.ps1").read_text(encoding="utf-8")
    common = re.findall(r"'(-[^']+)'", _between(ps, "$common = @(", "'-I'"))[:-1]
    assert "-Os" in common and "-nostdlib" in common
    elf, out = tmp_path / "h.elf", tmp_path / "h.bin"
    subprocess.run([gcc, *common, "-I", "device/analog-sdr/sdr", "-I", "device/analog-sdr", "-DENABLE_CP_OFFLOAD", *flags,
                    "-T", "device/analog-sdr/s2_ap_hook.ld", "device/analog-sdr/s2_ap_hook.c", "-o", str(elf)],
                   check=True, capture_output=True, cwd=ROOT)
    subprocess.run([_arm("objcopy"), "-O", "binary", str(elf), str(out)], check=True)
    nm = subprocess.run([_arm("nm"), str(elf)], check=True, capture_output=True, text=True).stdout
    return out.read_bytes(), {p[-1]: int(p[0], 16) for p in map(str.split, nm.splitlines()) if len(p) == 3}


def _needs_14_2() -> None:
    v = subprocess.run([_arm("gcc"), "-dumpversion"], capture_output=True, text=True, check=True).stdout.strip()
    if not v.startswith("14.2"):
        pytest.skip(f"the shipped hook comes from arm-none-eabi-gcc 14.2, this is {v}")


def test_default_build_is_the_shipped_hook(tmp_path: Path) -> None:
    _needs_14_2()
    blob, syms = _link(tmp_path)
    assert blob == PREBUILT.read_bytes() and len(blob) <= AP_ITCM
    assert not [s for s in syms if s.startswith("__aeabi_") or s in ("memcpy", "memset")]
    # one set of weights, for both bandwidths
    assert "odji_omc_hook" in syms and not [s for s in syms if s.startswith(("quad_dc_probe", "g_mrc4"))]
    # the address the header gives for the PC
    assert f"readmem {syms['g_pi']:x} 54 " in PROBE_H
    assert f"readmem {syms['g_pi'] + 0x78:x} 10 " in PROBE_H and f"w32 {syms['g_pi'] + 0x7c:x} 0 " in PROBE_H
    # what the bench reads there: the cycles of this one call, only in the build that has no noise estimate
    assert ("#ifdef QUAD_PI_LS\n                        const uint32_t pc = DWT_CYCCNT_REG - fit_c0;    /* report only */\n"
            "                        g_pi.cyc[0] = pc;\n                        if (pc > g_pi.cyc[1]) g_pi.cyc[1] = pc;\n"
            "#endif\n") in HOOK
    assert f"readmem {syms['g_pi'] + 0x8c:x} a4 " in PROBE_H
    assert syms["g_path_align"] == 0x61180420 and syms["g_diag"] == 0x61180000


def test_the_package_has_the_hook_with_the_new_weights() -> None:
    """Without the ARM compiler, as in CI. test_default_build_is_the_shipped_hook ties this file to the source."""
    assert hashlib.sha256(PREBUILT.read_bytes()).hexdigest() == "d6735267cd3be4216e509ffef67c7a290a30073c71c1863a0910d8a216417ad6"


def test_the_package_has_the_daemon_with_the_new_detector() -> None:
    """The one built when the detector still needed exp_iq_dc has the older detector as its default."""
    daemon = PREBUILT.with_name("s2_sdr_daemon").read_bytes()
    assert b"/no_iq_dc" in daemon and b"exp_iq_dc" not in daemon


def test_the_comparison_builds_still_link(tmp_path: Path) -> None:
    _needs_14_2()                                               # 3 bytes are free with the first: another compiler may need more
    blob, syms = _link(tmp_path, "-DODJI_QUAD_OLD_WEIGHTS")
    assert len(blob) <= AP_ITCM and "g_mrc4" in syms and "n3_mrc4_pi_update" in syms
    blob, syms = _link(tmp_path, POWER)
    assert len(blob) <= AP_ITCM and "g_mrc4" not in syms and "n3_mrc4_pi_update" in syms
    assert not [x for x in syms if x.startswith("n3_ls_")] and syms["g_pi"] == 0x61180970


def test_20_mhz_slots_give_the_same_words(tmp_path: Path) -> None:
    """QUAD_PI_X2: the probes of a 30.72 MSPS ring span the same time as at 15.36. A ring with every slot twice, read
    with the flag, must give the DC words, weights and level of the plain ring, job after job."""
    body = r"""
static uint32_t wide[2048 * 16];
int main(void) { sigma = 2.0; dci[0] = -3; dcq[0] = 3; dcq[1] = -40; make(2048 * 4);
    for (long k = 0; k < 2048 * 8; k++) { wide[2 * k] = ring[2 * (k >> 1)]; wide[2 * k + 1] = ring[2 * (k >> 1) + 1]; }
    const uint32_t len[4] = { 256u, 2048u, 1024u, 4096u };
    uint32_t w[2][4][8], ma[2][4];
    for (uint32_t x = 0u; x < 2u; x++) {
        memset(&g_pi, 0, sizeof g_pi); memset(&g_qdc, 0, sizeof g_qdc);
        for (int j = 0; j < 4; j++) {
            ma[x][j] = quad_pi_probe(x ? wide : ring, len[j], (j ? QUAD_PI_IQ | QUAD_PI_SLOW : QUAD_PI_COLD) | (x ? QUAD_PI_X2 : 0u));
            memcpy(w[x][j], g_pi.w.par, 32); }
    }
    int same = 1;
    for (int j = 0; j < 4; j++) same &= !memcmp(w[0][j], w[1][j], 32) && ma[0][j] == ma[1][j];
    printf("{\"same\":%d,\"ma\":%u}\n", same, ma[0][3]); return 0; }"""
    out = _run(tmp_path, body)
    assert out[0]["same"] == 1 and out[0]["ma"] > 200


def test_dc_follows_what_the_daemon_says_in_every_job(tmp_path: Path) -> None:
    """No word from the PC and no second build: .bss is cleared at every load of the hook, the request flag is not."""
    body = r"""
int main(void) { sigma = 0.5; make(2048 * 8);
    const uint32_t m[5] = { QUAD_PI_COLD, QUAD_PI_IQ | QUAD_PI_COLD, QUAD_PI_IQ | QUAD_PI_SLOW, QUAD_PI_IQ, 0u };
    for (int j = 0; j < 5; j++) { (void)quad_pi_probe(ring, 2048u, m[j]);
        printf("{\"fast\":%u,\"at\":%u}\n", g_pi.fast_dc, (unsigned)((char *)&g_pi.fast_dc - (char *)&g_pi)); }
    return 0; }"""
    assert _run(tmp_path, body) == [{"fast": f, "at": 80} for f in (1, 1, 0, 1, 1)]


@pytest.mark.parametrize("keep", [0x4, 0x8, 0x1, 0x2, 0xC])
@pytest.mark.parametrize("x2", [0, 1])
def test_a_chain_left_out_counts_for_nothing(tmp_path: Path, keep: int, x2: int) -> None:
    """The ring always has all four chains. With any content in the ones left out (loud signal, noise, a DC step or
    nothing) every word for the CP and the level for the gain loop must be the same, from the seed on, and the weight
    and DC of a chain left out are exactly 0."""
    body = r"""
static uint32_t wide[2048 * 2 * 2 * 12];
int main(void) {
    static uint32_t w[4][12][9];
    int zero = 1, same = 1, used = 1;
    for (int kind = 0; kind < 4; kind++) {
        rs = 1u; sigma = 2.0; make(2048L * 12);
        int8_t *b = (int8_t *)ring;
        for (long k = 0; k < 2048L * 12; k++) for (int c = 0; c < 4; c++) if (!(@KEEP@ >> c & 1)) for (int i = 0; i < 2; i++)
            b[8 * k + 2 * c + i] = kind == 0 ? 0 : kind == 1 ? (int8_t)(rnd() * 250 - 125) : kind == 2 ? (k > 9000 ? 90 : -90) : b[8 * k + 2 * c + i];
        const uint32_t *src = ring;
        if (@X2@) { for (long k = 0; k < 2048L * 24; k++) { wide[2 * k] = ring[2 * (k >> 1)]; wide[2 * k + 1] = ring[2 * (k >> 1) + 1]; } src = wide; }
        const uint32_t m = (16u * (15u & ~@KEEP@u)) | (@X2@ ? QUAD_PI_X2 : 0u);
        memset(&g_pi, 0, sizeof g_pi); memset(&g_qdc, 0, sizeof g_qdc);
        uint32_t seed = quad_pi_probe(src, 256u, QUAD_PI_COLD | m);
        for (int j = 0; j < 12; j++) {
            w[kind][j][8] = quad_pi_probe(src + 2 * 2048 * j * (1 + @X2@), 2048u, QUAD_PI_IQ | QUAD_PI_SLOW | (j ? 0u : QUAD_PI_COLD) | m) + (seed << 16);
            memcpy(w[kind][j], g_pi.w.par, 32);
            for (int c = 0; c < 4; c++) {
                const int any = half(g_pi.w.par + 4, c, 0) || half(g_pi.w.par + 4, c, 1);
                if (@KEEP@ >> c & 1) used &= any;
                else zero &= !any && !half(g_pi.w.par, c, 0) && !half(g_pi.w.par, c, 1);
            }
        }
        same &= !memcmp(w[kind], w[0], sizeof w[0]);
    }
    printf("{\"same\":%d,\"zero\":%d,\"used\":%d,\"ma\":%u}\n", same, zero, used, w[0][11][8] & 0xffffu); return 0; }"""
    out = _run(tmp_path, body.replace("@KEEP@", str(keep)).replace("@X2@", str(x2)))[0]
    assert out["same"] == out["zero"] == out["used"] == 1 and out["ma"] > 200


@both
def test_another_antenna_setting_starts_clean_in_the_running_stream(tmp_path: Path, flags: tuple, settle: int) -> None:
    """QUAD -> DUAL -> one antenna -> QUAD with no new DMA start: the first job after each change has the full weights of
    its own chains, 0 on the others, and QUAD comes back as good as at a cold start."""
    body = r"""
int main(void) { sigma = 2.0; amp[1] = 20; dci[1] = 30; make(2048L * 80);
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    const uint32_t m[4] = { 0u, 0x30u, 0xb0u, 0u };
    for (int j = 0; j < 80; j++) job(2048L * j, 2048u, QUAD_PI_IQ | (j ? 0u : QUAD_PI_COLD) | m[j / 20]);
    return 0; }"""
    out = _run(tmp_path, body, *flags)
    assert all(j["eff"] > 0.97 for j in out[settle:20] + out[60 + settle:])
    for j in out[20 + settle:40]:
        assert j["share"][:2] == [0, 0] and 0.4 < j["share"][2] < 0.6
    for j in out[40:60]:
        assert j["share"] == [0, 0, 1, 0]
    assert all(j["peak"] >= 60 and j["clip"] < 0.01 for j in out)      # the scale is found again in the same job


@both
@pytest.mark.parametrize("change", ["dci[2] = 30; dcq[2] = -30;", "nz[2] = 1;"])
def test_a_chain_that_comes_back_does_not_use_what_was_known_before(tmp_path: Path, flags: tuple, settle: int, change: str) -> None:
    """ANT2 is left out while its DC (weak carrier, DC far outside the circle) or its noise changes. The first job with it
    again must have its DC right and its full weight."""
    body = r"""
int main(void) { for (int c = 0; c < 4; c++) amp[c] = 8; sigma = 0.7; nz[2] = @NOISE@; make(2048L * 220);
    (void)quad_pi_probe(ring, 256u, QUAD_PI_COLD);
    for (int j = 0; j < 220; j++) (void)quad_pi_probe(ring + 4096L * j, 2048u,
        QUAD_PI_IQ | QUAD_PI_SLOW | (j ? 0u : QUAD_PI_COLD) | (j < 20 ? 0u : 0x40u));
    @CHANGE@ make(2048L * 16);
    for (int j = 0; j < 16; j++) job(2048L * j, 2048u, QUAD_PI_IQ);
    return 0; }"""
    dc = 30 if "dci" in change else 0
    out = _run(tmp_path, body.replace("@NOISE@", "1" if dc else "8").replace("@CHANGE@", change), *flags)
    for k, j in enumerate(out):
        assert abs(j["dc"][2] - dc) <= 1 and abs(j["dc"][6] + dc) <= 1, j
        assert k < settle or j["eff"] > 0.95, j


def test_nothing_received_gives_no_weight_to_a_chain_left_out(tmp_path: Path) -> None:
    """Without a difference between the probes the weights stay as they start: equal on the chains in use only."""
    body = r"""
int main(void) { memset(ring, 0, sizeof ring);
    for (long k = 0; k < 2048L * 3; k++) ((int8_t *)ring)[8 * k] = (int8_t)(k * 37);
    for (int j = 0; j < 3; j++) job(2048L * j, 2048u, QUAD_PI_IQ | (j ? 0u : QUAD_PI_COLD) | 0x30u);
    return 0; }"""
    for j in _run(tmp_path, body):
        assert j["w"][0] == j["w"][1] == j["w"][4] == j["w"][5] == 0 and j["w"][2] == j["w"][3] != 0


def test_the_hook_says_that_it_can_leave_chains_out() -> None:
    """Daemon and hook mean the same bits, the ring chains are named in the same order, and the comparison build, which
    has no room for it, does not report the capability."""
    daemon = (SRC / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
    offload = (SRC / "sdr" / "s2_cp_offload.h").read_text(encoding="utf-8")
    cap = [re.search(r"#define ODJI_CAP_CHAIN_DROP\s+\(1u << (\d+)\)", t) for t in (daemon, offload)]
    assert cap[0] and cap[1] and cap[0][1] == cap[1][1] == "9"
    shift = re.search(r"#define FM_FLG_DROP_SHIFT (\d+)u", daemon)
    drop = re.search(r"#define QUAD_PI_DROP 0x(\w+)u", PROBE_H)
    assert shift and drop and (0xF << int(shift[1])) >> 16 == int(drop[1], 16)
    caps = HOOK[HOOK.index("static uint32_t hook_caps(void)"):]
    caps = caps[:caps.index("\n}\n")]
    new, old = caps[caps.index("#ifndef ODJI_QUAD_OLD_WEIGHTS"):].split("#else")[:2]
    assert "ODJI_CAP_CHAIN_DROP" in new and "ODJI_CAP_CHAIN_DROP" not in old
    # ANT2, ANT3, RX0, RX1, DUAL as chains of the ring (RX0, RX1, ANT2, ANT3)
    assert "run[5] = { 0x4u, 0x8u, 0x1u, 0x2u, 0xcu }" in daemon
    # another set of chains is no other ring: the DMA stays warm
    key = HOOK[HOOK.index("const uint32_t warm_key "):]
    assert "flags" not in key[:key.index(";")]


def test_daemon_and_hook_mean_the_same_flag_bit() -> None:
    daemon = (SRC / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
    bit = re.search(r"#define FM_FLG_A55_DC\s+\(1u << (\d+)\)", daemon)
    slow = re.search(r"#define QUAD_PI_SLOW (\d+)u", PROBE_H)
    assert bit and slow and (1 << int(bit[1])) >> 16 == int(slow[1])
    assert "(iq_out ? QUAD_PI_IQ | ((flags >> 16) & (QUAD_PI_SLOW | QUAD_PI_DROP | QUAD_PI_REQ)) : 0u)" in HOOK
    assert "(iq_out ? (flags >> 16) & QUAD_PI_DROP : 0u)" in HOOK       # the seed: level of the chains in use
    # request and detector follow the same condition, and only for I/Q
    assert "if ((fm_flags & FM_FLG_IQ_OUT) && IQ_DC_ACTIVE()) fm_flags |= FM_FLG_A55_DC;" in daemon
    assert "const int dc = iq && IQ_DC_ACTIVE();" in daemon
    # nothing else reads that bit: every other use of the word is one of these masks
    body = HOOK[HOOK.index("const int wait_win      = (flags & 1u)"):]
    used = set(re.findall(r"flags & (\w+)", body[:body.index("\n}\n")]))
    assert used == {"1u", "2u", "8u", "16u", "64u", "4096u", "8192u", "16384u", "BW5V2_FM_FLAG", "FM_FLG_IQ_OUT",
                    "N3_FAST_REQUEST"} & used and "FM_FLG_IQ_OUT" in used
    assert body[:body.index("\n}\n")].count("flags >>") == 2


def test_build_script_cannot_install_the_old_weights() -> None:
    ps = (SRC / "build_hooks.ps1").read_text(encoding="utf-8")
    assert "[switch]$OldQuad" in ps and "Name = 's2_ap_hook'; " in ps.replace("    ", " ").replace(";  ", "; ")
    assert ps.count("ODJI_QUAD_OLD_WEIGHTS'") == 1
    assert re.findall(r"Name = '(s2_ap_hook_oldquad\w*)'.*Extra = @\(([^)]*)\)", ps) == [
        ("s2_ap_hook_oldquad", "'-DENABLE_CP_OFFLOAD', '-DODJI_QUAD_OLD_WEIGHTS'")]
    assert "if ($OldQuad -and $Install) { throw" in ps
    assert "[ValidateSet('s2_ap_hook', 's2_cp_hook_n3')]" in ps
    tail = ps[ps.index("if ($OldQuad) {\n        Write-Host"):]
    assert tail.index("return") < tail.index("Copy-Item")


def test_the_power_method_build_cannot_be_installed_either() -> None:
    ps = (SRC / "build_hooks.ps1").read_text(encoding="utf-8")
    assert "[switch]$PowerQuad" in ps and ps.count("ODJI_QUAD_POWER_WEIGHTS'") == 1
    assert re.findall(r"Name = '(s2_ap_hook_powerquad\w*)'.*Extra = @\(([^)]*)\)", ps) == [
        ("s2_ap_hook_powerquad", "'-DENABLE_CP_OFFLOAD', '-DODJI_QUAD_POWER_WEIGHTS'")]
    assert "if ($PowerQuad -and ($Install -or $OldQuad)) { throw" in ps
    tail = ps[ps.index("if ($PowerQuad) {\n        Write-Host"):]
    assert tail.index("return") < tail.index("Copy-Item")


def test_the_build_names_the_daemons_flag_file() -> None:
    daemon = (SRC / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
    odji = re.search(r'#define ODJI_DIR\s+"([^"]+)"', daemon)
    flag = re.search(r'#define PATH_NO_IQ_DC\s+ODJI_DIR "([^"]+)"', daemon)
    assert odji and flag
    path = odji[1] + flag[1]
    ps = (SRC / "build_hooks.ps1").read_text(encoding="utf-8")
    said = ps[ps.index("if ($OldQuad) {\n        Write-Host"):]
    said = said[:said.index("return")]
    assert path in said and "no_iq_dc" in PROBE_H


def test_which_bandwidth_runs_which_weights() -> None:
    """Shipped hook: the fast weights at both. The comparison build keeps the old ones at 10 MHz."""
    assert HOOK.count('#include "s2_quad_pi.h"') == 1
    assert "#ifndef ODJI_QUAD_OLD_WEIGHTS\n#define QUAD_USES_PI(x2) 1\n#else\n#define QUAD_USES_PI(x2) (x2)\n" in HOOK
    assert HOOK.count("if (QUAD_USES_PI(x2)) {") == 2
    assert len(re.findall(r"= quad_pi_probe\(|return quad_pi_probe\(", HOOK)) == 3
    for name in ("s2_sdr_daemon_n3.c", "s2_cp_hook_n3.c", "build_userspace.ps1"):
        text = (SRC / name).read_text(encoding="utf-8")
        assert "QUAD_PI" not in text and "n3_mrc4_pi" not in text
