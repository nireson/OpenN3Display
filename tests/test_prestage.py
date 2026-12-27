# SPDX-License-Identifier: GPL-3.0-or-later
"""Whole pictures: the upper rows are scaled while the receiver still decodes the field (try_prestage_yuv), the rest and all rows under
the menu, a message or the status line when it is complete (render_yuv_finish, overlay_again). The renderer's own functions must give
the bytes of a picture that is drawn in one go. One thread: that three give the same bytes is test_tail_workers.py."""
from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DISP = (ROOT / "n3_analog_disp.c").read_text(encoding="utf-8").replace("\r\n", "\n")

HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_ui_draw.h"
#include "n3_scale_yuv.h"
#include "sdr/sdr_shm3.h"
#define DISP_H 1080
#define DISP_STRIDE 1920
#define OUT (DISP_STRIDE * 1620u)
#define PRESTAGE_CHUNK 64
#define PRESTAGE_PAR_CHUNK (3 * PRESTAGE_CHUNK)
static uint64_t now_us(void) { return 0; }
static cubic_geometry yuv_geom[2];
static cubic_rows yuv_cache;
typedef struct { uint32_t gen, slot, w, h, stride, fmt; int aspect, done_y; } yuv_stage_t;
static int g_prestage_par, parallel_count;
@OVERLAY@
static void render_yuv_split(const cubic_geometry *g, int par, const uint32_t *src, int pitch, uint8_t *dst,
                             int y0, int y1, cubic_overlay ov_fn, const live_overlay *overlay, int share)
{
    (void)par; (void)share;
    cubic_render_rows(g, &yuv_cache, (const uint8_t *)src, pitch, dst, DISP_STRIDE, y0, y1, ov_fn, overlay);
}
@STAGE@
@FINISH@
static sdr_shm3_t shm;
static uint8_t got[OUT], want[OUT];
static uint32_t seed = 1;
static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 8; }
#define CHECK(c) do { if (!(c)) { printf("round %d, line %d: %s\n", n, __LINE__, #c); return 1; } } while (0)
int main(void)
{
    static uint32_t canvas[CANVAS_W * CANVAS_H];
    static cubic_rows one;
    static ui_list ui;
    yuv_stage_t st = {0};
    int staged = 0;
    shm.magic = SDR_SHM3_MAGIC;
    for (int n = 0; n < 72; n++) {
        const int h = n / 2 % 2 ? 480 : 240, par = h == 240 && n % 2, aspect = n / 4 % 2, most = n % 5 ? 1010 : 1080;
        const uint32_t fmt = SHM3_FMT_YUV | (h == 240 ? SHM3_FMT_FIELD : 0u) | (par ? SHM3_FMT_PARITY : 0u);
        const uint32_t b = shm.build_slot = (shm.active_slot + 1u) % SHM3_NSLOTS;
        uint32_t *px = shm.pixels[b];
        for (int i = 0; i < SHM3_MAX_W * h / 2; i++) px[i] = rnd() * 2654435761u;
        shm.slot[b] = (sdr_shm3_slot_t){ .gen = (uint32_t)n + 1u, .w = CANVAS_W, .h = (uint32_t)h, .stride = SHM3_MAX_W, .fmt = fmt };
        memset(got, 0x77, sizeof got);
        CHECK(!try_prestage_yuv(&shm, aspect, most, got, &st, (uint32_t)n + 9u, b));     /* rows of another field were asked for */
        for (int k = 0; k <= 6; k++) {
            shm.slot[b].rows_ready = (uint32_t)(h * k / 6);
            try_prestage_yuv(&shm, aspect, most, got, &st, 0, 0);
        }
        CHECK(st.gen == (uint32_t)n + 1u && st.done_y > 900 && st.done_y <= most);
        staged += st.done_y;

        /* nothing, a message, the menu and a message that overlaps it, the status line at the bottom, all of them with the receiver's strip */
        const int what = n % 5;
        live_overlay ov = { .strip = { .canvas = canvas }, .ui = &ui };
        ui_clear(&ui);
        if (what == 1 || what == 2 || what == 4) { ui_area(&ui, 200, 178, 240, 22); ui_round(&ui, 200, 178, 240, 22, UI_PANEL); }
        if (what == 2 || what == 4) { ui_area(&ui, 14, 30, 191, 160); ui_round(&ui, 14, 30, 191, 160, UI_PANEL); }
        if (what >= 3) { ui_area(&ui, 12, 321, 616, 34); ui_text(&ui, 12, 333, UI_STATUS, "5865 MHz", UI_WHITE); ui_text(&ui, 12, 351, UI_STATUS, "-40 dB", UI_WHITE); }
        if (what == 4) {
            for (int i = 0; i < SHM3_OVL_W * SHM3_OVL_H; i++) canvas[i] = 0xff000000u | rnd();
            ov.strip.rect[ov.strip.count++] = (overlay_rect){0, SHM3_OVL_H, 0, SHM3_OVL_W};
        }
        render_yuv_finish(px, (unsigned)h, SHM3_MAX_W, fmt, aspect, got, &ov, st.done_y, 0, 1);

        cubic_geometry g = {0};
        cubic_setup(&g, h, aspect, h == 240, par);
        cubic_cache_reset(&one);
        cubic_render_rows(&g, &one, (const uint8_t *)px, 2 * SHM3_MAX_W, want, DISP_STRIDE, 0, DISP_H, compose_live_row, &ov);
        int y = 0;
        while (y < 1620 && !memcmp(want + y * DISP_STRIDE, got + y * DISP_STRIDE, DISP_STRIDE)) y++;
        if (y < 1620) { printf("round %d: h=%d parity %d overlay %d, row %d differs (staged to %d)\n", n, h, par, what, y, st.done_y); return 1; }
        shm.active_slot = b;
    }
    printf("ok, %d rows staged\n", staged);
    return 0;
}
"""


def _run(tmp_path: Path, disp: str) -> subprocess.CompletedProcess[str]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")

    def between(start: str, end: str) -> str:
        assert disp.count(start) == 1, (disp.count(start), start)
        at = disp.index(start)
        return disp[at:disp.index(end, at)]

    code = HARNESS
    for name, start, end in (("OVERLAY", "/* What goes on top of the picture:", "/* Dispatch half the rows"),
                             ("STAGE", "/* Pre-stage ready YUV rows", "/* Lowest output row that may"),
                             ("FINISH", "static void render_yuv_finish(", "#define NBUFS 4")):
        code = code.replace(f"@{name}@", between(start, end))
    (tmp_path / "t.c").write_text(code, encoding="utf-8")
    exe = tmp_path / "t.exe"
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wno-unused", "-I", str(ROOT), str(tmp_path / "t.c"), "-lm", "-o", str(exe)],
                   check=True, timeout=90)
    return subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)


def test_staged_rows_give_the_bytes_of_one_go(tmp_path: Path) -> None:
    done = _run(tmp_path, DISP)
    assert done.returncode == 0, done.stdout + done.stderr


@pytest.mark.parametrize(("good", "bad"), [
    ("        cubic_cache_reset(&yuv_cache);\n        st->gen = gen;", "        st->gen = gen;"),        # rows of the field before
    ("    int par = !!(sl->fmt & SHM3_FMT_PARITY);", "    int par = 0;"),                              # the other field's lines
    (".end * 3 + 1) & ~1;", ".end * 3 - 5) & ~1;"),                                                   # the last rows of a message
    ("                if (y[j][1] > y1) y1 = y[j][1];\n", ""),                                         # the end of two that overlap
], ids=["cache", "parity", "edge", "overlap"])
def test_it_sees_a_fault(tmp_path: Path, good: str, bad: str) -> None:
    assert DISP.count(good) == 1, good
    done = _run(tmp_path, DISP.replace(good, bad))
    assert done.returncode, done.stdout
