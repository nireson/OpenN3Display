/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_v0_pll_follow.c - host test of v0_pll_follow.h: the register rules (who may write, how much, how often, and
 * that the original value always comes back) and the phase loop, against a simulated LCD whose rate comes from the
 * simulated register. No goggles: the numbers of the loop are a model, not a measurement.
 *
 * License: GPL-3.0-or-later, see LICENSE.
 */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Every atomic operation of the header, and every register access below, is a place where a signal may land. */
static void point(void);
#define __atomic_load_n(p, o) (point(), __atomic_load_n(p, o))
#define __atomic_store_n(p, v, o) (point(), __atomic_store_n(p, v, o))
#include "v0_pll_follow.h"
#undef __atomic_load_n
#undef __atomic_store_n

static int g_fail = 0;
static const char *g_what = "";
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d [%s]: %s\n", __FILE__, __LINE__, g_what, #cond); g_fail++; } } while (0)

/* The numbers of docs/AGENT_KT.md 7.2 item 27, written down here a second time on purpose. */
#define MUL  0xbd24103du
#define FRAC 0x00e00000u
#define DIV  0x030f0703u
static const double RATIO = 61.875 * 16777216.0;   /* 38.4 MHz * 61.875 = 2376 MHz */

/* ------------------------------------------------------------------ fake registers */
typedef struct {
    uint32_t mul, frac, div;
    unsigned reads, writes;
    uint32_t last;             /* newest value written */
    int stuck;                 /* writes are ignored */
    int bad_off;               /* a read outside the three registers */
    void (*at_write)(int after);   /* called before (0) and after (1) each write */
} regs_t;
static regs_t R;

static uint32_t rd(void *u, uint32_t off)
{
    regs_t *r = u;
    point();
    r->reads++;
    if (off == 0x124u) return r->mul;
    if (off == 0x12cu) return __atomic_load_n(&r->frac, __ATOMIC_SEQ_CST);
    if (off == 0x1dcu) return r->div;
    r->bad_off = 1;
    return 0;
}
static void wr(void *u, uint32_t v)
{
    regs_t *r = u;
    point();
    if (r->at_write) r->at_write(0);
    r->writes++;
    r->last = v;
    if (!r->stuck) __atomic_store_n(&r->frac, v, __ATOMIC_SEQ_CST);
    if (r->at_write) r->at_write(1);
}
static unsigned g_naps;
static void nap(void) { g_naps++; }

static void regs_stock(void) { R = (regs_t){ .mul = MUL, .frac = FRAC, .div = DIV }; }
static const v0_pll_io_t IO = { rd, wr, &R };
static double reg_ppm(void) { return ((double)R.frac - (double)FRAC) / RATIO * 1e6; }

/* ------------------------------------------------------------------ constants and arithmetic */
static void test_numbers(void)
{
    g_what = "numbers";
    CHECK(V0_PLL_BASE + V0_PLL_OFF_MUL == 0xf5e44124u);
    CHECK(V0_PLL_BASE + V0_PLL_OFF_FRAC == 0xf5e4412cu);
    CHECK(V0_PLL_BASE + V0_PLL_OFF_DIV == 0xf5e441dcu);
    /* 38.4 MHz * ratio / 2 / 8 is the pixel clock of 2200 x 1125 at 60 Hz */
    CHECK(38400000.0 * (double)V0_PLL_RATIO / 16777216.0 / 2.0 / (double)(((DIV >> 8) & 0xffu) + 1u) == 148500000.0);
    CHECK((double)V0_PLL_RATIO == RATIO);
    CHECK((MUL & 0xfffu) == 61u);

    CHECK(v0_pll_delta(0) == 0);
    int32_t prev = v0_pll_delta(-200000);
    for (int32_t ppb = -200000; ppb <= 200000; ppb += 7) {
        const int32_t d = v0_pll_delta(ppb);
        double want = RATIO * ppb / 1e9;
        const double lim = RATIO * 100e-6;
        if (want > lim) want = floor(lim);
        if (want < -lim) want = -floor(lim);
        CHECK(fabs(d - want) <= 0.5000001 || fabs(fabs(want) - floor(lim)) < 1.0);
        CHECK(fabs(d / RATIO) <= 100e-6);
        CHECK(d >= prev && d == -v0_pll_delta(-ppb));
        prev = d;
    }
    const int32_t wild[] = { 100000, 100001, 1000000, INT32_MAX, INT32_MAX - 1, -100000, -100001, INT32_MIN, INT32_MIN + 1 };
    for (size_t i = 0; i < sizeof wild / sizeof wild[0]; i++) {
        const int32_t d = v0_pll_delta(wild[i]);
        CHECK(d == (wild[i] > 0 ? 103809 : -103809));
        const uint32_t reg = FRAC + (uint32_t)d;
        CHECK((reg >> 24) == 0u && reg != 0u);       /* never leaves the 24-bit field */
        CHECK(abs(v0_pll_ppb(d)) <= 100000 && abs(v0_pll_ppb(d)) >= 99999);
    }
    for (int32_t ppb = -100000; ppb <= 100000; ppb += 13) CHECK(abs(v0_pll_ppb(v0_pll_delta(ppb)) - ppb) <= 1);

    int32_t cur = 0;
    for (int i = 0; i < 25; i++) {
        const int32_t n = v0_pll_slew(cur, 103809);
        CHECK(n > cur && (n - cur) / RATIO <= 4e-6);
        cur = n;
    }
    CHECK(cur > 103700 && cur <= 103809);
    CHECK(v0_pll_slew(cur, 103809) == 103809);
    CHECK(v0_pll_slew(103809, -103809) == 103809 - 4152 && v0_pll_slew(-5, 5) == 5 && v0_pll_slew(7, 7) == 7);
}

