/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The plan of n3_scan_film: which rows are written when. No drawing, files or clock, so that test_n3_scan_plan.c can run it against
 * a simulated LCD.
 *
 * A surface goes to VIDEO0 with its blocks in the old colour. Each block is written in the new colour while the LCD is on its way
 * to it, a few rows at a time, every row the same time ahead of the scan. A row that the display has read by then shows the old
 * colour. Every refresh gets a new surface, so a block keeps its colour for as long as the time ahead stays the same.
 *
 * Row 0 is counted 33 lines (489 us) after the VSYNC here. early_scan() in n3_beam.h puts it at the VSYNC itself: a time ahead found
 * here is 489 us less there. */
#ifndef N3_SCAN_PLAN_H
#define N3_SCAN_PLAN_H
#include <stdint.h>

#define SCAN_PERIOD_US 16666.667 /* DJI's timing: 148.5 MHz, 2200 x 1125. The LCD is never touched */
#define SCAN_LINE_US (SCAN_PERIOD_US / 1125)
#define SCAN_FIRST 33            /* lines from the VSYNC to row 0: sync 2, back porch 31 */
#define SCAN_PUSH_US 3000        /* a surface goes out so long before its VSYNC; VIDEO0 needs 1250 */
#define SCAN_BLOCKS 8
#define SCAN_ROWS 48             /* of a block, */
#define SCAN_CHUNK 4             /* written so many at a time */
#define SCAN_GAP 8               /* refreshes without a new colour after each change of the time ahead */

/* us ahead of the scan. The last one is behind it: its blocks must be old, else the scan is not where we think it is. */
static const int scan_ahead[] = {12000, 8000, 4000, 3000, 2000, 1500, 1000, 500, 0, -1000};
#define SCAN_STEPS ((int)(sizeof scan_ahead / sizeof *scan_ahead))

static int scan_row(int block) { return 60 + 120 * block; }

/* When the LCD draws a row, us after its VSYNC. */
static double scan_at(int row) { return (SCAN_FIRST + row) * SCAN_LINE_US; }

/* When a row is written, us after the VSYNC (below 0: before it). */
static double scan_write_at(int step, int row) { return scan_at(row) - scan_ahead[step]; }

/* The display takes a surface at its VSYNC and cannot have read it before. A block written before that proves nothing, and is not shown. */
static int scan_shown(int step, int block) { return scan_write_at(step, scan_row(block)) >= 0; }

/* The VSYNC's clock, from stamps that come a little late and never early: it follows the early ones. A delay that all stamps have
 * cannot be seen here; then the times ahead look longer than they are for the display itself, but fit whoever uses the same stamps. */
typedef struct {
    double at;        /* the newest VSYNC; 0: none yet */
    double late, late_most, late_sum; /* the last stamp after it, us; the worst, and the sum, since late_n was 0 */
    unsigned late_n;
    unsigned odd;     /* stamps in a row that fit no VSYNC of this grid */
    double first;     /* where the mean of the period begins, */
    unsigned from;    /* and which VSYNC that was */
    unsigned n, lost; /* VSYNCs on this grid; and times it began anew */
} scan_clock;

static void scan_stamp(scan_clock *c, double t)
{
    const double dt = t - c->at;
    const int k = c->at > 0 && dt > 0 && dt < 8 * SCAN_PERIOD_US ? (int)(dt / SCAN_PERIOD_US + 0.5) : 0;
    const double off = dt - k * SCAN_PERIOD_US;
    if (c->at > 0 && dt > 0 && dt < SCAN_PERIOD_US / 2) return; /* twice for one VSYNC */
    if (k && (off > 3000 || off < -3000) && ++c->odd < 4) { /* one stamp alone does not move the clock */
        c->at += k * SCAN_PERIOD_US;
        c->n += (unsigned)k;
        if (c->late_n && off > c->late_most) c->late_most = off;
        return;
    }
    if (k == 0 || off > 3000 || off < -3000) {
        c->lost += c->at > 0;
        c->at = c->first = t;
        c->n = c->from = c->odd = 0;
        return;
    }
    c->odd = 0;
    c->at += k * SCAN_PERIOD_US + (off < 0 ? off / 4 : (off < 300 ? off : 300) / 16);
    c->late = off > 0 ? off : 0;
    c->late_most = c->late_n && c->late_most > c->late ? c->late_most : c->late;
    c->late_sum = (c->late_n++ ? c->late_sum : 0) + (c->late < 300 ? c->late : 300); /* no more than the clock follows */
    c->n += (unsigned)k;
    if (!c->from && c->n >= 64) { /* the first ones pull the clock into place */
        c->first = c->at;
        c->from = c->n;
    }
}

/* The LCD runs at DJI's 60 Hz: 1 yes, 0 no, -1 not known yet. 59.94 Hz would be 16.7 us off. */
static int scan_stock(const scan_clock *c)
{
    if (c->n < 256) return -1;
    const double period = (c->at - c->first) / (c->n - c->from);
    return period > SCAN_PERIOD_US - 3 && period < SCAN_PERIOD_US + 3;
}
#endif
