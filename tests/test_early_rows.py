# SPDX-License-Identifier: GPL-3.0-or-later
"""Early rows (bench file early_rows). The renderer's own early_send() is cut out of n3_analog_disp.c and runs against a made-up
receiver and scan on a made-up clock. Every row on the LCD must be the new field's, or that of the last complete field where the
decoder was too late, byte for byte with what is drawn on the picture. The rules alone: device/analog-sdr/test_n3_beam.c."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DISP = (ROOT / "n3_analog_disp.c").read_text(encoding="utf-8").replace("\r\n", "\n")
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8").replace("\r\n", "\n")


def _between(start: str, end: str, src: str = DISP) -> str:
    assert src.count(start) == 1, (src.count(start), start)
    at = src.index(start)
    return src[at:src.index(end, at)]


HARNESS = r"""
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define useconds_t uint64_t
#define UI_ON_TEXT(x, y, w, size, s) ((void)0)
#include "n3_ui_draw.h"
#include "n3_scale_yuv.h"
#include "n3_beam.h"
#include "sdr/sdr_shm3.h"
#define DISP_H 1080
#define DISP_STRIDE 1920
#define OUT (DISP_STRIDE * 1620u)
#define LINE 63.556
static sdr_shm3_t mem;
static uint64_t clock_us;
/* the receiver: field rows done at ready[], the last strip's one by one; and a late strip */
static double ready[8];
static const int *edge;
static int strips, cut_off, late_strip, late_us;
static void receiver(void)
{
    sdr_shm3_slot_t *b = &mem.slot[mem.build_slot];
    int rows = 0;
    for (int k = 0; k < strips; k++) {
        if ((double)clock_us >= ready[k]) rows = edge[k + 1];
        else if (k == strips - 1 && rows == edge[k] && k != late_strip) {
            const int more = (int)((double)(edge[k + 1] - edge[k]) - (ready[k] - (double)clock_us) / 38.3);
            if (more > 0) rows += more;
        }
    }
    if (cut_off && rows > cut_off) { b->gen = 0; return; }   /* samples were lost: the slot is given up */
    const int up = rows >= 240 ? (int)b->h : b->h == 480 ? (rows > 2 ? 2 * rows - 4 : 0) : rows;
    if (up > (int)b->rows_ready) { b->rows_ready = (uint32_t)up; mem.pub_seq++; }
}
static uint64_t now_us(void) { clock_us += 1; receiver(); return clock_us; }
static void timed_rows(const cubic_geometry *g, cubic_rows *c, const uint8_t *src, int pitch, uint8_t *dst, int stride, int y0, int y1,
                       cubic_overlay fn, const void *ov)
{
    cubic_render_rows(g, c, src, pitch, dst, stride, y0, y1, fn, ov);
    clock_us += (uint64_t)((y1 - y0) * 95 / 10);
    receiver();
}
#define cubic_render_rows timed_rows
#define SYS_futex 0
#define FUTEX_WAIT 0
static void syscall(int n, uint32_t *at, int op, uint32_t seen, const struct timespec *t, void *a, int b)
{
    (void)n; (void)op; (void)a; (void)b;
    const uint64_t until = clock_us + (uint64_t)t->tv_nsec / 1000u;
    while (*at == seen && clock_us < until) { clock_us += 5; receiver(); }
}
#define usleep(us) (clock_us += (uint64_t)(us), receiver())
static cubic_geometry yuv_geom[2];
static cubic_rows yuv_cache, yuv_cache_bot[2];
typedef struct { uint32_t gen, slot, w, h, stride, fmt; int aspect, done_y; } yuv_stage_t;
static volatile int g_stop;
static void *desc[4];
static uint64_t pushed_at;
static int disp_push_counted(void *i, int8_t p, void *d) { (void)i; (void)p; (void)d; pushed_at = clock_us; clock_us += 60; return 0; }
static early_state early;
@TIMES@
@OVERLAY@
@EARLY@
#undef cubic_render_rows
static uint32_t seed = 1;
static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 8; }
static uint8_t surface[OUT], want[2][OUT];
static ui_list ui;
static void reference(int slot, uint8_t *out)
{
    static cubic_rows one;
    const sdr_shm3_slot_t *sl = &mem.slot[slot];
    const int par = !!(sl->fmt & SHM3_FMT_PARITY);
    ui_list plain = ui;
    plain.cache = NULL;
    live_overlay ov = { .ui = &plain };
    static cubic_geometry g;
    memset(&g, 0, sizeof g);
    cubic_setup(&g, (int)sl->h, 1, !!(sl->fmt & SHM3_FMT_FIELD), par);
    cubic_cache_reset(&one);
    cubic_render_rows(&g, &one, (const uint8_t *)mem.pixels[slot], 2 * SHM3_MAX_W, out, DISP_STRIDE, 0, DISP_H, compose_live_row, &ov);
}
static int row_is(const uint8_t *a, int y)
{
    return !memcmp(surface + y * DISP_STRIDE, a + y * DISP_STRIDE, DISP_STRIDE) &&
           !memcmp(surface + (DISP_H + y / 2) * DISP_STRIDE, a + (DISP_H + y / 2) * DISP_STRIDE, DISP_STRIDE);
}
#define FAIL(...) do { printf(__VA_ARGS__); printf("\n"); return 1; } while (0)
/* level, lines of the frame, one late strip in every `poor` fields */
static int play(int level, int h, int poor, int hold, int fields)
{
    static const int six[] = { 0, 64, 128, 160, 192, 216, 240 }, eight[] = { 0, 30, 60, 90, 120, 150, 180, 210, 240 };
    int went = 0, old_rows = 0, late = 0, was_bad = 0;
    memset(&early, 0, sizeof early);
    mem.active_slot = 0;
    for (int s = 0; s < SHM3_NSLOTS; s++) mem.slot[s].gen = 0;
    early.level = level; early.hold = hold;
    edge = level == 3 ? eight : six; strips = level == 3 ? 8 : 6;
    double decoder = 0;
    for (int n = 1; n <= fields; n++) {
        const double end = 1e6 + n * 16683.35;
        const uint64_t vsync = (uint64_t)(int64_t)(end + early_levels[level].vsync_us);
        const int bad = poor && n > 8 && n % poor == 0, near_bad = bad || was_bad; /* its last strip can delay the next field's first */
        was_bad = bad;
        late_strip = bad ? 1 + (int)(rnd() % (uint32_t)(strips - 1)) : -1;
        late_us = bad ? 1000 + (int)(rnd() % 9000) : 0;
        for (int k = 0; k < strips; k++) {
            double in = end - (240 - edge[k + 1]) * LINE + 500 + (k == late_strip ? late_us : 0);
            if (in < decoder) in = decoder;
            ready[k] = decoder = in + 200 + (edge[k + 1] - edge[k]) * 38.3;
        }
        cut_off = 0;
        if (bad && poor == 11) cut_off = edge[late_strip] ? edge[late_strip] : 1;
        const uint32_t slot = mem.build_slot = (mem.active_slot + 1u) % SHM3_NSLOTS;
        const uint32_t fmt = SHM3_FMT_YUV | (h == 240 ? SHM3_FMT_FIELD | (n & 1 ? SHM3_FMT_PARITY : 0u) : 0u);
        mem.slot[slot] = (sdr_shm3_slot_t){ .gen = (uint32_t)n, .w = 640, .h = (uint32_t)h, .stride = SHM3_MAX_W, .fmt = fmt };
        /* rows not decoded yet hold what was there before: another picture */
        for (int i = 0; i < SHM3_MAX_W * h / 2; i++) mem.pixels[slot][i] = rnd() * 2654435761u;
        ui_clear(&ui);
        ui_area(&ui, 12, 321, 616, 34);
        char text[16];
        snprintf(text, sizeof text, "-%d dB", 30 + n % 40);
        ui_text(&ui, 12, 351, UI_STATUS, text, UI_WHITE);
        const live_overlay overlay = { .ui = &ui };
        yuv_stage_t st = { .gen = (uint32_t)n, .slot = slot, .w = 640, .h = (uint32_t)h, .stride = SHM3_MAX_W, .fmt = fmt, .aspect = 1 };
        memset(surface, 0x77, OUT);
        cubic_cache_reset(&yuv_cache);
        /* the main loop: the first rows, then the decision */
        clock_us = (uint64_t)ready[0] + 30;
        receiver();
        while (st.done_y < early_levels[level].first && mem.slot[slot].gen) {
            const int to = early_draw(&mem, &st, slot, st.gen, st.done_y, 1080, surface, &yuv_cache, &overlay);
            if (to > st.done_y) st.done_y = to;
            else clock_us += 50, receiver();
        }
        uint64_t v;
        if (early_decide(&early, (uint32_t)n, now_us(), vsync - 2 * BEAM_PERIOD_US, 1, &v) == EARLY_GO) {
            beam_times t = {0};
            const uint32_t before = early.late, first = (uint32_t)st.done_y;
            early_send(&mem, &st, NULL, 0, 0, surface, &overlay, v, &t);
            went++;
            if (t.sent + 1250 > v) FAIL("field %d: pushed too late", n);
            if (early.torn) FAIL("field %d: %u rows after the scan", n, early.torn);
            if (t.finished > early_scan(v, DISP_H)) FAIL("field %d: finished after the scan", n);
            reference((int)slot, want[0]);
            reference((int)mem.active_slot, want[1]);
            int olds = 0;
            for (int y = 0; y < DISP_H; y++) {
                if (row_is(want[0], y)) continue;
                if (!row_is(want[1], y)) FAIL("level %d h=%d field %d: row %d is of neither field", level, h, n, y);
                olds++;
            }
            if (olds && (!near_bad || y_before(first, olds))) FAIL("level %d h=%d field %d: %d old rows without need", level, h, n, olds);
            if (!olds != (early.late == before)) FAIL("field %d: %d old rows, %u late strips", n, olds, early.late - before);
            if (cut_off && !olds) FAIL("field %d: rows of a field that was given up", n);
            /* strips come one after the other: a late one makes the next ones late too, but one run of old rows each */
            if (early.late - before > (uint32_t)strips) FAIL("field %d: %u late strips", n, early.late - before);
            old_rows += olds;
            late += bad && olds;
        } else if (n > 1 + (int)EARLY_STEADY && !near_bad && poor != 11) {
            FAIL("level %d h=%d: field %d did not go early", level, h, n); /* one poor field ends early rows for no other */
        }
        if (cut_off) continue; /* the receiver never finishes it */
        clock_us = (uint64_t)ready[strips - 1] + 10;
        receiver();
        if (mem.slot[slot].rows_ready != (uint32_t)h) FAIL("made-up receiver");
        mem.active_slot = slot;
        mem.commit_seq++;
        early_field(&early, (uint32_t)n, 1, (uint64_t)end + (bad ? 5000 : 0)); /* and its last samples came late */
    }
    printf("level %d h=%d poor=%d hold=%d: %d of %d early, %d with old rows (%d rows)\n", level, h, poor, hold, went, fields, late, old_rows);
    if (poor && (level > 1 || poor == 11) && !late) FAIL("no late strip was made");
    return 0;
}
int main(void)
{
@RUNS@
    return 0;
}
"""
HARNESS = HARNESS.replace("|| y_before(first, olds)", "|| first + (uint32_t)olds > 1080u")
RUNS = """
    for (int level = 1; level <= 3; level++)
        for (int h = 240; h <= 480; h += 240) {
            if (play(level, h, 0, 0, 20) || play(level, h, 3, 0, 90) || play(level, h, 11, 0, 40)) return 1;
            if (play(level, h, 0, 60, 14)) return 1;
        }
    if (play(3, 480, 10, 0, 100) || play(3, 480, 50, 0, 160)) return 1;