/* ------------------------------------------------------------------ the check before arming */
static int arm_with(uint32_t mul, uint32_t frac, uint32_t div)
{
    v0_pll_t p;
    regs_stock();
    R.mul = mul; R.frac = frac; R.div = div;
    v0_pll_init(&p);
    const int ok = v0_pll_arm(&p, &IO);
    CHECK(ok == v0_pll_verify_stock(mul, frac, div));
    CHECK((p.state == V0_PLL_ARMED) == ok);
    if (!ok) {
        /* Refused: nothing that is called afterwards may write. */
        CHECK(p.state == V0_PLL_REFUSED);
        for (int i = 0; i < 100; i++) CHECK(v0_pll_step(&p, 50000, (uint64_t)i * 60000u) == 0);
        CHECK(v0_pll_restore(&p) == 1 && v0_pll_close(&p, nap) == 1);
    }
    CHECK(R.writes == 0 && R.frac == frac && !R.bad_off);
    return ok;
}

static void test_signature(void)
{
    g_what = "signature";
    CHECK(arm_with(MUL, FRAC, DIV) == 1);
    for (int b = 0; b < 32; b++) {
        CHECK(arm_with(MUL ^ (1u << b), FRAC, DIV) == 0);
        CHECK(arm_with(MUL, FRAC ^ (1u << b), DIV) == 0);
        CHECK(arm_with(MUL, FRAC, DIV ^ (1u << b)) == 0);
    }
    CHECK(arm_with(0, 0, 0) == 0);
    CHECK(arm_with(0xffffffffu, 0xffffffffu, 0xffffffffu) == 0);
    CHECK(arm_with(0x67676767u, 0x67676767u, 0x67676767u) == 0);   /* what a blocked /dev/mem read gives on another model */
    CHECK(arm_with(FRAC, MUL, DIV) == 0 && arm_with(DIV, FRAC, MUL) == 0);
    CHECK(arm_with(MUL, FRAC + 4152u, DIV) == 0);                  /* a trim that a killed session left */

    /* Before arming, and after a close, nothing works either. */
    v0_pll_t p;
    regs_stock();
    v0_pll_init(&p);
    CHECK(v0_pll_step(&p, 50000, 1) == 0 && v0_pll_restore(&p) == 1 && v0_pll_close(&p, nap) == 1);
    CHECK(R.reads == 0 && R.writes == 0);
    CHECK(v0_pll_arm(&p, &IO) == 0 && R.writes == 0);              /* closed for good */
}

/* ------------------------------------------------------------------ size and pace of the writes */
static void test_steps(void)
{
    g_what = "steps";
    v0_pll_t p;
    regs_stock();
    v0_pll_init(&p);
    CHECK(v0_pll_arm(&p, &IO));

    /* A burst of calls inside one tick makes one step; the first may come at once. */
    uint64_t t = 1000000;
    CHECK(v0_pll_step(&p, INT32_MAX, t) == 1 && R.frac == FRAC + 4152u);
    for (int i = 1; i < 50; i++) CHECK(v0_pll_step(&p, INT32_MAX, t + (uint64_t)i * 1000u) == 0);
    CHECK(R.writes == 1);
    CHECK(v0_pll_step(&p, INT32_MAX, t + 50000) == 1 && R.writes == 2);

    /* Hours ahead is still one step. Hours back is none, and the pace goes on from there. */
    CHECK(v0_pll_step(&p, INT32_MAX, t + 7200000000ull) == 1 && R.frac == FRAC + 3u * 4152u);
    CHECK(v0_pll_step(&p, INT32_MAX, t) == 0);
    CHECK(v0_pll_step(&p, INT32_MAX, t + 49999) == 0);
    CHECK(v0_pll_step(&p, INT32_MAX, t + 50000) == 1 && R.frac == FRAC + 4u * 4152u);

    /* Up to the limit and not past it, then to the other one; over the wrap of the counter as well. */
    t = UINT64_MAX - 700000u;
    p.step_us = t - 50000u;
    uint32_t prev = R.frac;
    for (int i = 0; i < 200; i++) {
        v0_pll_step(&p, i < 60 ? 5000000 : -5000000, t);
        t += 50000;
        CHECK(fabs(reg_ppm()) <= 100.0);
        CHECK(abs((int)(R.frac - prev)) <= 4152);
        prev = R.frac;
        if (i == 59) CHECK(R.frac == FRAC + 103809u);
    }
    CHECK(R.frac == FRAC - 103809u);

    /* Garbage in: any target, any time. */
    srand(7);
    for (int i = 0; i < 200000; i++) {
        const uint64_t when = ((uint64_t)rand() << 40) ^ ((uint64_t)rand() << 20) ^ (uint64_t)rand();
        const int32_t want = (int32_t)(((uint32_t)rand() << 17) ^ (uint32_t)rand());
        v0_pll_step(&p, want, when);
        CHECK(fabs(reg_ppm()) <= 100.0 && abs((int)(R.frac - prev)) <= 4152);
        prev = R.frac;
    }
    CHECK(v0_pll_restore(&p) == 1 && R.frac == FRAC);
    const unsigned w = R.writes;
    CHECK(v0_pll_restore(&p) == 1 && R.writes == w);               /* nothing of ours is left: no write */
    CHECK(v0_pll_step(&p, 0, 0) == 0 && R.writes == w && !R.bad_off);
}

