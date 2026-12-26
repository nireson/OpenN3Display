# SPDX-License-Identifier: GPL-3.0-or-later
"""Low latency without a mode, the receiver's side: what the decoder is told for every standard and setting.

demod_ensure_config() and its helpers are compiled verbatim. The lines of old_latency_mode 0, 1 and 2 and of PAL were
printed by the same harness from the receiver before this change (commit 42b29b4: Low Latency Off, Standard, Ultra)."""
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
#define O_RDONLY 0
static const char *file;                          /* what is in old_latency_mode */
static const char *rows; static int no_step, in_step;     /* in early_rows; no_lcd_step, lcd_step is there */
static s64 sys_open(const char *p, int f, int m) { (void)f; (void)m; return file && strstr(p, "old_latency_mode") ? 3 : rows && strstr(p, "early_rows") ? 4 : -1; }
static int path_exists(const char *p) { return strstr(p, "/no_lcd_step") ? no_step : in_step && strstr(p, "/lcd_step"); }
static const char *text(int fd) { return fd == 4 ? rows : file; }
static s64 sys_read(int fd, void *b, u64 n) { const char *const t = text(fd); n = strlen(t) < n ? strlen(t) : n; memcpy(b, t, n); return (s64)n; }
static void sys_close(int fd) { (void)fd; }
#define ODJI_DIR "/data/local/tmp/odji"
#define PATH_OLD_LATENCY ODJI_DIR "/old_latency_mode"
#define PATH_EARLY_ROWS ODJI_DIR "/early_rows"
#define PATH_NO_LCD_STEP ODJI_DIR "/no_lcd_step"
#define PATH_LCD_STEP ODJI_DIR "/lcd_step"
static int g_old_latency = -1, g_di_par, g_low_latency, g_cvbs_preset = CVBS_PRESET_HYBRID;
static int g_strips8, g_race8, g_cv_inited = 1, g_fp16_on, g_std_override, g_invert_fm, g_ntsc_vflip = 1, g_par_ok = 1;
static int g_sat_pct = 100, g_auto_level = 1, g_renderer_yuv = 1, g_despike = 1, g_mono_comb, g_contrast = 3, g_brightness, g_gamma;
static int g_sharpness = 2, g_weak_adapt = 1, g_chroma_smooth, g_locked_ntsc, g_pol_locked, g_deinterlace = CVBS_DEINT_ADAPTIVE;
static int g_sideband, g_ant_scores[4];
static u32 g_cp_ready = 1, g_bb_mono, g_bb_iq_pref, g_fix_off, g_fm_on_a55, g_rf_bw = 4, g_cv_fs = 15360000u, g_nolock_streak,
           g_poor_streak, g_ant_probe_idx, g_ant_probe_rem, g_tail_overlap = 1;
