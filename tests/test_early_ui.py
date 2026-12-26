# SPDX-License-Identifier: GPL-3.0-or-later
"""With early rows (bench file early_rows) the status line and messages are drawn together with the rows of the picture, from the
list of the picture before, so that they no longer delay it. Without the file they are drawn as ever. The renderer's own code (functions and the two places in its main loop) is cut out of
n3_analog_disp.c and must give the bytes of a picture that is drawn in one go once it is complete: with the list of the picture
before while that lies on the same rows, else with the new one."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DISP = (ROOT / "n3_analog_disp.c").read_text(encoding="utf-8").replace("\r\n", "\n")


def _between(start: str, end: str) -> str:
    assert DISP.count(start) == 1, (DISP.count(start), start)
    at = DISP.index(start)
    return DISP[at:DISP.index(end, at)]


HARNESS = r"""
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define UI_ON_TEXT(x, y, w, size, s) ((void)0)
#include "n3_ui_draw.h"
#include "n3_scale_yuv.h"
#include "sdr/sdr_shm3.h"
#define DISP_H 1080
#define DISP_STRIDE 1920
#define BEAM_CUT 560
static uint64_t clock_us = 1000000;
static uint64_t now_us(void) { return clock_us; }
static cubic_geometry yuv_geom[2];
static cubic_rows yuv_cache;
typedef struct { uint32_t gen, slot, w, h, stride, fmt; int aspect, done_y; } yuv_stage_t;
@OVERLAY@
static int g_prestage_par, parallel_count;
#define PRESTAGE_ROWS 1010
#define RESTAGE_MAX (DISP_H / 4)
#define PRESTAGE_CHUNK 64
#define PRESTAGE_PAR_CHUNK (3 * PRESTAGE_CHUNK)
/* one thread: that three give the same bytes is test_tail_workers.py */
static int drawn_rows;
static void render_yuv_split(const cubic_geometry *g, int par, const uint32_t *src, int pitch, uint8_t *dst,
                             int y0, int y1, cubic_overlay ov_fn, const live_overlay *overlay, int share)
{
    (void)par; (void)share;
    cubic_render_rows(g, &yuv_cache, (const uint8_t *)src, pitch, dst, DISP_STRIDE, y0, y1, ov_fn, overlay);
}
@STAGE@
@FINISH@
#define OUT (DISP_STRIDE * 1620u)
static sdr_shm3_t mem, *shm = &mem;
static uint32_t seed = 1;
static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 8; }
static int pick(int n) { return (int)(rnd() % (uint32_t)n); }
static struct { int aspect_16_9; struct { int page; } menu; } ic;
static struct { int on; } g_race;
static struct { int cap; } g_dl;
static struct { int strip_on; } g_rc = {0};
static struct { int status_line; } view;
static struct { int level; uint32_t sent; } early; /* the file is there or not; no row goes out early here */
static int old_latency = -1, scan_runs;
static ui_list ui;
static struct ui_cache status_cache;
static uint32_t work_canvas[CANVAS_W * CANVAS_H], restage_n;
static uint8_t surface[2][OUT], want[OUT];
static uint8_t *ion_va[2] = { surface[0], surface[1] };
static int strip_visible(const uint32_t *s) { return s && s[0] >> 24; }

