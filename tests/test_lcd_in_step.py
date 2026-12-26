# SPDX-License-Identifier: GPL-3.0-or-later
"""Low latency without a mode, the renderer's side: what it asks of the LCD and what it says about it.

The renderer's own functions are compiled as they stand, on a model of n3_lcd_say() and the clock."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DISP = (ROOT / "n3_analog_disp.c").read_text(encoding="utf-8").replace("\r\n", "\n")


def _func(sig: str) -> str:
    a = DISP.index(sig)
    return DISP[a:DISP.index("\n}\n", a) + 3]


def _run(tmp_path: Path, code: str) -> subprocess.CompletedProcess[str]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O1", "-w", "-I", str(ROOT), str(src), "-lm", "-o", str(exe)], check=True, timeout=90)
    return subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=60)


HEAD = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "n3_lat_stats.h"
#include "n3_beam.h"
static early_state early;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); bad = 1; } } while (0)
static int bad;
#define N3_LCD_STOCK_US 16666.667
#define N3_LCD_NTSC_US 16683.333
typedef enum { N3_LCD_LOCKED, N3_LCD_WAITS, N3_LCD_MISSED, N3_LCD_OVERLOAD } n3_lcd_why_t;
typedef struct { int locked; n3_lcd_why_t why; int phase_us, drift_ppm, drift_known; unsigned changes; uint64_t since_us; } n3_lcd_info;
static n3_lcd_info lcd;
static int gave_up = -1, ready, passed_on, scan_runs;
static uint64_t now;
static uint64_t now_us(void) { return now; }
static void n3_lcd_say(n3_lcd_info *o) { *o = lcd; }
static void n3_lcd_give_up(n3_lcd_why_t why) { gave_up = why; }
static int n3_lcd_beam_ready(uint64_t at) { (void)at; return ready; }
static int n3_lcd_vsync(void *d, void *e, void *u) { (void)d; (void)e; (void)u; passed_on++; return 7; }
'''


def test_missed_refreshes_and_the_way_back_to_60_hz(tmp_path: Path) -> None:
    code = HEAD + DISP[DISP.index("static uint64_t vsync_at[16];"):DISP.index("static int disp_vsync(")]
    code += _func("static int disp_vsync(") + _func("static void miss_follow(") + _func("static const char *lcd_timing_word(")
    code += _func("static void lcd_judge(") + r'''
static n3_give_up g;
static n3_lcd_info before;
static long drops_before = -1, drops;
static double vsync;
/* one report of 2 s: 120 fields, `late` of them pushed 3 ms late: too late in step, at 60 Hz only now and then */
static void report(int late)
{
    for (int i = 0; i < 120; i++) {
        vsync += lcd.locked ? N3_LCD_NTSC_US : N3_LCD_STOCK_US;
        now = (uint64_t)vsync;
        CHECK(disp_vsync(NULL, NULL, NULL) == 7);
        const uint64_t ended = now + 10000u, pushed = ended + 3300u + (i % 7 == 3 && i / 7 < late ? 3000u : 0u);
        miss_follow(1);
        n3_miss_push(&miss, pushed, ended, 1);
    }
    lcd_judge(&g, &lcd, &before, drops, &drops_before);
}
int main(void)
{
    vsync = 1e6;
    CHECK(!strcmp(lcd_timing_word(&lcd, 1), "stock60"));
    lcd.locked = ready = 1;
    CHECK(!strcmp(lcd_timing_word(&lcd, 0), "whole") && !strcmp(lcd_timing_word(&lcd, 1), "early"));
    ready = 0;
    CHECK(!strcmp(lcd_timing_word(&lcd, 1), "whole"));
    /* early_rows: only while the LCD has the phase for it */
    for (early.level = 1; early.level <= 3; early.level++) {
        early.in_phase = 0;
        CHECK(!strcmp(lcd_timing_word(&lcd, 0), "whole"));
        early.in_phase = 1;
        CHECK(!strcmp(lcd_timing_word(&lcd, 0), early.level == 1 ? "early" : "race"));
        early.whole = 1;
        CHECK(!strcmp(lcd_timing_word(&lcd, 0), "whole"));
        early.whole = 0;
    }
    memset(&early, 0, sizeof early);
    lcd.locked = 0;
    for (int i = 0; i < 10; i++) report(0);
    CHECK(passed_on == 1200 && g.free_reports > 5u && gave_up < 0);
    lcd.locked = 1; lcd.changes = 1;
    report(16);                                     /* half at 60 Hz, half in step: says nothing */
    CHECK(!g.bad);
    for (int i = 0; i < 4; i++) report(16);
    CHECK(g.bad == 4u && gave_up < 0);
    report(16);
    CHECK(gave_up == N3_LCD_MISSED && !g.bad && !g.free_reports);
    gave_up = -1;
    /* with early rows complete frames come first, and 60 Hz only if that did not help */
    lcd.locked = 0; lcd.changes = 3;
    for (int i = 0; i < 10; i++) report(0);
    early.level = 2; early.in_phase = 1;
    lcd.locked = 1; lcd.changes = 4;
    for (int i = 0; i < 6; i++) report(16);
    CHECK(gave_up < 0 && early.whole && early.moves == 1);
    for (int i = 0; i < 6; i++) report(16);
    CHECK(gave_up == N3_LCD_MISSED);
    memset(&early, 0, sizeof early);
    gave_up = -1;
    for (int i = 0; i < 30; i++) report(1);         /* one late field in 2 s is no reason */
    CHECK(gave_up < 0);
    /* the count starts with the first status; then drops in every report, none at 60 Hz */
    memset(&g, 0, sizeof g); drops = 50; drops_before = -1;
    lcd.locked = 0; lcd.changes = 2; before = lcd;
    for (int i = 0; i < 8; i++) report(0);
    CHECK(!g.free_drops);
    lcd.locked = 1; lcd.changes = 3;
    report(0);
    for (int i = 0; i < 5; i++) { drops += 3; CHECK(gave_up < 0); report(0); }
    CHECK(gave_up == N3_LCD_OVERLOAD);
    /* a timing change: the VSYNCs stamped before it are not used */
    CHECK(disp_vsync(NULL, NULL, NULL) == 7);
    miss_follow(0);
    CHECK(!miss.edges);
    miss_follow(1);
    CHECK(!miss.edges);
    return bad;
}
'''
    out = _run(tmp_path, code)
    assert out.returncode == 0, out.stdout + out.stderr


def test_early_rows_and_the_lcd_are_judged_one_after_the_other(tmp_path: Path) -> None:
    """Both rules count the same reports. A signal that turns bad from one report to the next must end the early rows first, and
    the LCD's lock only if complete frames, with reports of their own, do not help."""
    a = DISP.index("            if (early_report(&early, ")
    code = HEAD + "static n3_miss miss;\n" + _func("static void lcd_judge(") + r'''
static struct { unsigned hsync_score; } sig = { 95 }, *shm = &sig;
#define video_locked(s) 1
static struct { struct { int seq; long rt_drops; } read; } ic = { { 1, 100 } };
static const int old_latency = -1;
static n3_give_up give_up;
static n3_lcd_info lcd_before;
static long rt_drops_before;
/* one report of 120 fields: so many refreshes repeated a picture, so many times the receiver ran out of time */
static void report(int repeats, int drops)
{
    ic.read.rt_drops += drops;
    miss.period = lcd.locked ? N3_LCD_NTSC_US : N3_LCD_STOCK_US;
    miss.fields = 120; miss.missed = repeats;
    early.in_phase = early.level && !early.whole && lcd.locked;
    early.fields = early.early = early.in_phase ? 120 : 0;
''' + DISP[a:DISP.index("            if (beam_on)", a)] + r'''
}
static void session(int level)
{
    early = (early_state){ .level = level };
    give_up = (n3_give_up){0};
    lcd = lcd_before = (n3_lcd_info){0};
    rt_drops_before = ic.read.rt_drops;
    gave_up = -1;
}
/* 60 Hz for some reports, then in step again: the first report after a change says nothing */
static void relock(int reports)
{
    lcd.locked = 0; lcd.changes++;
    for (int i = 0; i < reports; i++) report(0, 0);
    lcd.locked = 1; lcd.changes++;
    report(0, 0);
}
int main(void)
{
    for (int level = 0; level <= 3; level++)
        for (int slow = 0; slow < 2; slow++) {      /* bad at once, or 4 % first, which only the early rows call bad */
            session(level);
            relock(level == 2 ? 10 : 2);
            for (int i = 0; i < 3; i++) report(0, 0);
            if (slow) report(5, 0);
            for (int i = 0; i < 4; i++) report(14, 0);
            CHECK(gave_up < 0 && (slow || !early.whole));
            report(14, 0);
            CHECK(early.whole == !!level && (gave_up < 0) == !!level);
            if (!level) continue;
            if (!slow) {
                for (int i = 0; i < 4; i++) report(14, 0);
                CHECK(gave_up < 0);                 /* complete frames have five reports of their own */
                report(14, 0);
                CHECK(gave_up == N3_LCD_MISSED && early.moves == 1);
            }
            session(level);                         /* and when they help, the LCD stays in step */
            relock(2);
            for (int i = 0; i < 5; i++) report(14, 0);
            relock(3);
            for (int i = 0; i < 50; i++) report(2, 0);
            CHECK(early.whole && gave_up < 0);
        }
    /* The receiver cannot keep up in step, and does at 60 Hz. The new lock comes after three reports: what was seen before counts. */
    session(3);
    relock(10);
    for (int i = 0; i < 5; i++) { CHECK(!early.whole); report(0, 2); }
    CHECK(early.whole && gave_up < 0);
    for (int i = 0; i < 4; i++) report(0, 2);       /* the watcher may take a moment for the move */
    CHECK(gave_up < 0);
    relock(3);
    for (int i = 0; i < 5; i++) { CHECK(gave_up < 0); report(0, 2); }
    CHECK(gave_up == N3_LCD_OVERLOAD);
    return bad;
}
'''
    out = _run(tmp_path, code)
    assert out.returncode == 0, out.stdout + out.stderr