static u64 g_last_good_us;
static cvbs_t *g_cv;
static cvbs_cfg_t got;
static int cpu_has_fp16(void) { return 0; }
static void parfor_dispatch(int n, cvbs_slice_fn fn, void *ctx) { fn(0, n, 0, ctx); }
static void video_tail_rows(int rows) { (void)rows; }
#define cvbs_field_open(d) 0
#define cvbs_init(d, c) (got = *(c))
#define cvbs_config(d, c) (got = *(c))
@CODE@
static void line(const char *name, int ntsc, int low)
{
    g_locked_ntsc = ntsc;
    demod_ensure_config(0u, 0, 0u, low);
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


CODE = (_func("static int clamp_int(").split("\n")[0] + "\n" + _func("static int fast_ntsc(int low_latency)")
        + _func("static int read_old_latency(void)") + _func("static int read_rows_ahead(void)") + _func("static int read_race8(void)") + _func("static void demod_ensure_config("))


def _run(tmp_path: Path, main: str) -> list[str]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "one_way.c", tmp_path / "one_way.exe"
    src.write_text(HARNESS.replace("@CODE@", CODE).replace("@MAIN@", main), encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O1", "-w", "-I", str(ROOT / "sdr" / "cvbs"), str(src), "-o", str(exe)], check=True, timeout=90)
    return subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=30).stdout.splitlines()


OFF = "deint=3 preset=1 strips=4 early=0 shared=0 despike=1 smooth=1 weak=1 sharp=2"
LOW = "deint=0 preset=1 strips=%d early=%d shared=0 despike=0 smooth=0 weak=1 sharp=2"


def test_the_old_mode_file_gives_the_three_old_configurations(tmp_path: Path) -> None:
    out = _run(tmp_path, r'''
    static const char *const files[] = { "0\n", "1\n", "2" };
    g_chroma_smooth = 1;
    for (int i = 0; i < 3; i++) {
        file = files[i];
        g_old_latency = read_old_latency();
        for (int ntsc = 0; ntsc < 2; ntsc++) line(files[i][0] == '0' ? "0" : files[i][0] == '1' ? "1" : "2", ntsc, g_old_latency > 0);
    }''')
    assert out == [f"0 PAL {OFF}", f"0 NTSC {OFF}"] + [
        f"{m} {std} " + LOW % n for m in "12" for std, n in (("PAL", (4, 0)), ("NTSC", (6, 1)))]


def test_the_one_way_is_early_on_ntsc_and_the_old_off_on_pal(tmp_path: Path) -> None:
    """The deinterlacer and the filters stay the user's. Any other content of the file is no old mode."""
    out = _run(tmp_path, r'''
    static const char *const files[] = { NULL, "", "3\n", "x", "off" };
    for (int i = 0; i < 5; i++) {
        file = files[i];
        printf("%d ", read_old_latency());
    }
    puts("");
    g_chroma_smooth = 1;
    line("new", 0, 0);
    line("new", 1, 0);
    g_chroma_smooth = g_despike = 0; g_deinterlace = CVBS_DEINT_WEAVE;
    line("new", 1, 0);
    g_tail_overlap = 0;
    line("no_tail_overlap", 1, 0);
    g_tail_overlap = 1; g_cvbs_preset = CVBS_PRESET_QUALITY;       /* bench: set-preset 0 */
    line("quality", 1, 0);
    g_cvbs_preset = CVBS_PRESET_HYBRID; g_despike = g_chroma_smooth = 1;
    line("old renderer", 1, 1);                                    /* set-low-latency 1 keeps its meaning */''')
    fast = OFF.replace("strips=4 early=0 shared=0", "strips=6 early=1 shared=1")
    plain = fast.replace("deint=3", "deint=2").replace("despike=1 smooth=1", "despike=0 smooth=0")
    assert out == ["-1 -1 -1 -1 -1 ", f"new PAL {OFF}", f"new NTSC {fast}", f"new NTSC {plain}",
                   "no_tail_overlap NTSC " + plain.replace("early=1", "early=0"),
                   "quality NTSC " + plain.replace("preset=1 strips=6 early=1 shared=1", "preset=0 strips=4 early=0 shared=0"),
                   "old renderer NTSC " + LOW % (6, 1)]


def test_a_saved_low_latency_changes_nothing_in_the_receiver() -> None:
    """analog.conf of round 1 may hold low_latency=0, 1 or 2: the receiver has no reader for it."""
    assert "low_latency" not in _func("static void load_analog_conf(")
    assert len(re.findall(r'"(?:set-)?low[-_]latency', DAEMON)) == 1                  # the command of an older renderer
    main = _func("int c_main(")
    start = main.index("g_old_latency = read_old_latency();")
    assert start < main.index("spawn_worker_thread(demod_worker_main")                  # fixed for a run
    assert "if (g_old_latency >= 0) __atomic_store_n(&g_low_latency, g_old_latency > 0, __ATOMIC_RELAXED);" in main
    assert len(re.findall(r"\bg_old_latency = ", DAEMON)) == 1


def test_eight_strips_for_rows_ahead_and_for_the_race_of_level_three(tmp_path: Path) -> None:
    """The renderer reads the same files. On PAL, with the old mode or with whole pictures at 60 Hz nothing changes."""
    out = _run(tmp_path, r'''
    static const struct { const char *rows, *old; int no_step; } C[] = {
        { "3\n" }, { " 3" }, { "1\n" }, { "2" }, { "" }, { "33" }, { "03" }, { "3 x" }, { NULL }, { "3", "2" }, { "3", "0" }, { "3", NULL, 1 } };
    for (unsigned i = 0; i < sizeof C / sizeof *C; i++) {
        rows = C[i].rows; file = C[i].old; no_step = C[i].no_step;
        g_old_latency = read_old_latency();
        in_step = 1;
        g_race8 = read_race8();
        const int ahead = read_rows_ahead();
        in_step = 0;
        printf("%d%d%d ", g_race8, ahead, read_rows_ahead() * 2 + read_race8());
    }
    puts("");
    g_old_latency = -1;
    g_chroma_smooth = 1;
    for (g_race8 = 0; g_race8 < 2; g_race8++)
        for (int ntsc = 0; ntsc < 2; ntsc++) line("level 3", ntsc, 0);''')
    # with lcd_step: level 3, and rows ahead never; without: rows ahead, but for the old mode and no_lcd_step
    assert out[0].split() == ["102", "102"] + ["002"] * 7 + ["000"] * 3
    assert out[1] == out[3] and "strips=4" in out[1]
    assert "strips=6" in out[2] and out[4] == out[2].replace("strips=6", "strips=8")