/* ------------------------------------------------------------------ registers that change or do not obey */
static v0_pll_t *armed_with_trim(v0_pll_t *p)
{
    regs_stock();
    v0_pll_init(p);
    CHECK(v0_pll_arm(p, &IO));
    for (int i = 0; i < 5; i++) CHECK(v0_pll_step(p, 100000, 1000000u + (uint64_t)i * 50000u) == 1);
    CHECK(R.frac == FRAC + 5u * 4152u);
    return p;
}

static void drop_low_bits(int after) { if (after) R.frac &= ~0xffu; }
static void old_trim(int after) { if (after) R.frac = FRAC + 5u * 4152u; }
static void take_it_over(int after) { if (after) R.frac = 0x00800000u; }

static void test_foreign_changes(void)
{
    v0_pll_t p;
    for (int which = 0; which < 4; which++) {
        static const char *const names[] = { "mul changed", "frac changed", "div changed", "all ones" };
        g_what = names[which];
        armed_with_trim(&p);
        if (which == 0) R.mul ^= 0x00100000u;
        if (which == 1) R.frac = 0x00123456u;
        if (which == 2) R.div = 0x030f0903u;
        if (which == 3) R.mul = R.div = 0xffffffffu;
        /* Seen at the next tick, even when the trim would stay as it is. The clock is somebody else's now: no write any
         * more, whoever asks for one. */
        const regs_t set = R;
        CHECK(v0_pll_step(&p, v0_pll_ppb(5 * 4152), 5000000) == 0);
        CHECK(p.state == V0_PLL_FAULT);
        for (int i = 0; i < 100; i++) CHECK(v0_pll_step(&p, 100000, 6000000u + (uint64_t)i * 50000u) == 0);
        CHECK(v0_pll_restore(&p) == V0_PLL_FOREIGN);
        CHECK(R.writes == set.writes && R.mul == set.mul && R.div == set.div && R.frac == set.frac);
        if (which != 1) {
            /* The others come back, with our fraction still in it: then it is ours to take back. */
            const v0_pll_t kept = p;
            R.mul = MUL; R.div = DIV;
            CHECK(v0_pll_restore(&p) == V0_PLL_BACK && R.frac == FRAC && R.writes == set.writes + 1u);
            CHECK(p.state == V0_PLL_FAULT && v0_pll_step(&p, 100000, 60000000) == 0 && R.writes == set.writes + 1u);
            p = kept;                                               /* and now without that */
            R = set;
        }
        CHECK(v0_pll_close(&p, nap) == V0_PLL_FOREIGN && v0_pll_close(&p, nap) == V0_PLL_FOREIGN);
        CHECK(R.writes == set.writes && R.mul == set.mul && R.div == set.div && R.frac == set.frac);
        CHECK(v0_pll_arm(&p, &IO) == 0 && R.writes == set.writes);  /* not again in this session */
    }

    /* Every single bit of the three registers, seen first by the end of the program. */
    g_what = "one bit changed, then the end";
    for (int bit = 0; bit < 96; bit++) {
        armed_with_trim(&p);
        *(bit < 32 ? &R.mul : bit < 64 ? &R.div : &R.frac) ^= 1u << (bit % 32);
        const regs_t set = R;
        CHECK(v0_pll_close(&p, nap) == V0_PLL_FOREIGN);
        CHECK(R.writes == set.writes && R.mul == set.mul && R.div == set.div && R.frac == set.frac);
    }

    /* Our own earlier values are nobody's proof: once a step is done, only its value is ours. */
    g_what = "somebody else sets an earlier value of ours";
    for (int k = 1; k <= 4; k++) {
        for (int how = 0; how < 3; how++) {
            armed_with_trim(&p);
            const unsigned before = R.writes;
            R.frac = FRAC + (uint32_t)k * 4152u;
            if (how == 0) CHECK(v0_pll_close(&p, nap) == V0_PLL_FOREIGN);
            if (how == 1) CHECK(v0_pll_restore(&p) == V0_PLL_FOREIGN);
            if (how == 2) CHECK(v0_pll_step(&p, 100000, 9000000) == 0 && p.state == V0_PLL_FAULT);
            CHECK(R.writes == before && R.frac == FRAC + (uint32_t)k * 4152u);
        }
    }

    g_what = "somebody else sets our newest value after the way back";
    for (int how = 0; how < 2; how++) {
        armed_with_trim(&p);
        CHECK((how ? v0_pll_close(&p, nap) : v0_pll_restore(&p)) == V0_PLL_BACK && R.frac == FRAC);
        const unsigned before = R.writes;
        R.frac = FRAC + 5u * 4152u;
        v0_pll_restore(&p);
        v0_pll_step(&p, 100000, 9000000);
        v0_pll_close(&p, nap);
        v0_pll_close(&p, nap);
        CHECK(R.writes == before && R.frac == FRAC + 5u * 4152u);
    }

    /* Between two tries, too. */
    g_what = "changed while the way back is tried again";
    armed_with_trim(&p);
    R.stuck = 1;
    R.at_write = take_it_over;
    CHECK(v0_pll_close(&p, nap) == V0_PLL_FOREIGN && R.last == FRAC && R.frac == 0x00800000u);
    R.at_write = NULL;

    g_what = "changed by somebody else while nothing of ours is in it";
    armed_with_trim(&p);
    CHECK(v0_pll_restore(&p));
    R.frac = 0x00800000u;
    const unsigned w = R.writes;
    CHECK(v0_pll_step(&p, 50000, 9000000) == 0 && p.state == V0_PLL_FAULT);
    CHECK(v0_pll_close(&p, nap) == 1);
    CHECK(R.writes == w && R.frac == 0x00800000u);

    g_what = "stuck register";
    regs_stock();
    v0_pll_init(&p);
    CHECK(v0_pll_arm(&p, &IO));
    R.stuck = 1;
    CHECK(v0_pll_step(&p, 100000, 1) == 0 && p.state == V0_PLL_FAULT && R.frac == FRAC);
    const unsigned w2 = R.writes;
    for (int i = 0; i < 50; i++) CHECK(v0_pll_step(&p, 100000, (uint64_t)i * 60000u) == 0);
    CHECK(R.writes == w2 && w2 == 1);
    CHECK(v0_pll_close(&p, nap) == V0_PLL_BACK && R.writes == w2);

    g_what = "a step in the middle does not take";
    for (int how = 0; how < 2; how++) {
        armed_with_trim(&p);
        R.stuck = 1;
        CHECK(v0_pll_step(&p, 100000, 9000000) == 0 && p.state == V0_PLL_FAULT);
        CHECK(R.frac == FRAC + 5u * 4152u && p.delta == 5 * 4152);     /* still the value before, and still ours */
        CHECK(v0_pll_restore(&p) == V0_PLL_STUCK);
        R.stuck = 0;
        CHECK((how ? v0_pll_close(&p, nap) : v0_pll_restore(&p)) == V0_PLL_BACK && R.frac == FRAC);
    }

    g_what = "somebody else sets the value that did not take";
    armed_with_trim(&p);
    R.stuck = 1;
    CHECK(v0_pll_step(&p, 100000, 9000000) == 0);
    R.stuck = 0;
    R.frac = FRAC + 6u * 4152u;
    {
        const unsigned before = R.writes;
        CHECK(v0_pll_restore(&p) == V0_PLL_FOREIGN && v0_pll_close(&p, nap) == V0_PLL_FOREIGN && R.writes == before);
    }

    g_what = "somebody else sets a trim of before the way back, in the middle of the next step";
    armed_with_trim(&p);
    CHECK(v0_pll_restore(&p) == V0_PLL_BACK);
    {
        const unsigned before = R.writes;
        R.at_write = old_trim;
        CHECK(v0_pll_step(&p, 100000, 9000000) == 0 && p.state == V0_PLL_FAULT);
        R.at_write = NULL;
        CHECK(R.writes == before + 1u && R.frac == FRAC + 5u * 4152u && v0_pll_close(&p, nap) == V0_PLL_FOREIGN);
    }

    g_what = "stores something else than what was written";
    regs_stock();
    v0_pll_init(&p);
    CHECK(v0_pll_arm(&p, &IO));
    R.at_write = drop_low_bits;
    CHECK(v0_pll_step(&p, 100000, 1) == 0 && p.state == V0_PLL_FAULT);
    CHECK(v0_pll_step(&p, 100000, 9000000) == 0 && v0_pll_close(&p, nap) == V0_PLL_FOREIGN);
    CHECK(R.writes == 1 && fabs(reg_ppm()) <= 4.0);               /* a known limit: one step stays */
    R.at_write = NULL;

    g_what = "the way back does not take";
    armed_with_trim(&p);
    R.stuck = 1;
    const unsigned w3 = R.writes;
    CHECK(v0_pll_restore(&p) == V0_PLL_STUCK && p.state == V0_PLL_FAULT && R.frac != FRAC && R.writes == w3 + 3u);
    CHECK(v0_pll_step(&p, 0, 9000000) == 0);
    R.stuck = 0;
    CHECK(v0_pll_restore(&p) == 1 && R.frac == FRAC);              /* tried again until it is back */
}