typedef struct { int db, message, lines, menu, status; } things;
static void make_list(ui_list *l, const things *t)
{
    char s[24];
    ui_clear(l);
    if (t->menu) { ui_area(l, 14, 30, 191, 200); ui_round(l, 14, 30, 191, 200, UI_PANEL); }
    if (t->message) { ui_area(l, 200, 278, 240, 22); ui_round(l, 200, 278, 240, 22, UI_PANEL); ui_text(l, 212, 295, UI_BODY, t->message == 1 ? "Saved DJI_0005.MP4" : "SD card full", UI_FG); }
    l->status = l->count;
    if (!t->status) return;
    ui_area(l, 12, 339 - 18 * t->lines, 616, 16 + 18 * t->lines);
    for (int i = 0; i <= t->lines; i++) {
        snprintf(s, sizeof s, "%d dB", t->db - i);
        ui_text_right(l, 628, 351 - 18 * i, UI_STATUS, s, t->db < -60 ? UI_AMBER : UI_WHITE);
        ui_text(l, 12, 351 - 18 * i, UI_STATUS, "5865 MHz", UI_WHITE);
    }
}
static void reference(const uint32_t *src, int h, uint32_t fmt, const ui_list *l, const uint32_t *strip)
{
    static cubic_rows one;
    static uint32_t canvas[CANVAS_W * CANVAS_H];
    const int par = !!(fmt & SHM3_FMT_PARITY);
    ui_list plain = *l;
    plain.cache = NULL;
    live_overlay ov = { .strip = { .canvas = canvas }, .ui = &plain };
    if (strip) {
        memcpy(canvas, strip, SHM3_OVL_W * SHM3_OVL_H * 4);
        ov.strip.rect[ov.strip.count++] = (overlay_rect){0, SHM3_OVL_H, 0, SHM3_OVL_W};
        overlay_yuv_prepare(&ov.strip);
    }
    cubic_setup(&yuv_geom[par], h, ic.aspect_16_9, !!(fmt & SHM3_FMT_FIELD), par);
    cubic_cache_reset(&one);
    cubic_render_rows(&yuv_geom[par], &one, (const uint8_t *)src, 2 * SHM3_MAX_W, want, DISP_STRIDE, 0, DISP_H, compose_live_row, &ov);
}
#define FAIL(...) do { printf(__VA_ARGS__); return 1; } while (0)
int main(int argc, char **argv)
{
    (void)argv;
    early.level = argc == 1;
    static ui_list was;
    things t = { -40, 0, 0, 0, 1 }, before = t;
    yuv_stage_t staged = {0};
    int ui_rows = PRESTAGE_ROWS, kept = 0, again = 0, whole = 0, slow = 0, have_list = 0, gen = 0;
    uint64_t made = 0;
    mem.magic = SDR_SHM3_MAGIC;
    for (int n = 0; n < ROUNDS; n++) {
        const int slot = n & 1, h = n / 40 % 3 == 1 ? 240 : 480, idle = !pick(25);
        const uint32_t fmt = SHM3_FMT_YUV | (h == 240 ? SHM3_FMT_FIELD | (n & 1 ? SHM3_FMT_PARITY : 0u) : 0u), last_commit = mem.commit_seq;
        uint64_t prestage_us = 0;
        const int by_beam_cut = 0;
        if (n % 64 == 0) ic.aspect_16_9 ^= 1;
        clock_us += idle ? 60000 : 16683;       /* a gap: that list is too old */
        /* the field being decoded */
        mem.flags = n / 100 % 3 ? SHM3_FLAG_TAIL : 0u;
        mem.build_slot = (mem.active_slot + 1u) % SHM3_NSLOTS;
        sdr_shm3_slot_t *b = &mem.slot[mem.build_slot];
        *b = (sdr_shm3_slot_t){ .gen = (uint32_t)++gen, .w = 640, .h = (uint32_t)h, .stride = SHM3_MAX_W, .fmt = fmt };
        uint32_t *px = mem.pixels[mem.build_slot];
        for (int i = 0; i < SHM3_MAX_W * h / 2; i++) px[i] = rnd() * 2654435761u;
        memset(ion_va[slot], 0x77, OUT);
        const int pending_slot = slot, strips = 6;
        const sdr_shm3_slot_t *const building = b;
        struct { uint32_t gen, slot; int surf; } g_raced = { 0, 0, -1 };
#define g_rc g_raced
        for (int k = pick(3); k <= strips; k++) {
            b->rows_ready = (uint32_t)(h * k / strips);
            @TURN@
        }
#undef g_rc
        (void)prestage_us;
        /* complete, with a new list */
        before = t;
        switch (pick(12)) {
        case 0: case 1: case 2: case 3: t.db = -20 - pick(95); break;
        case 4: t.message = pick(3); break;
        case 5: t.lines = pick(3); break;
        case 6: t.menu = !pick(3); break;
        case 7: t.status = !!pick(4); break;
        }
        ic.menu.page = t.menu;
        view.status_line = t.status;
        make_list(&ui, &t);
        mem.ovl[0] = n / 200 % 4 == 3 ? 0xff102030u : 0;
        for (int i = 1; i < 640 * 16; i++) mem.ovl[i] = mem.ovl[0] ? 0xff000000u | rnd() : 0;
        const uint32_t *strip = mem.ovl;
        const uint32_t sidx = mem.build_slot, sgen = (uint32_t)gen, sw = 640, sh = (uint32_t)h, sstride = SHM3_MAX_W, sfmt = fmt;
        const uint64_t start_blit = now_us();
        uint64_t frame_scale = 0, scale_us = 0;
        mem.active_slot = sidx;
        mem.commit_seq++;
        {
            @COMMIT@
            /* what the pilot sees: the list of before on the same rows, else the new one */
            const int same = early.level && have_list && clock_us - made < 40000 && !before.menu && !t.menu &&
                             !!before.message == !!t.message && before.status == t.status && (!t.status || before.lines == t.lines);
            const int old = overlay.ui != &ui;
            if (old != (same && staged_ok)) FAIL("round %d: old list %d, expected %d\n", n, old, same);
            reference(px, h, fmt, old ? &was : &ui, strip_visible(strip) ? strip : NULL);
            if (memcmp(want, ion_va[slot], OUT)) {
                int y = 0;
                while (!memcmp(want + y * DISP_STRIDE, ion_va[slot] + y * DISP_STRIDE, DISP_STRIDE)) y++;
                FAIL("round %d: h=%d row %d differs (old list %d, staged %d to row %d)\n", n, h, y, old, staged_ok, y_from);
            }
            kept += old;
            again += !old && staged_ok;
            whole += !staged_ok;
            /* the point of it all: nothing is left to draw when the field is complete, but a tail the decoder had to finish */
            if (old && mem.flags && !strip_visible(strip)) slow += overlay_again_rows(&overlay, y_from) + DISP_H - y_from;
        }
        staged = (yuv_stage_t){0};
        if (!pick(15)) { have_list = have_list && early_ui.made; continue; } /* this picture was left out (exp_disp_latest) */
        @AFTER@
        was = ui;
        was.cache = NULL;
        have_list = !t.menu;
        made = clock_us;
    }
    if (!early.level ? kept || early_ui.made : !kept || !again || !whole || slow) FAIL("kept %d, again %d, whole %d, rows left %d\n", kept, again, whole, slow);
    printf("ok: %d with the rows, %d drawn again, %d whole\n", kept, again, whole);
    return 0;
}
"""


def _code(disp: str = DISP) -> str:
    global DISP
    keep, DISP = DISP, disp
    try:
        overlay = _between("/* What goes on top of the picture:", "/* Dispatch half the rows")
        stage = _between("/* Pre-stage ready YUV rows", "/* SHM3_FLAG_TAIL: from the last quarter")
        finish = _between("static void render_yuv_finish(", "#define NBUFS 4")
        turn = _between("            const live_overlay *const with_rows", "            const int may = ")
        commit = _between("            int staged_ok = (staged.gen", "            frame_scale = now_us() - start_scale;")
        after = _between("        early_ui_make(&ui, early.level", "        frames++;\n")
    finally:
        DISP = keep
    code = HARNESS
    for name, text in (("OVERLAY", overlay), ("STAGE", stage), ("FINISH", finish), ("TURN", turn), ("COMMIT", commit), ("AFTER", after)):
        code = code.replace(f"@{name}@", text)
    return code.replace("ROUNDS", "700")


def _run(tmp_path: Path, code: str, *args: str) -> subprocess.CompletedProcess[str]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wno-unused", "-I", str(ROOT), str(src), "-lm", "-o", str(exe)], check=True, timeout=90)
    return subprocess.run([str(exe), *args], timeout=300, capture_output=True, text=True)


def test_drawn_with_the_rows_gives_the_same_bytes(tmp_path: Path) -> None:
    done = _run(tmp_path, _code())
    assert done.returncode == 0, done.stdout + done.stderr


def test_without_the_file_the_picture_has_its_own_list(tmp_path: Path) -> None:
    done = _run(tmp_path, _code(), "no early_rows")
    assert done.returncode == 0, done.stdout + done.stderr
    done = _run(tmp_path, _code(DISP.replace("early_ui_make(&ui, early.level && ", "early_ui_make(&ui, early.level + 1 && ")), "no early_rows")
    assert done.returncode, done.stdout


@pytest.mark.parametrize("good, bad", [
    ("* 3) & ~1, y1 = ((int)area[k][i].end * 3 + 1) & ~1;", "* 3) & ~1, y1 = ((int)area[k][i].end * 3 - 5) & ~1;"),  # its last rows
    ("if (overlay->under == overlay->ui) count[1] = count[2] = 0;", "count[2] = 0;"),         # a message that went stays
    ("early_ui.made = 0; /* the cache is this list's now */", ""),                          # another list's cache
    ("const cubic_overlay ov_fn = y1 > drawn_from ? compose_live_row : NULL;", "const cubic_overlay ov_fn = NULL;"),
    ("now - early_ui.made < EARLY_UI_AGE_US ? &on_top", "1 ? &on_top"),                        # a list of long ago
], ids=["edge", "gone", "cache", "not_drawn", "age"])
def test_it_sees_a_fault(tmp_path: Path, good: str, bad: str) -> None:
    assert DISP.count(good) == 1, good
    done = _run(tmp_path, _code(DISP.replace(good, bad)))
    assert done.returncode, done.stdout


def test_wiring() -> None:
    main = DISP[DISP.index("int main(int argc"):]
    assert "early_ui_make(&ui, early.level && !g_race.on && (sfmt & SHM3_FMT_YUV) && ic.menu.page == MP_CLOSED, view.status_line, &status_cache);" in main
    assert main.index("rc = disp_push(disp_inst, plane, desc[slot]);\n            if (!rc && lcd_field)") < main.index("early_ui_make(&ui, early.level &&")
    # and after a field that went out early the list for the next one is made all the same
    assert "early_ui_make(&ui, ic.menu.page == MP_CLOSED, view.status_line, &status_cache);" in _between("            if (went_early) {", "            }\n")
    # every search in the cache for another list makes the early one useless: its parts are the other list's then
    live = main[main.index("        if (!(sfmt & SHM3_FMT_YUV)) {\n            early_ui.made = 0;"):]
    assert len(re.findall(r"early_ui\.made = 0;[^\n]*\n\s+if \(view\.status_line\) ui_cache_find\(&status_cache, &ui\);", live)) == 2
    assert live.count("ui_cache_find(") == 2