"""


def _code(disp: str = DISP) -> str:
    overlay = _between("/* What goes on top of the picture:", "/* Dispatch half the rows", disp)
    send = _between("/* Draws up to `most` rows from y on, as far as they are decoded", "/* Draw SMPTE color bars", disp)
    times = re.search(r"typedef struct \{[^}]*\} beam_times;", disp)[0]
    return HARNESS.replace("@TIMES@", times).replace("@OVERLAY@", overlay).replace("@EARLY@", send).replace("@RUNS@", RUNS)


def _run(tmp_path: Path, code: str, *, h: str | None = None) -> subprocess.CompletedProcess[str]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    if h is not None:
        (tmp_path / "n3_beam.h").write_text(h, encoding="utf-8")
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wno-unused", "-I", str(tmp_path), "-I", str(ROOT), str(src), "-lm", "-o", str(exe)],
                   check=True, timeout=90)
    return subprocess.run([str(exe)], timeout=300, capture_output=True, text=True, cwd=tmp_path)


def test_every_row_is_new_or_of_the_last_complete_field(tmp_path: Path) -> None:
    done = _run(tmp_path, _code())
    assert done.returncode == 0, done.stdout + done.stderr


BEAM = (ROOT / "n3_beam.h").read_text(encoding="utf-8").replace("\r\n", "\n")


@pytest.mark.parametrize("good, bad", [
    ("to = early_draw(shm, st, old, old_gen, y,", "to = early_draw(shm, st, (old + 1u) % SHM3_NSLOTS, shm->slot[(old + 1u) % SHM3_NSLOTS].gen, y,"),
    ("cubic_cache_reset(&yuv_cache_bot[0]); /* no helper works now */", ""),                  # rows of the late strip before
    ("} else if (now >= old_at || to < 0) {", "} else if (now >= old_at + 3000u || to < 0) {"),  # after the scan
    ("return early_scan(v, y) - EARLY_SCAN_US - EARLY_OLD_US;", "return early_scan(v, y) - 9000u;"),   # old rows without need
    ("to > drawn_from ? compose_live_row : NULL, overlay);\n    return __atomic", "NULL, overlay);\n    return __atomic"),
    ("&sl->rows_ready, __ATOMIC_ACQUIRE));\n    if (to > y + most)", "&sl->rows_ready, __ATOMIC_ACQUIRE) + 20);\n    if (to > y + most)"),
    ("        e->end = due;\n        e->odd = 1;", "        e->steady = 0;\n        e->odd = 1;"),       # one poor field ends it
    ("return e->hold && y >= EARLY_HOLD_FROM ? early_scan(v, y - e->hold) : 0;", "return e->hold && y >= EARLY_HOLD_FROM ? early_scan(v, y + 30) : 0;"),
], ids=["wrong_slot", "cache", "too_late", "too_soon", "overlay", "not_ready", "pause", "hold"])
def test_it_sees_a_fault(tmp_path: Path, good: str, bad: str) -> None:
    assert DISP.count(good) + BEAM.count(good) == 1, good
    done = _run(tmp_path, _code(DISP.replace(good, bad)), h=BEAM.replace(good, bad))
    assert done.returncode, done.stdout


def test_the_files_are_read_once_at_start() -> None:
    main = DISP[DISP.index("\nint main("):]
    assert main.count("early_read(") == 1 and main.index("early_read(lcd_step && old_latency < 0);") < main.index("while (!g_stop)")
    assert '"/data/local/tmp/odji/early_rows"' in DISP and '"/data/local/tmp/odji/early_hold"' in DISP
    receiver = DAEMON[DAEMON.index("c_main("):]
    assert receiver.index("g_old_latency = read_old_latency();") < receiver.index("g_race8 = read_rows_ahead() || read_race8();") < receiver.index("spawn_worker_thread(demod_worker_main")


def test_without_the_file_nothing_is_decided_and_the_lcd_is_not_asked() -> None:
    main = DISP[DISP.index("\nint main("):]
    assert "if (early.level) n3_lcd_early_range(" in DISP and DISP.count("n3_lcd_early_range(") == 1
    assert main.count("n3_lcd_want_early(") == main.count("n3_lcd_want_beam(") == 1   # test_one_wish_a_turn
    may = _between("            const int may = ", ";", main)
    for need in ("early.level", "!scan_runs", "!early.whole", "with_rows", "!strip_was", "ic.menu.page == MP_CLOSED", "!ic.scanning", "shm->mode == 1u", "!g_dl.cap", "!g_race.on"):
        assert need in may, need
    assert main.count("early_decide(") == main.count("early_send(") == 1
    assert main.index("if (may && staged.gen") < main.index("early_decide(") < main.index("early_send(")
    assert "if (early.level) early_field(" in main
    assert "if (early.level)\n                snprintf(early_text" in main


def test_one_wish_a_turn(tmp_path: Path) -> None:
    """The watcher, another process, reads the wanted phase at any moment. So a turn of the main loop writes it once: with 0 in
    between it would go back to 60 Hz. And without the file it hears what it always did."""
    code = r"""