/* ------------------------------------------------------------------ the end, at every point of a write */
static v0_pll_t *g_p;
static int g_when, g_closed_at;
static void close_here(int after)
{
    if (g_when < 2 && (after != g_when || g_closed_at)) return;
    if (g_closed_at >= 2) return;
    g_closed_at++;                 /* g_when 2: before the write and after it once more */
    v0_pll_close(g_p, nap);        /* like a signal handler in the very thread that writes */
    CHECK(R.frac == FRAC);         /* the program may end right here */
}

static void test_close(void)
{
    v0_pll_t p;
    g_what = "close with a trim";
    armed_with_trim(&p);
    g_naps = 0;
    CHECK(v0_pll_close(&p, nap) == 1 && R.frac == FRAC && g_naps == 0);
    const unsigned w = R.writes;
    for (int i = 0; i < 50; i++) CHECK(v0_pll_step(&p, 100000, 9000000u + (uint64_t)i * 50000u) == 0);
    CHECK(v0_pll_close(&p, nap) == 1 && R.frac == FRAC);
    CHECK(R.writes - w <= 3);

    for (g_when = 0; g_when < 3; g_when++) {
        g_what = g_when == 2 ? "signals before and after the write" : g_when ? "signal after the write" : "signal before the write";
        armed_with_trim(&p);
        g_p = &p;
        g_closed_at = 0;
        g_naps = 0;
        R.at_write = close_here;
        CHECK(v0_pll_step(&p, 100000, 9000000) == 0);
        CHECK(g_closed_at && R.frac == FRAC);
        CHECK(g_naps > 0 && g_naps <= (g_when == 2 ? 200 : 100));     /* waited for the writer, which is itself, and gave up */
        R.at_write = NULL;
        CHECK(v0_pll_step(&p, 100000, 9900000) == 0 && R.frac == FRAC);
    }

    for (g_when = 0; g_when < 3; g_when++) {
        g_what = g_when == 2 ? "two signals at the very first write" : g_when ? "signal after the very first write" : "signal before the very first write";
        regs_stock();
        v0_pll_init(&p);
        CHECK(v0_pll_arm(&p, &IO));
        g_p = &p;
        g_closed_at = 0;
        R.at_write = close_here;
        CHECK(v0_pll_step(&p, 100000, 9000000) == 0);
        CHECK(g_closed_at == (g_when == 2 ? 2 : 1) && R.frac == FRAC);
        CHECK(!p.dirty && !p.busy);              /* done: nothing is written any more, whatever happens to the clock */
    }

    g_what = "signal during the way back";
    for (g_when = 0; g_when < 2; g_when++) {
        armed_with_trim(&p);
        g_p = &p;
        g_closed_at = 0;
        R.at_write = close_here;
        v0_pll_restore(&p);
        CHECK(g_closed_at && R.frac == FRAC);
        R.at_write = NULL;
        CHECK(v0_pll_close(&p, nap) == 1);
    }
}

