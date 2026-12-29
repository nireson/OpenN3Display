# SPDX-License-Identifier: GPL-3.0-or-later
"""What the decoder is told for every standard and setting: NTSC pictures are complete early, PAL works as in v0.6.3.

demod_ensure_config() and its helpers are compiled verbatim."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8").replace("\r\n", "\n")

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cvbs.h"
typedef uint8_t u8; typedef int8_t s8; typedef uint32_t u32; typedef int32_t s32; typedef uint64_t u64; typedef int64_t s64;
static int g_di_par, g_cvbs_preset = CVBS_PRESET_HYBRID;
static int g_strips8, g_rows_ahead, g_cv_inited = 1, g_fp16_on, g_std_override, g_invert_fm, g_ntsc_vflip = 1, g_par_ok = 1;
static int g_sat_pct = 100, g_auto_level = 1, g_renderer_yuv = 1, g_despike = 1, g_mono_comb, g_contrast = 3, g_brightness, g_gamma;
static int g_sharpness = 2, g_weak_adapt = 1, g_chroma_smooth, g_locked_ntsc, g_pol_locked, g_deinterlace = CVBS_DEINT_ADAPTIVE;
static int g_sideband, g_ant_scores[4];
static u32 g_cp_ready = 1, g_bb_mono, g_bb_iq_pref, g_fix_off, g_fm_on_a55, g_rf_bw = 4, g_cv_fs = 15360000u, g_nolock_streak,
           g_poor_streak, g_ant_probe_idx, g_ant_probe_rem, g_tail_overlap = 1;
static u64 g_last_good_us, g_video_us;
static cvbs_t *g_cv;
static cvbs_cfg_t got;
static int cpu_has_fp16(void) { return 0; }
static void parfor_dispatch(int n, cvbs_slice_fn fn, void *ctx) { fn(0, n, 0, ctx); }
static void video_tail_rows(int rows) { (void)rows; }
#define cvbs_field_open(d) 0
#define cvbs_init(d, c) (got = *(c))
#define cvbs_config(d, c) (got = *(c))
@CODE@
static void line(const char *name, int ntsc)
{
    g_locked_ntsc = ntsc;
    demod_ensure_config(0u, 0, 0u);
    printf("%s %s deint=%d preset=%d strips=%d early=%d shared=%d despike=%d smooth=%d weak=%d sharp=%d\n", name, ntsc ? "NTSC" : "PAL",
           got.deint, got.preset, got.n_strips, got.rows_done != 0, g_di_par, got.despike, got.chroma_smooth, got.weak_adapt, got.sharpness);
}
int main(void)
{
@MAIN@
    return 0;
}
'''


def _func(sig: str, src: str = DAEMON) -> str:
    a = src.index(sig)
    return src[a:src.index("\n}\n", a) + 3]


CODE = (_func("static int clamp_int(").split("\n")[0] + "\n" + _func("static int fast_ntsc(void)")
        + _func("static void demod_ensure_config("))


def _run(tmp_path: Path, main: str) -> list[str]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "one_way.c", tmp_path / "one_way.exe"
    src.write_text(HARNESS.replace("@CODE@", CODE).replace("@MAIN@", main), encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O1", "-w", "-I", str(ROOT / "sdr" / "cvbs"), str(src), "-o", str(exe)], check=True, timeout=90)
    return subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=30).stdout.splitlines()


PAL = "deint=3 preset=1 strips=4 early=0 shared=0 despike=1 smooth=1 weak=1 sharp=2"


def test_ntsc_is_early_and_pal_as_before(tmp_path: Path) -> None:
    """The deinterlacer and the filters stay the user's."""
    out = _run(tmp_path, r'''
    g_chroma_smooth = 1;
    line("new", 0);
    line("new", 1);
    g_chroma_smooth = g_despike = 0; g_deinterlace = CVBS_DEINT_WEAVE;
    line("new", 1);
    g_tail_overlap = 0;
    line("no_tail_overlap", 1);
    g_tail_overlap = 1; g_cvbs_preset = CVBS_PRESET_QUALITY;       /* bench: set-preset 0 */
    line("quality", 1);''')
    fast = PAL.replace("strips=4 early=0 shared=0", "strips=6 early=1 shared=1")
    plain = fast.replace("deint=3", "deint=2").replace("despike=1 smooth=1", "despike=0 smooth=0")
    assert out == [f"new PAL {PAL}", f"new NTSC {fast}", f"new NTSC {plain}",
                   "no_tail_overlap NTSC " + plain.replace("early=1", "early=0"),
                   "quality NTSC " + plain.replace("preset=1 strips=6 early=1 shared=1", "preset=0 strips=4 early=0 shared=0")]


def test_eight_strips_for_rows_ahead(tmp_path: Path) -> None:
    """On PAL, or with whole pictures (no_rows_ahead), nothing changes."""
    out = _run(tmp_path, r'''
    for (g_rows_ahead = 0; g_rows_ahead < 2; g_rows_ahead++)
        for (int ntsc = 0; ntsc < 2; ntsc++) line("rows", ntsc);''')
    assert out[0] == out[2] and "strips=4" in out[0]
    assert "strips=6" in out[1] and out[3] == out[1].replace("strips=6", "strips=8")


def test_there_is_no_low_latency_mode_any_more() -> None:
    """A saved low_latency= in analog.conf, and the command of an unreleased build, have no reader."""
    assert not re.search(r"low[-_]latency", DAEMON)
