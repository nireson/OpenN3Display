# SPDX-License-Identifier: GPL-3.0-or-later
"""Colours at 20 MHz as strong as at 10 MHz (cvbs_int.h CVBS_SBC[4], ANALOG_RESEARCH.md section 50).

The 10 MHz channel cuts one half of the colour burst, so the decoder turns the colours up; 20 MHz cuts nothing and looked
dull next to it. One composite signal goes through FM, both channels, the A55 detector and the decoder. Its colours must
come out alike at every brightness, whatever level the transmitter sits at, not only at the one on our bench."""
from __future__ import annotations

import re
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

import test_one_way as one_way

SDR = Path(__file__).resolve().parents[1] / "device" / "analog-sdr" / "sdr"

SIM = r'''
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_iq_demod.h"
#include "cvbs.h"
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define FS 15.36e6
#define FH (4.5e6 / 286)
#define FSC (315e6 / 88)
#define HT 200                                  /* filter half length at 61.44 MSPS: shorter ones blur the steep edge of 10 MHz */
#define NC 9                                    /* brightness steps, 6 hues below each other */
static float fir[2][2 * HT + 1];
/* the channel, MHz and dB: 10 MHz from the noise floor of recordings of the goggles, 20 MHz flat over the signal */
static const double CH[2][2][8] = {{{0, 4.4, 4.7, 4.9, 5.1, 5.3, 5.5, 6}, {0, 0, -1, -3.5, -8, -14, -25, -50}},
                                   {{0, 9, 10, 11, 12, 13, 14, 15}, {0, 0, -8, -38, -60, -60, -60, -60}}};
static double chan_gain(int w, double f)
{
    int i = 0;
    while (i < 6 && f > CH[w][0][i + 1]) i++;
    double t = (f - CH[w][0][i]) / (CH[w][0][i + 1] - CH[w][0][i]), db = CH[w][1][i] + (t > 1 ? 1 : t) * (CH[w][1][i + 1] - CH[w][1][i]);
    return pow(10, db / 20);
}
static double luma(int c) { return 0.08 + 0.1 * c; }
static double level(double t)                   /* composite: sync -0.4, blanking 0, white 1 */
{
    const double ln = t * FH, u = (ln - floor(ln)) / FH * 1e6, uh = (2 * ln - floor(2 * ln)) / FH * 0.5e6, ph = 2 * M_PI * fmod(FSC * t, 1);
    const long hl = (long)floor(2 * ln), f = hl / 525, h = hl - f * 525, r = (long)floor(ln) - f * 525 / 2 - 20;
    if (h < 18) return h >= 6 && h < 12 ? (uh < 27.1 ? -0.4 : 0) : uh < 2.3 ? -0.4 : 0;
    if (u < 4.7) return -0.4;
    if (u >= 5.3 && u < 7.8) return -0.2 * sin(ph);
    if (r < 0 || r >= 240 || u < 9.4 || u >= 62.06) return 0;
    int c = (int)(((u - 9.4) / 52.66 * 640 - 5) / 70);
    c = c < 0 ? 0 : c >= NC ? NC - 1 : c;
    const double a = luma(c) * 1.2 < 0.18 ? luma(c) * 1.2 : 0.18, hue = (r / 40) * M_PI / 3;
    return luma(c) + a * sin(ph + hue);
}
static double got_u[2][NC][6], got_v[2][NC][6];
static int decode(const uint8_t *x, long n, int sideband, double (*gu)[6], double (*gv)[6], double *blank)
{
    enum { RING = 1 << 22 };
    uint8_t *ring = calloc(RING, 1);
    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t k = { .fs = 15360000u, .std = CVBS_NTSC, .mode = CVBS_MODE_COLOR, .deint = CVBS_DEINT_ADAPTIVE, .ntsc_vsign = 1, .sat_pct = 100,
                     .preset = CVBS_PRESET_HYBRID, .ext_magic = CVBS_CFG_EXT_MAGIC, .weak_adapt = 1, .sideband = (uint8_t)sideband };
    cvbs_init(d, &k);
    memcpy(ring, x, (size_t)n);
    memset(gu, 0, sizeof got_u[0]); memset(gv, 0, sizeof got_v[0]);
    int fields = 0, used = 0;
    for (long wr = 4096; wr <= n; wr += 4096) {
        cvbs_view_t v = { ring, RING - 1, (uint64_t)wr, 0, NULL, 0 };
        for (int q = 0; q < 40 && cvbs_need(d) <= (uint64_t)wr; q++) {
            cvbs_out_t o;
            cvbs_step(d, &v, &o);
            if (!o.field_done) { if (!o.rows_to && !o.err) break; continue; }
            if (++fields <= 4) continue;
            int rows, par;
            const uint8_t *F = (const uint8_t *)cvbs_field(d, &rows, &par);
            used++;
            for (int c = 0; c < NC; c++) for (int h = 0; h < 6; h++) for (int y = h * 40 + 12; y < h * 40 + 30; y++)
                for (int i = (5 + c * 70 + 20) / 2; i < (5 + c * 70 + 50) / 2; i++) {
                    gu[c][h] += F[y * 1280 + 640 + i] - 128.0;
                    gv[c][h] += F[y * 1280 + 960 + i] - 128.0;
                }
        }
    }
    *blank = cvbs_stats(d)->blank;
    free(ring); free(d);
    return used;
}
int main(int argc, char **argv)
{
    const double rest = atof(argv[1]) * 1e6, dev = argc > 2 ? atof(argv[2]) : 1.0;     /* carrier at blanking; deviation */
    const long n = (long)(0.125 * FS) & ~63L, N = 4 * n + 2 * HT;
    float *zi = malloc(sizeof(float) * (size_t)N), *zq = malloc(sizeof(float) * (size_t)N);
    double ph = 0;
    for (long k = 0; k < N; k++) {
        ph = fmod(ph + 2 * M_PI * (5.75e6 * dev * level((double)k / (4 * FS)) + rest) / (4 * FS), 2 * M_PI);
        zi[k] = (float)cos(ph); zq[k] = (float)sin(ph);
    }
    for (int w = 0; w < 2; w++) for (int j = -HT; j <= HT; j++) {
        double s = 0;
        for (double f = 0.03; f < 16; f += 0.06) s += chan_gain(w, f) * cos(2 * M_PI * f * j / 61.44) * 2 * 0.06 / 61.44;
        fir[w][j + HT] = (float)(s * (0.54 + 0.46 * cos(M_PI * j / HT)));
    }
    static n3_iq_demod_t dm;
    uint8_t *x[2];
    for (int w = 0; w < 2; w++) {
        int8_t *iq = malloc((size_t)n * 2);
        x[w] = malloc((size_t)n);
        for (long k = 0; k < n; k++) {
            float i = 0, q = 0;
            for (int p = 0; p <= w; p++)                     /* 20 MHz: the mean of two samples at 30.72 MSPS */
                for (int j = 0; j <= 2 * HT; j++) { i += fir[w][j] * zi[4 * k + 2 * p + j]; q += fir[w][j] * zq[4 * k + 2 * p + j]; }
            iq[2 * k] = (int8_t)lround(i * 60 / (w + 1)); iq[2 * k + 1] = (int8_t)lround(q * 60 / (w + 1));
        }
        n3_iq_demod_init(&dm);
        n3_iq_demod_block(&dm, iq, (int8_t *)x[w], (uint32_t)n);
        free(iq);
    }
    double bl;
    int f10 = decode(x[0], n, 0, got_u[0], got_v[0], &bl);
    printf("ten %d %.1f\n", f10, bl);
    for (int rule = 0; rule <= 4; rule += 4) {
        int f20 = decode(x[1], n, rule, got_u[1], got_v[1], &bl);
        printf("rule%d %d", rule, f20);
        for (int c = 0; c < NC; c++) {
            double a = 0, b = 0;
            for (int h = 0; h < 6; h++) { a += hypot(got_u[0][c][h], got_v[0][c][h]) / f10; b += hypot(got_u[1][c][h], got_v[1][c][h]) / f20; }
            printf(" %.3f", b / a);
        }
        printf("\n");
    }
    return 0;
}
'''