/* One signal at every point of a session, and a second one at every point of what follows, also inside the handler of
 * the first. The program may end when a handler returns, so the original has to be there each time. */
static int g_active, g_points, g_first, g_second, g_landed;
static void point(void)
{
    if (!g_active) return;
    const int n = g_points++;
    if (n != g_first && n != g_second) return;
    g_landed++;
    v0_pll_close(g_p, nap);
    CHECK(R.frac == FRAC);
}

static int session(int first, int second)
{
    v0_pll_t p;
    regs_stock();
    v0_pll_init(&p);
    CHECK(v0_pll_arm(&p, &IO));
    g_p = &p;
    g_first = first; g_second = second;
    g_points = g_landed = 0;
    g_active = 1;
    v0_pll_step(&p, 100000, 50000);
    v0_pll_step(&p, 100000, 100000);
    v0_pll_restore(&p);
    v0_pll_step(&p, -100000, 150000);
    v0_pll_step(&p, -100000, 200000);
    g_active = 0;
    if (g_landed) {
        /* The end was final: the register is somebody else's from here on, whatever is in it. */
        CHECK(R.frac == FRAC && !p.dirty && !p.busy);
        const unsigned w = R.writes;
        for (int k = -2; k <= 2; k++) {
            R.frac = FRAC + (uint32_t)(k * 4152);
            v0_pll_step(&p, 100000, 9000000);
            v0_pll_restore(&p);
            v0_pll_close(&p, nap);
        }
        CHECK(R.writes == w);
    }
    return g_points;
}

static void test_a_signal_at_every_point(void)
{
    g_what = "a signal at every point";
    const int all = session(-1, -1);
    CHECK(all > 50 && R.frac == FRAC - 2u * 4152u);
    int pairs = 0;
    for (int a = 0; a < all; a++) {
        const int n = session(a, -1);
        CHECK(g_landed == 1);
        for (int b = a + 1; b < n; b++, pairs++) session(a, b);
    }
    CHECK(pairs > 1000);
}

static void spin(void) { sched_yield(); }
static int g_go;
static void *writer(void *arg)
{
    v0_pll_t *p = arg;
    uint64_t t = 1;
    __atomic_store_n(&g_go, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 1000000 && !__atomic_load_n(&p->closed, __ATOMIC_SEQ_CST); i++) {
        v0_pll_step(p, (i / 60) & 1 ? 100000 : -100000, t += 50000);
        if (i % 97 == 0) v0_pll_restore(p);
    }
    return NULL;
}

static void test_close_from_another_thread(void)
{
    g_what = "close from another thread";
    unsigned moved = 0, ends = 0;
    for (int round = 0; round < 3000; round++) {
        v0_pll_t p;
        pthread_t th;
        regs_stock();
        v0_pll_init(&p);
        CHECK(v0_pll_arm(&p, &IO));
        g_go = 0;
        CHECK(pthread_create(&th, NULL, writer, &p) == 0);
        while (!__atomic_load_n(&g_go, __ATOMIC_SEQ_CST)) sched_yield();
        for (volatile int i = 0; i < round * 7 % 2000; i++) {}
        moved += __atomic_load_n(&R.frac, __ATOMIC_SEQ_CST) != FRAC;
        /* The program may end right after the close, unless the writer got no processor in all that time. */
        const int back = v0_pll_close(&p, spin);
        const int late = __atomic_load_n(&p.busy, __ATOMIC_SEQ_CST);
        CHECK(late || (back == V0_PLL_BACK && R.frac == FRAC));
        ends += !late;
        pthread_join(th, NULL);
        CHECK(R.frac == FRAC && !p.busy);
        CHECK(v0_pll_close(&p, spin) == 1);
    }
    CHECK(moved > 100 && ends > 100);       /* the writer really was at work */
}