def test_which_fields_the_lcd_follows(tmp_path: Path) -> None:
    """A steady NTSC picture, a field or the whole frame the deinterlacer makes. PAL is another standard, noise is nothing."""
    field = re.search(r"const int lcd_field = [^;]*;", DISP)[0]
    video = re.search(r"n3_lcd_video\((!video_locked\(shm\)[^;]*)\);", DISP)[1]
    out = _run(tmp_path, r'''
#include <stdio.h>
#include <stdint.h>
#define SHM3_FMT_FIELD 2u
static int lock;
#define video_locked(s) lock
int main(void)
{
    static const struct { uint32_t sh, sfmt; } in[] = { { 240, 2 }, { 480, 0 }, { 288, 2 }, { 576, 0 }, { 480, 2 }, { 240, 0 } };
    for (lock = 0; lock < 2; lock++)
        for (int i = 0; i < 6; i++) {
            const uint32_t sh = in[i].sh, sfmt = in[i].sfmt;
            ''' + field + r'''
            printf("%d", ''' + video + r''');
        }
    return 0;
}
''')
    assert out.stdout == "000000" + "112222"


def test_the_old_mode_file_is_read_like_the_receiver_reads_it(tmp_path: Path) -> None:
    code = r'''
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#define OLD_LATENCY_PATH "old_latency_mode"
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
''' + _func("static int old_latency_read(void)") + r'''
int main(void)
{
    static const char *const in[] = { "0\n", "1", "2\n", "3", "", "off", "-1" };
    remove(OLD_LATENCY_PATH);
    printf("%d", old_latency_read());
    for (int i = 0; i < 7; i++) {
        FILE *f = fopen(OLD_LATENCY_PATH, "w");
        fputs(in[i], f);
        fclose(f);
        printf(" %d", old_latency_read());
    }
    return 0;
}
'''
    assert _run(tmp_path, code).stdout == "-1 0 1 2 -1 -1 -1 -1"
    daemon = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
    assert '"/old_latency_mode"' in daemon and '"/data/local/tmp/odji/old_latency_mode"' in DISP


