/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The plan of n3_scan_film: which rows are written when. No drawing, files or clock, so that test_n3_scan_plan.c can run it against
 * a simulated LCD.
 *
 * A surface goes to VIDEO0 with its blocks in the old colour. Each block is written in the new colour while the LCD is on its way
 * to it, a few rows at a time, every row the same time ahead of the scan. A row that the display has read by then shows the old
 * colour. Every refresh gets a new surface, so a block keeps its colour for as long as the time ahead stays the same.
 * Row 0 is counted 33 lines (489 us) after the VSYNC (scan_at). */
#ifndef N3_SCAN_PLAN_H
#define N3_SCAN_PLAN_H
#include "../n3_scan.h" /* the LCD's timing and the VSYNC's clock */

/* This tool draws for the panel's own 60 Hz only: 1 it runs so, 0 no, -1 not known yet. */
static inline int scan_stock(const scan_clock *c)
{
    const int is = scan_lcd_of(c);
    return is < 0 ? -1 : is == 0;
}

#define SCAN_BLOCKS 8
#define SCAN_ROWS 48             /* of a block, */
#define SCAN_CHUNK 4             /* written so many at a time */
#define SCAN_GAP 8               /* refreshes without a new colour after each change of the time ahead */

/* us ahead of the scan. The last one is behind it: its blocks must be old, else the scan is not where we think it is. */
static const int scan_ahead[] = {12000, 8000, 4000, 3000, 2000, 1500, 1000, 500, 0, -1000};
#define SCAN_STEPS ((int)(sizeof scan_ahead / sizeof *scan_ahead))

static int scan_row(int block) { return 60 + 120 * block; }

/* When a row is written, us after the VSYNC (below 0: before it). */
static double scan_write_at(int step, int row) { return scan_at(row) - scan_ahead[step]; }

/* The display takes a surface at its VSYNC and cannot have read it before. A block written before that proves nothing, and is not shown. */
static int scan_shown(int step, int block) { return scan_write_at(step, scan_row(block)) >= 0; }
#endif