/* ------------------------------------------------------------------ the loop against a simulated LCD */
static uint32_t g_seed;
static double noise(void)      /* -1..1 */
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return (double)(g_seed >> 8) / 8388608.0 - 1.0;
}

typedef struct {
    double fps, src_ppm;       /* of the pictures */
    double panel_hz;           /* native rate of the LCD */
    double jitter_us, vs_jitter_us;
    double drop;               /* share of the pictures that never come */
    double start_phase_us;
    double late_every_s, late_us;  /* a VSYNC stamp that is late */
    uint64_t t0;
} sim_t;

typedef struct {
    v0_pll_t reg;
    v0_pf_t pf;
    sim_t s;
    double now, next_vs, next_f, next_tick, n_late;
    uint64_t vs_stamp;
    uint32_t prev;
    double prev_write_at;
    int follow_s;             /* ticks with a lock */
    double max_ppm;
} world_t;

static void world_start(world_t *w, sim_t s)
{
    memset(w, 0, sizeof *w);
    regs_stock();
    g_seed = 12345;
    w->s = s;
    v0_pll_init(&w->reg);
    CHECK(v0_pll_arm(&w->reg, &IO));
    v0_pf_init(&w->pf);
    v0_pf_client(&w->pf, 1);
    w->next_vs = 1000.0;
    w->next_f = 1000.0 + 1e6 / s.panel_hz - s.start_phase_us;
    w->next_tick = 500.0;
    w->n_late = s.late_every_s * 1e6;
    w->prev = FRAC;
    w->prev_write_at = -1e9;
}

static void world_run(world_t *w, double seconds)
{
    const double end = w->now + seconds * 1e6;
    while (1) {
        const double t = fmin(w->next_vs, fmin(w->next_f, w->next_tick));
        if (t > end) break;
        w->now = t;
        if (t == w->next_vs) {
            double st = t + fabs(noise()) * w->s.vs_jitter_us;
            if (w->s.late_every_s > 0 && t > w->n_late) { st += w->s.late_us; w->n_late += w->s.late_every_s * 1e6; }
            w->vs_stamp = w->s.t0 + (uint64_t)st;
            w->next_vs += 1e6 / w->s.panel_hz / (1.0 + reg_ppm() * 1e-6);
        } else if (t == w->next_f) {
            if (w->s.fps > 0) {
                if ((noise() + 1.0) / 2.0 >= w->s.drop) {
                    const double st = t + noise() * w->s.jitter_us;
                    v0_pf_frame(&w->pf, w->s.t0 + (uint64_t)st, w->vs_stamp);
                }
                w->next_f += 1e6 / w->s.fps / (1.0 + w->s.src_ppm * 1e-6);
            } else {
                w->next_f = 1e30;
            }
        } else {
            v0_pf_tick(&w->pf, &w->reg, w->s.t0 + (uint64_t)t);
            w->next_tick += 50000.0;
            if (R.frac != w->prev) {
                if (R.frac != FRAC) {              /* the way back may be one step */
                    CHECK(abs((int)(R.frac - w->prev)) <= 4152);
                    CHECK(t - w->prev_write_at >= 49999.0);
                }
                w->prev = R.frac;
                w->prev_write_at = t;
            }
            CHECK(fabs(reg_ppm()) <= 100.0);
            w->max_ppm = fmax(w->max_ppm, fabs(reg_ppm()));
            w->follow_s += w->pf.lock == V0_PF_FOLLOW;
        }
    }
    w->now = end;
}

/* From the picture to the next VSYNC, as it really is. */
static double true_phase(const world_t *w)
{
    const double p = 1e6 / w->s.panel_hz / (1.0 + reg_ppm() * 1e-6);
    return fmod(fmod(w->next_vs - w->next_f, p) + p, p);
}

static const sim_t PC60 = { .fps = 60, .panel_hz = 60, .jitter_us = 400, .vs_jitter_us = 60, .start_phase_us = 9000, .t0 = 5000000000ull };

static void converges(const char *what, sim_t s, double seconds)
{
    world_t w;
    g_what = what;
    world_start(&w, s);
    world_run(&w, 8.0);
    CHECK(R.writes == 0);                         /* it measures first, at the native clock */
    world_run(&w, seconds);
    double worst = 0, sum = 0;
    for (int i = 0; i < 120; i++) {               /* two more minutes */
        world_run(&w, 1.0);
        CHECK(w.pf.lock == V0_PF_FOLLOW);
        worst = fmax(worst, fabs(true_phase(&w) - V0_PF_TARGET_US));
        sum += reg_ppm();
    }
    printf("%-34s phase within %4.0f us, trim %+7.2f ppm (source %+.2f)\n", what, worst, sum / 120, s.src_ppm);
    CHECK(worst < 500.0);
    CHECK(fabs(sum / 120 - s.src_ppm) < 2.0);
    v0_pf_client(&w.pf, 0);
    v0_pf_tick(&w.pf, &w.reg, s.t0 + (uint64_t)w.now + 1u);
    CHECK(R.frac == FRAC);
}

