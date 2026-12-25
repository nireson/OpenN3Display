/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_scan_plan.h against a simulated LCD that reads every row a fixed time ahead of its scan. Run by tests/test_scan_film.py. */
#include <stdio.h>
#include <stdlib.h>
#include "n3_scan_plan.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static double noise(void)
{
    static uint64_t x = 88172645463325252ull;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return (double)(x >> 11) / 9007199254740992.0;
}

/* The writes of a refresh follow each other, and end before the first one of the next refresh. */
static void test_one_thread_can_do_it(void)
{
    for (int s = 0; s < SCAN_STEPS; ++s) {
        double first = 1e9, last = -1e9;
        int shown = 0;
        for (int b = 0; b < SCAN_BLOCKS; ++b) {
            CHECK(scan_row(b) + SCAN_ROWS <= 1080 && scan_row(b) % 2 == 0);
            if (!scan_shown(s, b)) continue;
            shown++;
            for (int r = scan_row(b); r < scan_row(b) + SCAN_ROWS; r += SCAN_CHUNK) {
                const double at = scan_write_at(s, r);
                CHECK(at > last && at > -SCAN_PUSH_US);
                if (at < first) first = at;
                last = at;
            }
        }
        CHECK(shown >= (scan_ahead[s] == 12000 ? 2 : 4));
        CHECK(first + SCAN_PERIOD_US - last > 300);
    }
}

/* What is read off the picture: the least time ahead whose blocks are new. The display reads nothing before the VSYNC. */
static int seen(double read_ahead, double scan_error, double stamp_late)
{
    int least = -1;
    for (int s = 0; s < SCAN_STEPS; ++s) {
        int fresh = 0, rows = 0;
        for (int b = 0; b < SCAN_BLOCKS; ++b)
            for (int r = scan_row(b); scan_shown(s, b) && r < scan_row(b) + SCAN_ROWS; ++r, ++rows) {
                const double read = scan_at(r) + scan_error - read_ahead;
                fresh += scan_write_at(s, r - r % SCAN_CHUNK) + stamp_late + 30 <= (read > 0 ? read : 0);
            }
        CHECK(fresh == 0 || fresh == rows); /* a step is all old or all new, for every place on the LCD */
        if (fresh) least = scan_ahead[s];
    }
    return least;
}

static void test_the_picture_tells_how_far_the_display_reads_ahead(void)
{
    CHECK(seen(300, 0, 0) == 500);
    CHECK(seen(800, 0, 50) == 1000);
    CHECK(seen(2600, 0, 50) == 3000);
    CHECK(seen(3500, 0, 0) == 4000);
    CHECK(seen(6000, 0, 0) == 8000);
    CHECK(seen(10000, 0, 0) == 12000);
    CHECK(seen(20000, 0, 0) == -1); /* nothing, not even 12 ms ahead: the display takes a copy */
    CHECK(seen(300, 1500, 0) == -1000); /* new though written behind the scan: the scan is not where we think */
}

static void test_clock(void)
{
    scan_clock c = {0};
    const double p = 1e6 / 60;
    CHECK(scan_stock(&c) == -1);
    for (int i = 1; i <= 400; ++i) scan_stamp(&c, 1e6 + i * p + 40 + (i % 50 ? 60 : 900) * noise());
    CHECK(scan_stock(&c) == 1 && !c.lost);
    CHECK(c.at > 1e6 + 400 * p && c.at < 1e6 + 400 * p + 80);
    CHECK(c.late_n > 390 && c.late_most > 200 && c.late_sum / c.late_n < 80);
    scan_stamp(&c, 1e6 + 400 * p + 1000); /* a second stamp for the same VSYNC */
    scan_stamp(&c, 1e6 + 403 * p + 80);   /* two were missed */
    CHECK(c.n >= 402 && !c.lost && c.at < 1e6 + 403 * p + 100);
    scan_stamp(&c, 1e6 + 404.3 * p);      /* one bad stamp changes nothing */
    CHECK(!c.lost && scan_stock(&c) == 1 && c.late_most > 3000);
    scan_stamp(&c, 1e6 + 405 * p + 80);
    CHECK(!c.lost && !c.odd && c.at < 1e6 + 405 * p + 100);
    for (int i = 406; i < 410; ++i) scan_stamp(&c, 1e6 + (i + 0.4) * p); /* another grid: known again only after 256 */
    CHECK(c.lost == 1 && scan_stock(&c) == -1);

    /* One stamp in fifty comes 2 ms late, and the LCD's crystal is 100 ppm off: the clock stays near the true VSYNC. */
    scan_clock bad = {0};
    for (int way = -1; way <= 1; way += 2)
        for (int i = 1; i <= 2000; ++i) {
            const double real = 1e6 * (way + 2) * 100 + i * p * (1 + way * 1e-4);
            scan_stamp(&bad, real + 20 * noise() + (i % 50 ? 0 : 2000));
            CHECK(i < 100 || (bad.at > real - 30 && bad.at < real + 70));
        }

    CHECK(bad.lost == 1 && scan_stock(&bad) == 1); /* minutes without a stamp: a new grid, not a dead one */

    scan_clock ntsc = {0};
    for (int i = 1; i <= 400; ++i) scan_stamp(&ntsc, 1e6 + i * 1001e6 / 60000 + 60 * noise());
    CHECK(scan_stock(&ntsc) == 0); /* 59.94 Hz */
    for (int skip = 60; skip < 66; ++skip) { /* the 64th VSYNC may be one that was missed */
        scan_clock m = {0};
        for (int i = 1; i <= 400; ++i) if (i < skip || i > skip + 4) scan_stamp(&m, 1e6 + i * p + 60 * noise());
        CHECK(scan_stock(&m) == 1);
    }
}

int main(void)
{
    test_one_thread_can_do_it();
    test_the_picture_tells_how_far_the_display_reads_ahead();
    test_clock();
    puts("scan plan: ok");
    return 0;
}