#include <stdio.h>
#include "n3_beam.h"
enum { MP_CLOSED, MP_MAIN };
#define STALE_FRAME_US 150000u
static early_state early;
static struct { struct { int page; } menu; } ic;
static uint64_t last_frame_us, at = 10000000;
static uint64_t now_us(void) { return at; }
static void n3_lcd_want_beam(int on, int menu) { printf(" beam %d %d", on, menu); }
static void n3_lcd_want_early(int on, int us, int menu) { printf(" early %d %d %d", on, us, menu); }
static void n3_lcd_menu(int open) { (void)open; }
int main(void)
{
    static const struct { int level, whole, page, ultra, gone; } C[] = {
        { 0, 0, 0, 0, 0 }, { 0, 0, 1, 1, 0 }, { 2, 0, 0, 0, 0 }, { 3, 1, 0, 0, 0 }, { 1, 1, 1, 0, 0 }, { 1, 1, 0, 0, 1 }, };
    for (unsigned i = 0; i < sizeof C / sizeof *C; i++) {
        const int ultra = C[i].ultra, ultra_is_held = 0;
        early = (early_state){ .level = C[i].level, .whole = C[i].whole, .good = EARLY_GOOD_REPORTS };
        ic.menu.page = C[i].page;
        last_frame_us = C[i].gone ? at - 400000 : at;
""" + _between("        const int beam_on = ", "        /* Whole pictures from here on, or a clip.") + r"""
        (void)beam_on;
        printf("\n");
    }
    return 0;
}
"""
    out = _run(tmp_path, code)
    # back to early rows behind the open menu, not when it closes: want_early must not wait for that as a setting does
    assert out.stdout.splitlines() == [" beam 0 0", " beam 1 1", " early 1 -2800 0", " early 0 -7400 0", " early 1 1500 0", " early 1 1500 0"]


def test_bench_files(tmp_path: Path) -> None:
    code = r"""
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "n3_beam.h"
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
static void n3_lcd_early_range(int a, int b) { printf(" range %d %d", a, b); }
""" + _between("static early_state early;", "static int early_held(").replace("EARLY_ROWS_PATH", '"rows"').replace("EARLY_HOLD_PATH", '"hold"') + r"""
int main(void)
{
    static const struct { const char *rows, *hold; int step; } C[] = {
        { NULL, NULL, 1 }, { "1", NULL, 1 }, { "2\n", "20\n", 1 }, { "3", "19", 1 }, { "4", "400", 1 }, { "", "", 1 }, { "3\n", NULL, 0 } };
    for (unsigned i = 0; i < sizeof C / sizeof *C; i++) {
        const char *const text[2] = { C[i].rows, C[i].hold }, *const name[2] = { "rows", "hold" };
        for (int k = 0; k < 2; k++) {
            remove(name[k]);
            if (!text[k]) continue;
            FILE *f = fopen(name[k], "w");
            fputs(text[k], f);
            fclose(f);
        }
        early_read(C[i].step);
        printf(" %d/%d\n", early.level, early.hold);
    }
    return 0;
}
"""
    out = _run(tmp_path, code)
    assert out.stdout.splitlines() == [" 0/0", " range 900 3500 1/0", " range -3200 0 2/20", " range -7900 -4600 3/0", " 0/400", " 0/0", " 0/0"]
    assert out.stderr.count("ignored") == 5


FLOW = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "n3_beam.h"
#include "sdr/sdr_shm3.h"
#define CHECK(c) do { if (!(c)) { printf("line %d, step %d: %s\n", __LINE__, step, #c); return 1; } } while (0)
@TIMES@
typedef struct { uint32_t gen, slot, w, h, stride, fmt; int aspect, done_y; } yuv_stage_t;
typedef struct { int locked; } n3_lcd_info;
typedef int live_overlay;
enum { MP_CLOSED, MP_MAIN };
static int step, list_made = 1, locked = 1, settled = 1, quiet, turns, tails, pushes, stages;
static early_state early;
static sdr_shm3_t mem, *shm = &mem;
static uint64_t at, vsync_now;
static uint64_t now_us(void) { return at; }
static void n3_lcd_say(n3_lcd_info *l) { l->locked = locked; }
static uint64_t n3_lcd_last_vsync(uint64_t t) { return t - (t - vsync_now) % BEAM_PERIOD_US; }
static int n3_lcd_beam_ready(uint64_t t) { (void)t; return settled; }
static int n3_lcd_quiet(void) { return quiet; }
static const live_overlay *early_ui_now(uint64_t t) { (void)t; return list_made ? &list_made : NULL; }
static int prestage_rows(const sdr_shm3_t *s) { (void)s; return 1080; }
static int early_held(void) { return 1; }
static struct { int aspect_16_9, scanning; struct { int page; } menu; } ic = { 1, 0, { MP_CLOSED } };
static struct { int surf; uint32_t gen, slot; } g_rc = { -1, 0, 0 };
static struct { int on; } g_race;
static struct { int cap; } g_dl;
static int rows_now;
static uint64_t try_prestage_yuv(const sdr_shm3_t *s, int a, int most, void *dst, yuv_stage_t *st, uint32_t g, uint32_t sl, const live_overlay *o)
{
    (void)a; (void)most; (void)dst; (void)g; (void)sl; (void)o;
    stages++;
    st->slot = s->build_slot; st->gen = s->slot[st->slot].gen; st->done_y = rows_now;
    return 0;
}
static uint64_t tail_follow(const sdr_shm3_t *s, uint32_t c, int a, int most, void *dst, yuv_stage_t *st, const live_overlay *o)
{ (void)s; (void)c; (void)a; (void)most; (void)dst; (void)st; (void)o; tails++; return 0; }
static void early_send(const sdr_shm3_t *s, const yuv_stage_t *st, void *i, int8_t p, int slot, void *dst, const live_overlay *o, uint64_t v, beam_times *t)
{ (void)s; (void)st; (void)i; (void)p; (void)dst; (void)o; (void)v; if (slot < 0) turns = -1000; pushes++; *t = (beam_times){ at, 0, at + 10000, 9000 }; }
static uint32_t last_commit;
static int pending_slot, strip_was, by_beam_cut, scan_runs;
static yuv_stage_t staged;
static beam_times by_early;
/* two turns of the main loop before the field is complete; the second is woken by its next rows */
static void before_commit(void)
{
    static void *ion_va[1], *disp_inst;
    static int8_t plane;
    static int ui_rows;
    uint64_t prestage_us = 0, pre_since = 0;
    for (int t = 0; t < 2; t++) {
        if (pending_slot < 0) pending_slot = 0;
        const uint64_t pre0 = prestage_us;
        const sdr_shm3_slot_t *building = &mem.slot[mem.build_slot];
        rows_now = t ? 1000 : 600;
        @TURN@
        turns++;
        (void)pre0;
    }
    (void)pre_since; (void)ui_rows;
}
/* 1: this complete field goes no more to VIDEO0 */
static int at_commit(uint32_t sgen, uint64_t *sent_at)
{
    int sent = 0;
    beam_times by_beam = {0};
    @WENT@
    *sent_at = by_beam.sent;
    return sent;
}
static uint32_t n;
/* one field: 1 = it went out early */
static int field(void)
{
    const uint64_t end = 100000000u + ++n * (uint64_t)BEAM_PERIOD_US;
    const int before = pushes;
    uint64_t sent_at;
    vsync_now = end + (uint64_t)(int64_t)early_levels[early.level ? early.level : 2].vsync_us - 100u * BEAM_PERIOD_US;
    mem.build_slot = n % 3u;
    mem.slot[mem.build_slot].gen = n;
    at = end + (uint64_t)(int64_t)early_levels[early.level ? early.level : 2].vsync_us - 3000u;
    staged.gen = 0;
    tails = stages = 0;
    before_commit();
    const int sent = at_commit(n, &sent_at);
    if (pushes - before != sent || pushes - before > 1) return -1;       /* never twice, and never left out */
    if (sent && (sent_at != at || tails || stages != 1)) return -2;      /* and nothing is drawn for it again */
    if (!sent && ((!tails && !g_race.on && !g_dl.cap) || stages != 2)) return -3;                     /* else all as without the file */
    mem.commit_seq++; last_commit++;
    if (early.level) early_field(&early, n, 1, end);
    return sent;
}
int main(void)
{
    mem.mode = 1u;
    for (step = 0; step < 20; step++) CHECK(field() == 0 && !early.decided);          /* without the file */
    for (int level = 1; level <= 3; level++) {
        early.level = level;
        for (step = 0; step < 6; step++) field();
        for (step = 0; step < 50; step++) CHECK(field() == 1);
        /* what asks for complete frames, and does not count against early rows */
        int *const stop[] = { &strip_was, &ic.menu.page, &ic.scanning, &g_race.on, &g_dl.cap, &early.whole };
        for (unsigned i = 0; i < sizeof stop / sizeof *stop; i++) {
            step = 100 + (int)i;
            *stop[i] = 1;
            const uint32_t fields = early.fields;
            for (int k = 0; k < 5; k++) CHECK(field() == 0 && early.fields == fields && !early.in_phase);
            *stop[i] = 0;
            CHECK(field() == 1);
        }
        list_made = 0; CHECK(field() == 0); list_made = 1;
        quiet = 1; CHECK(field() == 0); quiet = 0;
        locked = 0; CHECK(field() == 0); locked = 1;
        settled = 0; CHECK(field() == 0); settled = 1;   /* just locked, or about to change: where the VSYNCs are is not known */
        mem.mode = 2u; CHECK(field() == 0); mem.mode = 1u;
        CHECK(field() == 1);
        /* the thread of n3_scan_out.h sends the pictures: nothing is drawn or sent here */
        const int sent = pushes;
        scan_runs = 1; CHECK(field() == -3 && !stages && !tails && pushes == sent); scan_runs = 0;
        for (step = 0; step < 6; step++) field();
        CHECK(field() == 1);
    }
    return turns < 0;
}
"""