static void test_convergence(void)
{
    sim_t s = PC60;
    s.src_ppm = -30;  converges("-30 ppm", s, 240);
    s.src_ppm = 45;   converges("+45 ppm", s, 300);
    s.src_ppm = 0;    converges("same rate", s, 240);
    s.src_ppm = -30;
    s.start_phase_us = 100;   converges("-30 ppm, starts just before", s, 240);
    s.start_phase_us = 16500; converges("-30 ppm, starts just after", s, 400);
    s.start_phase_us = 9000;
    s.drop = 0.05;            converges("-30 ppm, 5 % dropped", s, 240);
    s.drop = 0;
    s.jitter_us = 0; s.vs_jitter_us = 0;       converges("no jitter at all", s, 240);
    s.jitter_us = 400; s.vs_jitter_us = 60;
    s.late_every_s = 0.7; s.late_us = 9000;    converges("late VSYNC stamps", s, 240);
    s.late_every_s = 0;
    s.fps = 30;               converges("30 pictures a second", s, 400);
    s.fps = 20;               converges("20 pictures a second", s, 600);
    s.fps = 60;
    s.t0 = UINT64_MAX - 200000000ull;          converges("the counter wraps", s, 240);
    s.t0 = 0;                                  converges("the counter starts at 0", s, 240);
    s.t0 = 0xffffffffull - 100000000ull;       converges("over 2^32", s, 240);
}

/* What the +-100 ppm cannot follow leaves the clock alone. */
static void stays_native(const char *what, sim_t s, double seconds)
{
    world_t w;
    g_what = what;
    world_start(&w, s);
    world_run(&w, seconds);
    printf("%-34s %u writes, lock %s\n", what, R.writes, v0_pf_lock_name(w.pf.lock));
    CHECK(R.writes == 0 && R.frac == FRAC && w.follow_s == 0);
}

static void test_other_sources(void)
{
    sim_t s = PC60;
    s.fps = 60000.0 / 1001.0; stays_native("59.94 on 60 Hz", s, 120);
    s.fps = 60; s.panel_hz = 59.940277;        stays_native("60 on the LCD's 59.94 Hz", s, 120);
    s.panel_hz = 60;
    s.src_ppm = 333;  stays_native("desktop at 60.02 Hz", s, 120);
    s.src_ppm = -150; stays_native("-150 ppm", s, 120);
    s.src_ppm = 0;
    s.fps = 50;       stays_native("50 pictures a second", s, 120);
    s.fps = 120;      stays_native("120 pictures a second", s, 120);
    s.fps = 144;      stays_native("144 pictures a second", s, 120);
    s.fps = 45.3;     stays_native("45.3 pictures a second", s, 120);
    s.fps = 15;       stays_native("15 pictures a second", s, 120);
    s.fps = 60; s.jitter_us = 8333; stays_native("no cadence", s, 120);
    s.jitter_us = 400; s.drop = 1.0; stays_native("no pictures", s, 30);
    s.drop = 0.97;    stays_native("2 pictures a second", s, 60);

    /* At the edge of what it takes on: the limit is reached and never passed. */
    g_what = "limit";
    world_t w;
    s = PC60;
    s.src_ppm = 80;
    world_start(&w, s);
    world_run(&w, 60);
    CHECK(w.follow_s > 0 && w.max_ppm > 99.9 && w.max_ppm <= 100.0);

    /* A source that leaves the range while it is followed. */
    g_what = "leaves the range";
    s.src_ppm = 40; s.start_phase_us = 4500;
    world_start(&w, s);
    world_run(&w, 60);
    CHECK(w.pf.lock == V0_PF_FOLLOW && R.frac != FRAC);
    w.s.src_ppm = 400;
    world_run(&w, 120);
    CHECK(w.pf.lock != V0_PF_FOLLOW && R.frac == FRAC);
    w.s.src_ppm = 40;
    world_run(&w, 400);
    CHECK(w.pf.lock == V0_PF_FOLLOW && fabs(reg_ppm() - 40) < 10);
}