def test_the_lcd_step_is_decided_once_at_start() -> None:
    main = DISP[DISP.index("\nint main("):]
    start = main.index("old_latency = old_latency_read();")
    assert "const int lcd_step = old_latency != 0 && !plain && (old_latency > 0 || in_step);" in main   # test_rows_ahead.py
    assert start < main.index("n3_lcd_start(lcd_step);") < main.index("load_and_apply_analog_conf(&ic")
    assert len(re.findall(r"\bold_latency = ", DISP)) == 2                    # its -1, and the start
    # Off's cubic scaler, unless the file asks for the old Standard or Ultra; early rows only for the old Ultra
    assert "yuv_geom[par].hlinear = yuv_geom[par].vlinear = old_latency > 0;" in main
    assert "const int ultra = old_latency == 2;" in main
    # the comparison with round 1 is not cut short, and clips and the menu are told to the watcher
    assert "if (old_latency < 0) lcd_judge(&give_up, &lcd, &lcd_before, ic.read.seq ? ic.read.rt_drops : -1, &rt_drops_before);" in main
    view = _func("static ui_view ui_now(")
    assert ".status_line = ic->show_osd && old_latency < 1 && !searching," in view          # Standard and Ultra had none
    assert ".filters_on = !!ic->despike + !!ic->mono_comb + !!ic->chroma_smooth + !!ic->weak_adapt," in view
    assert "n3_lcd_video(2);" in main and "n3_lcd_menu(ic.menu.page != MP_CLOSED);" in main
    assert re.search(r"n3_lcd_retuned\(\);\s+give_up = \(n3_give_up\)\{0\};", main)