@pytest.fixture(scope="module")
def ratios(tmp_path_factory: pytest.TempPathFactory) -> dict[tuple[str, ...], dict[str, list[float]]]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    d = tmp_path_factory.mktemp("colour")
    (d / "sim.c").write_text(SIM, encoding="utf-8")
    cvbs = [str(SDR / "cvbs" / f"{n}.c") for n in ("cvbs", "cvbs_sync", "cvbs_line", "cvbs_field", "cvbs_yuv")]
    subprocess.run([gcc, "-std=gnu11", "-O3", "-ffast-math", "-w", "-I", str(SDR), "-I", str(SDR / "cvbs"), str(d / "sim.c"), *cvbs,
                    "-lm", "-o", str(d / "sim.exe")], check=True, timeout=120)

    def one(args: tuple[str, ...]) -> dict[str, list[float]]:
        out = subprocess.run([str(d / "sim.exe"), *args], capture_output=True, text=True, check=True, timeout=120).stdout.splitlines()
        return {q[0]: [float(v) for v in q[1:]] for q in map(str.split, out)}

    with ThreadPoolExecutor(3) as pool:
        return dict(zip(LEVELS, pool.map(one, LEVELS)))


# the carrier at blanking in MHz (a transmitter off its channel moves it), and the deviation against 5.75 MHz a volt
LEVELS = [("-1.5",), ("-2.0",), ("-2.4",), ("-2.75",), ("-1.7", "0.7")]