static void test_interruptions(void)
{
    sim_t s = PC60;
    world_t w;
    s.src_ppm = -30;

    g_what = "pause";
    world_start(&w, s);
    world_run(&w, 100);
    CHECK(R.frac != FRAC);
    const double f = w.next_f;
    w.next_f = 1e30;
    world_run(&w, 0.4);
    CHECK(R.frac != FRAC);
    world_run(&w, 0.3);
    CHECK(R.frac == FRAC && w.pf.lock == V0_PF_MEASURE);
    unsigned n = R.writes;
    world_run(&w, 20);
    CHECK(R.writes == n);
    w.next_f = f + 25e6;
    world_run(&w, 8);
    CHECK(R.writes == n);                       /* measured anew, not from what it knew */
    world_run(&w, 300);
    CHECK(w.pf.lock == V0_PF_FOLLOW && fabs(true_phase(&w) - V0_PF_TARGET_US) < 500);

    g_what = "VSYNC stamps stop";
    const double v = w.next_vs;
    w.next_vs = 1e30;
    world_run(&w, 1.0);
    CHECK(R.frac == FRAC && w.pf.lock != V0_PF_FOLLOW);
    n = R.writes;
    world_run(&w, 10);
    CHECK(R.writes == n);
    w.next_vs = v + 660 * 1e6 / 60;

    g_what = "client gone, its last pictures still come";
    world_start(&w, s);
    world_run(&w, 100);
    CHECK(R.frac != FRAC);
    v0_pf_client(&w.pf, 0);
    CHECK(v0_pf_tick(&w.pf, &w.reg, s.t0 + (uint64_t)w.now) == 0 && R.frac == FRAC);
    n = R.writes;
    world_run(&w, 60);
    CHECK(R.writes == n && w.pf.lock == V0_PF_IDLE);
    v0_pf_client(&w.pf, 1);
    world_run(&w, 8);
    CHECK(R.writes == n);
    world_run(&w, 300);
    CHECK(w.pf.lock == V0_PF_FOLLOW && fabs(true_phase(&w) - V0_PF_TARGET_US) < 500);

    g_what = "another client takes over";
    v0_pf_client(&w.pf, 0);
    v0_pf_client(&w.pf, 1);
    v0_pf_tick(&w.pf, &w.reg, s.t0 + (uint64_t)w.now);
    CHECK(R.frac == FRAC && w.pf.lock == V0_PF_MEASURE);

    g_what = "the sender starts its pace anew";
    world_start(&w, s);
    world_run(&w, 200);
    w.next_f += 5000;
    world_run(&w, 300);
    CHECK(w.pf.lock == V0_PF_FOLLOW && fabs(true_phase(&w) - V0_PF_TARGET_US) < 500);

    g_what = "a register fault ends it";
    n = R.writes;
    R.mul = 0;
    world_run(&w, 60);
    CHECK(R.writes == n && R.frac != FRAC && w.reg.state == V0_PLL_FAULT);
    R.mul = MUL;                                /* the thread goes on looking */
    world_run(&w, 1);
    CHECK(R.writes == n + 1u && R.frac == FRAC);
    world_run(&w, 60);
    CHECK(R.writes == n + 1u);

    g_what = "closed";
    world_start(&w, s);
    world_run(&w, 100);
    CHECK(v0_pll_close(&w.reg, nap) == 1 && R.frac == FRAC);
    n = R.writes;
    world_run(&w, 30);
    CHECK(R.writes == n && R.frac == FRAC);
}

/* Any times at all: nothing overflows (UBSan in CI), and the register keeps its rules. */
static void test_hostile_times(void)
{
    g_what = "a gap without a tick";
    {
        v0_pf_t f;
        v0_pf_init(&f);
        v0_pf_client(&f, 1);
        uint64_t at = 1000000;
        for (int i = 0; i < 100; i++) { at += 16667; v0_pf_frame(&f, at, at - 5000); }
        CHECK(f.fit_n == 3u && f.blk_n == 4u);
        at += 499000; v0_pf_frame(&f, at, at - 5000);
        CHECK(f.fit_n == 3u && f.blk_n == 5u);
        at += 501000; v0_pf_frame(&f, at, at - 5000);          /* measured from the beginning, this picture is the first */
        CHECK(f.fit_n == 0u && f.blk_n == 1u && f.lock == V0_PF_MEASURE);
        at += 16667; v0_pf_frame(&f, at, at - 5000);
        at -= 1; v0_pf_frame(&f, at, at - 5000);               /* and when the time goes back */
        CHECK(f.fit_n == 0u && f.blk_n == 1u);
    }

    g_what = "hostile times";
    srand(11);
    for (int round = 0; round < 40; round++) {
        v0_pll_t reg;
        v0_pf_t pf;
        regs_stock();
        v0_pll_init(&reg);
        CHECK(v0_pll_arm(&reg, &IO));
        v0_pf_init(&pf);
        v0_pf_client(&pf, 1);
        uint64_t t = round & 1 ? 0 : UINT64_MAX - 3000000u, vs = t;
        uint32_t prev = R.frac;
        for (int i = 0; i < 40000; i++) {
            const int r = rand() % 1000;
            t += 16667;
            vs = t - (uint64_t)(rand() % 16667);
            if (r == 0) t += 3600000000ull;
            if (r == 1) t -= 3600000000ull;
            if (r == 2) t = ((uint64_t)rand() << 45) ^ ((uint64_t)rand() << 20) ^ (uint64_t)rand();
            if (r == 3) vs = 0;
            if (r == 4) vs = UINT64_MAX;
            if (r == 5) vs = t + 0x8000000000000000ull;
            if (round >= 20 && r > 5) vs = t - 5000u;     /* long stretches with a lock */
            v0_pf_frame(&pf, t, vs);
            if (r == 6) v0_pf_frame(&pf, t, vs);
            v0_pf_tick(&pf, &reg, r == 7 ? 0 : r == 8 ? UINT64_MAX : t);
            CHECK(fabs(reg_ppm()) <= 100.0);
            CHECK(R.frac == FRAC || abs((int)(R.frac - prev)) <= 4152);
            prev = R.frac;
        }
        v0_pll_close(&reg, nap);
        CHECK(R.frac == FRAC && !R.bad_off);
    }
}

int main(void)
{
    test_numbers();
    test_signature();
    test_steps();
    test_foreign_changes();
    test_close();
    test_a_signal_at_every_point();
    test_close_from_another_thread();
    test_convergence();
    test_other_sources();
    test_interruptions();
    test_hostile_times();
    if (g_fail) { fprintf(stderr, "%d checks FAILED\n", g_fail); return 1; }
    puts("v0_pll_follow: ALL PASS");
    return 0;
}