def _flow(disp: str = DISP) -> str:
    turn = _between("            const live_overlay *const with_rows", "            if (by_beam_cut && staged.gen", disp)
    went = _between("        const int went_early = ", "        if (sw == 0 ||", disp)
    times = re.search(r"typedef struct \{[^}]*\} beam_times;", disp)[0]
    return FLOW.replace("@TIMES@", times).replace("@TURN@", turn).replace("@WENT@", went)


def test_a_field_reaches_the_lcd_once(tmp_path: Path) -> None:
    done = _run(tmp_path, _flow())
    assert done.returncode == 0, done.stdout + done.stderr


@pytest.mark.parametrize("good, bad", [
    ("            if (!out && !scan_runs)\n", "            if (!scan_runs)\n"),                                                       # drawn again into the next surface
    ("            sent = 1;\n            by_beam = by_early;", "            by_beam = by_early;"),   # pushed again when complete
    ("            if (!may) early.in_phase = 0;", "            (void)0;"),                  # the menu counts as a weak signal
    ("!strip_was && ic.menu.page == MP_CLOSED && !ic.scanning &&\n", "!strip_was && !ic.scanning &&\n"),
    ("!by_beam_cut && !out && !scan_runs && !g_race.on", "!by_beam_cut && !scan_runs && !g_race.on"),
    ("lcd.locked && n3_lcd_beam_ready(tn) ? n3_lcd_last_vsync(tn) : 0", "lcd.locked ? n3_lcd_last_vsync(tn) : 0"),
], ids=["staged_again", "sent_twice", "menu_counts", "menu", "tail", "just_locked"])
def test_the_main_loop_sees_a_fault(tmp_path: Path, good: str, bad: str) -> None:
    assert DISP.count(good) == 1, good
    assert _run(tmp_path, _flow(DISP.replace(good, bad))).returncode