@pytest.mark.parametrize("level", LEVELS, ids=" x".join)
def test_twenty_looks_like_ten(ratios, level: tuple[str, ...]) -> None:
    r = ratios[level]
    assert r["ten"][0] >= 2 and r["rule4"][0] >= 2, r
    before, after = r["rule0"][1:], r["rule4"][1:]
    assert min(before) < 0.80, f"nothing to correct, the model is wrong: {before}"
    assert all(0.87 < v < 1.13 for v in after), f"with the rule: {after}, without: {before}"


def test_one_factor_for_all_is_not_enough(ratios) -> None:
    """Why it is no plain saturation of 150: what makes the mid-tones right makes the bright parts far too strong."""
    r = ratios[("-2.4",)]["rule0"][1:]
    assert max(r) / min(r) > 1.4


def test_receiver_picks_the_rule(tmp_path: Path) -> None:
    """At 20 MHz only, with FM made on the A55; set-sideband 1 or 2 shows the colours as received. 10 MHz stays."""
    out = one_way._run(tmp_path, r'''
    for (g_rf_bw = 4; g_rf_bw < 6; g_rf_bw++) for (g_fm_on_a55 = 0; g_fm_on_a55 < 2; g_fm_on_a55++) for (g_sideband = 0; g_sideband < 3; g_sideband++) {
        demod_ensure_config(0u, 0, 0u);
        printf("%d", got.sideband);
    }
    g_cp_ready = 0; g_sideband = 0; g_fm_on_a55 = 1; g_rf_bw = 5;
    demod_ensure_config(0u, 0, 0u);
    printf(" %d\n", got.sideband);''')
    assert out == ["010023" "000400" " 0"]


def test_decoder_knows_every_row() -> None:
    rows = int(re.search(r"CVBS_SBC\[(\d+)\] = \{", (SDR / "cvbs" / "cvbs_int.h").read_text(encoding="utf-8")).group(1))
    last = int(re.search(r"k->sideband > (\d+) ", (SDR / "cvbs" / "cvbs.c").read_text(encoding="utf-8")).group(1))
    assert rows == last + 1