def test_every_end_without_a_fault_tells_the_watcher(tmp_path: Path) -> None:
    """The watcher keeps lcd_step_mark when the renderer just disappears. Two such starts in a row and the LCD stays at 60 Hz
    until the next install, so an end before the first picture must not look like that."""
    code = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define NBUFS 4
#define _exit(c) (printf("exit %d", c), exit(0))
static int g_stop = 1;
static uint32_t submitted[NBUFS], recycled;
static int usleep(unsigned us) { (void)us; return 0; }
static void n3_lcd_stop(void) { printf("watcher told, "); }
''' + _func("static _Noreturn void leave(void)") + _func("static int next_surface(") + "int main(void) { return next_surface(9); }"
    assert _run(tmp_path, code).stdout == "watcher told, exit 0"
    main = DISP[DISP.index("\nint main("):]
    waiting = main[main.index("/* Live SHM mode */"):main.index("sdr_shm3_t *shm = link.shm;")]
    assert "_exit(" not in waiting and waiting.count("leave();") == 3
    live = main[main.index("sdr_shm3_t *shm = link.shm;"):]
    assert live.count("_exit(0);") == 1 and live.index("n3_lcd_stop();") < live.index("_exit(0);")


def test_a_dead_watcher_is_noticed_and_the_shipped_renderer_can_restore() -> None:
    main = DISP[DISP.index("\nint main("):]
    # a dead watcher has given 60 Hz back before the line that says what the LCD does, and before it is judged
    report = main[main.index("report:;"):]
    assert (report.index("n3_lcd_check();") < report.index("n3_lcd_say(&lcd);") < report.index('"state: timing=')
            < report.index("lcd_judge(&give_up"))
    assert report.index("t_report = now;") < report.index("n3_lcd_stop();")
    # n3_analog_launcher.sh asks only a binary with this name in it for 60 Hz
    shipped = (ROOT.parent / "prebuilt" / "analog" / "n3_analog_disp").read_bytes()
    assert b"lcd-restore-v1" in shipped and b"--lcd-restore" in shipped
