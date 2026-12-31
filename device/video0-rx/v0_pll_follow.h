/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * v0_pll_follow.h - the LCD's pixel clock follows the PC's 60 pictures a second (--pll-follow of n3_video0_rx.c, an
 * experiment, off by default).
 *
 * The LCD of the N3 and the PC each have their own 60 Hz. The two drift apart by some 10 ppm, so the wait of a finished
 * picture for the next VSYNC wanders through a whole refresh, and now and then a picture is shown twice or not at all.
 * Here the LCD's rate is moved by up to 100 ppm, so that each picture is ready V0_PF_TARGET_US before a VSYNC.
 *
 * The facts about the clock are from OpenDJI's findings/mods-and-ui/n3-camera-following.md (commit 804ef69, one N3 with
 * 01.00.0900), the code is our own: 38.4 MHz * (61 + fraction / 2^24) / 2 / 8 = 148.5 MHz, for 2200 x 1125 at 60 Hz.
 *
 * Two parts, both without system calls and with no more libc than the two headers below, tested on a PC by
 * test_v0_pll_follow.c:
 *   v0_pll_*  the register: may it be touched, by how much, and the way back
 *   v0_pf_*   the loop: how far the pictures are from the VSYNCs, and which rate brings them there
 *
 * License: GPL-3.0-or-later, see LICENSE.
 */
#ifndef V0_PLL_FOLLOW_H
#define V0_PLL_FOLLOW_H

#include <stddef.h>
#include <stdint.h>

#define V0_PLL_FLAG_PATH   "/data/local/tmp/odji/exp_pll_follow"

/* ------------------------------------------------------------------------------------------------ the register */

#define V0_PLL_BASE        0xf5e44000u
#define V0_PLL_OFF_MUL     0x124u        /* fraction on, multiplier 61, the other dividers 1 */
#define V0_PLL_OFF_FRAC    0x12cu        /* low 24 bits: the fraction. The only register that is ever written */
#define V0_PLL_OFF_DIV     0x1dcu        /* bits 15..8: 7, the pixel clock divides by 8 */
#define V0_PLL_STOCK_MUL   0xbd24103du
#define V0_PLL_STOCK_FRAC  0x00e00000u
#define V0_PLL_STOCK_DIV   0x030f0703u

/* 61.875 in units of 2^-24. A `delta` is a change of the fraction in the same units: 1 ppm is 1038.09. */
#define V0_PLL_RATIO       ((61ll << 24) + (long long)V0_PLL_STOCK_FRAC)
#define V0_PLL_MAX_PPB     100000        /* 100 ppm */
#define V0_PLL_STEP_PPB    4000          /* 4 ppm at most ... */
#define V0_PLL_TICK_US     50000u        /* ... in 50 ms */
/* Rounded down, so that the limits hold for what is in the register too. */
#define V0_PLL_MAX_DELTA   ((int32_t)(V0_PLL_RATIO * V0_PLL_MAX_PPB / 1000000000ll))
#define V0_PLL_STEP_DELTA  ((int32_t)(V0_PLL_RATIO * V0_PLL_STEP_PPB / 1000000000ll))
_Static_assert(V0_PLL_STOCK_FRAC + V0_PLL_RATIO * V0_PLL_MAX_PPB / 1000000000ll < (1 << 24), "the trim stays in the 24 bits");

#define V0_PLL_CLOSE_NAPS  100           /* how often v0_pll_close() waits for a write in progress */

/* write has no address: this code cannot name another register. Both wait until the access is done. */
typedef struct {
    uint32_t (*read)(void *user, uint32_t off);
    void (*write_frac)(void *user, uint32_t value);
    void *user;
} v0_pll_io_t;

enum {
    V0_PLL_OFF = 0,
    V0_PLL_ARMED,       /* the registers were the known ones: steps are allowed */
    V0_PLL_REFUSED,     /* they were not: nothing is ever written */
    V0_PLL_FAULT        /* they changed, or did not take a value: no more steps, only the way back */
};

/* What the way back found. */
enum {
    V0_PLL_FOREIGN = -1,    /* the clock is not as we left it: nothing was written */
    V0_PLL_STUCK = 0,       /* the register did not take the original value */
    V0_PLL_BACK = 1         /* nothing of ours is in the register */
};

/* One thread at a time calls arm, step and restore. v0_pll_close() may come from any thread and from a signal handler
 * at any moment. */
typedef struct {
    v0_pll_io_t io;
    int state;
    uint32_t orig;      /* what the register held before our first write */
    int32_t delta;      /* our change that is in it now */
    uint32_t ours[2];   /* what it may hold from us. The same value twice; only while a step is under way they differ:
                         * before and after the write */
    uint64_t step_us;   /* newest step */
    int has_step;
    unsigned writes;    /* steps, for the log */
    int dirty;          /* a value of ours may be in the register. Set before the write, cleared after the way back */
    int busy;           /* a step is between its look at `closed` and its end */
    int closed;         /* the program ends: no more steps */
} v0_pll_t;

static inline int v0_pll_verify_stock(uint32_t mul, uint32_t frac, uint32_t div)
{
    return mul == V0_PLL_STOCK_MUL && frac == V0_PLL_STOCK_FRAC && div == V0_PLL_STOCK_DIV;
}

/* The change of the fraction for a change of the rate, rounded to the nearest and inside +-100 ppm. */
static inline int32_t v0_pll_delta(int32_t ppb)
{
    if (ppb >= V0_PLL_MAX_PPB) return V0_PLL_MAX_DELTA;
    if (ppb <= -V0_PLL_MAX_PPB) return -V0_PLL_MAX_DELTA;
    const int64_t n = V0_PLL_RATIO * ppb;               /* below 1.1e14 */
    const int32_t d = (int32_t)((n + (n < 0 ? -500000000ll : 500000000ll)) / 1000000000ll);
    return d > V0_PLL_MAX_DELTA ? V0_PLL_MAX_DELTA : d < -V0_PLL_MAX_DELTA ? -V0_PLL_MAX_DELTA : d;
}

static inline int32_t v0_pll_ppb(int32_t delta)
{
    const int64_t n = (int64_t)delta * 1000000000ll;
    return (int32_t)((n + (n < 0 ? -V0_PLL_RATIO / 2 : V0_PLL_RATIO / 2)) / V0_PLL_RATIO);
}

/* One step from cur towards target. */
static inline int32_t v0_pll_slew(int32_t cur, int32_t target)
{
    if (target > cur) return target - cur > V0_PLL_STEP_DELTA ? cur + V0_PLL_STEP_DELTA : target;
    return cur - target > V0_PLL_STEP_DELTA ? cur - V0_PLL_STEP_DELTA : target;
}

static inline void v0_pll_init(v0_pll_t *p)
{
    *p = (v0_pll_t){ .state = V0_PLL_OFF };
}

/* Reads the three registers, once. Writes nothing. */
static inline int v0_pll_arm(v0_pll_t *p, const v0_pll_io_t *io)
{
    if (p->state != V0_PLL_OFF || __atomic_load_n(&p->closed, __ATOMIC_SEQ_CST)) return 0;
    p->io = *io;
    p->orig = p->ours[0] = p->ours[1] = io->read(io->user, V0_PLL_OFF_FRAC);
    p->state = v0_pll_verify_stock(io->read(io->user, V0_PLL_OFF_MUL), p->orig, io->read(io->user, V0_PLL_OFF_DIV))
               ? V0_PLL_ARMED : V0_PLL_REFUSED;
    return p->state == V0_PLL_ARMED;
}

/* The saved original value, in one write, but only over a value of ours: DJI may have set up the clock anew. The look
 * at the registers is repeated before every try. */
static inline int v0_pll_put_orig(const v0_pll_t *p)
{
    void *const u = p->io.user;
    for (int tries = 0;; tries++) {
        if (p->io.read(u, V0_PLL_OFF_MUL) != V0_PLL_STOCK_MUL || p->io.read(u, V0_PLL_OFF_DIV) != V0_PLL_STOCK_DIV) return V0_PLL_FOREIGN;
        const uint32_t now = p->io.read(u, V0_PLL_OFF_FRAC);
        if (now == p->orig) return V0_PLL_BACK;
        if (now != __atomic_load_n(&p->ours[0], __ATOMIC_SEQ_CST) && now != __atomic_load_n(&p->ours[1], __ATOMIC_SEQ_CST)) return V0_PLL_FOREIGN;
        if (tries == 3) return V0_PLL_STUCK;
        p->io.write_frac(u, p->orig);
    }
}

/* The way back while the program goes on. Writes only if something of ours is in the register. Not V0_PLL_BACK: call
 * it again. The clock may become ours again, and until then a call only reads. */
static inline int v0_pll_restore(v0_pll_t *p)
{
    if (!__atomic_load_n(&p->dirty, __ATOMIC_SEQ_CST)) return V0_PLL_BACK;
    const int r = v0_pll_put_orig(p);
    if (r != V0_PLL_BACK) {
        p->state = V0_PLL_FAULT;
        return r;
    }
    p->delta = 0;
    __atomic_store_n(&p->dirty, 0, __ATOMIC_SEQ_CST);
    return V0_PLL_BACK;
}

/* One step towards target_ppb, at most one in V0_PLL_TICK_US. 1: the register has a new value.
 *
 * Against v0_pll_close(): that one sets `closed` and then writes the original. Here the look at `closed` comes after
 * the write as well. So either this look sees it, and the original is written here, or the close came after the look,
 * and then its write is the later one. */
static inline int v0_pll_step(v0_pll_t *p, int32_t target_ppb, uint64_t now_us)
{
    if (p->state != V0_PLL_ARMED || __atomic_load_n(&p->closed, __ATOMIC_SEQ_CST)) return 0;
    void *const u = p->io.user;
    if (p->io.read(u, V0_PLL_OFF_MUL) != V0_PLL_STOCK_MUL || p->io.read(u, V0_PLL_OFF_DIV) != V0_PLL_STOCK_DIV ||
        p->io.read(u, V0_PLL_OFF_FRAC) != p->orig + (uint32_t)p->delta) {
        /* Somebody else is at this PLL, or a close came in between. Take back what is still ours, and stay away. */
        p->state = V0_PLL_FAULT;
        (void)v0_pll_restore(p);
        return 0;
    }
    const int32_t next = v0_pll_slew(p->delta, v0_pll_delta(target_ppb));
    if (next == p->delta) return 0;
    if (p->has_step) {
        const int64_t since = (int64_t)(now_us - p->step_us);
        if (since < 0) p->step_us = now_us;             /* the clock went back: count from here */
        if (since < (int64_t)V0_PLL_TICK_US) return 0;
    }
    const uint32_t want = p->orig + (uint32_t)next;
    int moved = 0;
    __atomic_store_n(&p->busy, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&p->closed, __ATOMIC_SEQ_CST)) {
        /* In this order the register holds one of the two at every instant, wherever a signal lands. */
        __atomic_store_n(&p->ours[0], p->orig + (uint32_t)p->delta, __ATOMIC_SEQ_CST);
        __atomic_store_n(&p->ours[1], want, __ATOMIC_SEQ_CST);
        __atomic_store_n(&p->dirty, 1, __ATOMIC_SEQ_CST);
        p->io.write_frac(u, want);
        const uint32_t got = p->io.read(u, V0_PLL_OFF_FRAC);
        /* From here on one value is ours: the new one, or the one before if the register did not take it. */
        const uint32_t held = got == p->ours[0] ? got : want;
        __atomic_store_n(&p->ours[0], held, __ATOMIC_SEQ_CST);
        __atomic_store_n(&p->ours[1], held, __ATOMIC_SEQ_CST);
        if (held == want) p->delta = next;
        p->step_us = now_us;
        p->has_step = 1;
        p->writes++;
        if (__atomic_load_n(&p->closed, __ATOMIC_SEQ_CST)) {
            (void)v0_pll_restore(p);
        } else if (got != want) {
            p->state = V0_PLL_FAULT;
            (void)v0_pll_restore(p);
        } else {
            moved = 1;
        }
    }
    __atomic_store_n(&p->busy, 0, __ATOMIC_SEQ_CST);
    /* A close in this very thread saw `busy` and left the last look to us. */
    if (__atomic_load_n(&p->closed, __ATOMIC_SEQ_CST)) (void)v0_pll_restore(p);
    return moved;
}

/* The end. Safe in a signal handler if nap is (it should wait about 1 ms). Waits for a step in progress, but not for
 * ever: the signal may have hit the very thread that steps. Can be called again.
 *
 * No step begins after `closed`. So with none under way the register is final, and once the original is in it, `dirty`
 * goes: whatever the clock is set to later is not ours. A step that is under way does that itself at its end. */
static inline int v0_pll_close(v0_pll_t *p, void (*nap)(void))
{
    __atomic_store_n(&p->closed, 1, __ATOMIC_SEQ_CST);
    const int stepping = __atomic_load_n(&p->busy, __ATOMIC_SEQ_CST);
    int r = V0_PLL_BACK;
    if (__atomic_load_n(&p->dirty, __ATOMIC_SEQ_CST)) r = v0_pll_put_orig(p);
    if (stepping) {
        for (int i = 0; i < V0_PLL_CLOSE_NAPS && __atomic_load_n(&p->busy, __ATOMIC_SEQ_CST); i++) nap();
        r = __atomic_load_n(&p->dirty, __ATOMIC_SEQ_CST) ? v0_pll_put_orig(p) : V0_PLL_BACK;
    }
    if (r == V0_PLL_BACK && !__atomic_load_n(&p->busy, __ATOMIC_SEQ_CST)) __atomic_store_n(&p->dirty, 0, __ATOMIC_SEQ_CST);
    return r;
}

/* ---------------------------------------------------------------------------------------------------- the loop
 *
 * Phase: the time from a picture (decoded, about to be handed to the display) to the next VSYNC. Each picture gives
 * one, against the newest VSYNC stamp, so a dropped picture or a missed stamp does no harm. If the LCD is x ppm faster
 * than the source, the phase shrinks by x us a second. V0_PF_BLOCK pictures make a block, and only the median of a
 * block counts, so single late stamps do nothing.
 *
 * First the rate is measured at the native clock (V0_PF_FIT blocks, about 8.5 s). Within +-V0_PF_RANGE_PPB the loop
 * takes over: rate = measured rate + part of the phase error (PI). Anything else keeps the native clock and is measured
 * again: a 59.94 Hz source, a desktop at 60.02 Hz, 50 or 120 pictures a second.
 *
 * There is no jump to the target at the start: DJI's driver would have to restart the LCD's output for one, and such
 * restarts have made the panel fail (docs/ANALOG_LCD_TIMING.md). So the way there takes up to some minutes. */

#define V0_PF_PERIOD_US    16667         /* a refresh at 60 Hz. The error of the 59.94 Hz timing is 17 us of phase */
#define V0_PF_TARGET_US    4000          /* a picture is ready this long before the VSYNC that shows it */
#define V0_PF_BLOCK        32
#define V0_PF_FIT          16
#define V0_PF_FAR_US       3000          /* a picture this far from the median ... */
#define V0_PF_FAR_MAX      8             /* ... and more than so many of them: no block */
#define V0_PF_BAD_MAX      3             /* so many of those in a row: no 60 Hz cadence */
#define V0_PF_PAUSE_US     500000
#define V0_PF_BLOCK_MAX_US 2000000       /* a block that takes longer is no stream of pictures */
#define V0_PF_RANGE_PPB    90000         /* 10 ppm are left to move the phase */
#define V0_PF_DEAD_US      50
#define V0_PF_LOST_US      (V0_PF_PERIOD_US * 6 / 10)
#define V0_PF_KP           50            /* ppb a us of phase error; settles in about 20 s */
#define V0_PF_KI_NUM       3             /* 0.6 ppb a us and second: 3/5 of 1e-6 ppb a us and us */
#define V0_PF_KI_DEN       5

enum {
    V0_PF_IDLE = 0,     /* no client */
    V0_PF_MEASURE,      /* native clock, measuring */
    V0_PF_FOLLOW,       /* the clock follows */
    V0_PF_RANGE,        /* native clock: the source is too far away. Goes on measuring */
    V0_PF_CADENCE       /* native clock: the pictures do not come at a 60 Hz pace. Goes on measuring */
};

typedef struct {
    int lock;
    uint64_t last_us;               /* newest picture that counted */
    int has_last;
    int32_t blk[V0_PF_BLOCK];       /* phases, continued over the wrap */
    uint32_t blk_n;
    uint64_t blk_us;                /* its first picture */
    int32_t ref;                    /* the phase the next ones are near to */
    int has_ref;
    uint32_t bad;                   /* blocks without a median in a row */
    int32_t fit_y[V0_PF_FIT];       /* medians */
    int32_t fit_t[V0_PF_FIT];       /* ms since the first one */
    uint32_t fit_n;
    uint64_t fit_us;
    uint64_t mid_us;                /* time of the newest median */
    int32_t phase_us;               /* the newest median, for the log and the loop */
    int32_t rate_ppb;               /* the source against the native LCD, as measured */
    int64_t integ;                  /* 1e-6 ppb */
    int32_t want_ppb;
} v0_pf_t;

static inline void v0_pf_init(v0_pf_t *f)
{
    *f = (v0_pf_t){ .lock = V0_PF_IDLE };
}

/* Measure from the beginning. lock: how to call that. */
static inline void v0_pf_reset(v0_pf_t *f, int lock)
{
    const int32_t phase = f->phase_us, rate = f->rate_ppb;
    v0_pf_init(f);
    f->lock = lock;
    f->phase_us = phase;
    f->rate_ppb = rate;
}

/* A client came (1) or went (0). */
static inline void v0_pf_client(v0_pf_t *f, int on)
{
    v0_pf_init(f);
    f->lock = on ? V0_PF_MEASURE : V0_PF_IDLE;
}

/* Into -P/2 .. P/2. */
static inline int32_t v0_pf_wrap(int64_t us)
{
    int32_t r = (int32_t)(us % V0_PF_PERIOD_US);
    if (r > V0_PF_PERIOD_US / 2) r -= V0_PF_PERIOD_US;
    if (r < -(V0_PF_PERIOD_US / 2)) r += V0_PF_PERIOD_US;
    return r;
}

static inline int32_t v0_pf_clamp(int64_t ppb)
{
    return ppb > V0_PLL_MAX_PPB ? V0_PLL_MAX_PPB : ppb < -V0_PLL_MAX_PPB ? -V0_PLL_MAX_PPB : (int32_t)ppb;
}

/* Median of the full block. 0: too many pictures are far from it. Sorts the block. */
static inline int v0_pf_median(int32_t *v, int32_t *med)
{
    for (int i = 1; i < V0_PF_BLOCK; i++) {
        const int32_t x = v[i];
        int k = i;
        for (; k > 0 && v[k - 1] > x; k--) v[k] = v[k - 1];
        v[k] = x;
    }
    *med = (v[V0_PF_BLOCK / 2 - 1] + v[V0_PF_BLOCK / 2]) / 2;
    int far = 0;
    for (int i = 0; i < V0_PF_BLOCK; i++) far += v[i] > *med + V0_PF_FAR_US || v[i] < *med - V0_PF_FAR_US;
    return far <= V0_PF_FAR_MAX;
}

/* Slope of the medians in us a ms, times 1e6: ppb. |t| stays below 32,000 ms and |y| below 150,000 us, so the sums
 * stay below 2e12 and the product below 2.5e18. */
static inline int32_t v0_pf_slope(const v0_pf_t *f)
{
    int64_t st = 0, sy = 0, stt = 0, sty = 0;
    for (int i = 0; i < V0_PF_FIT; i++) {
        const int64_t t = f->fit_t[i], y = (int64_t)f->fit_y[i] - f->fit_y[0];
        st += t;
        sy += y;
        stt += t * t;
        sty += t * y;
    }
    const int64_t den = V0_PF_FIT * stt - st * st;
    if (den <= 0) return INT32_MAX;
    const int64_t ppb = (V0_PF_FIT * sty - st * sy) * 1000000ll / den;
    return ppb > INT32_MAX ? INT32_MAX : ppb < -INT32_MAX ? -INT32_MAX : (int32_t)ppb;
}

/* The loop, once a block: a PI controller with a dead band, whose integral stands still while the output is at its
 * limit. e > 0: the pictures come too early, so the LCD has to run faster. */
static inline void v0_pf_control(v0_pf_t *f, int64_t dt_us)
{
    int32_t e = f->phase_us - V0_PF_TARGET_US;
    e = e > V0_PF_DEAD_US ? e - V0_PF_DEAD_US : e < -V0_PF_DEAD_US ? e + V0_PF_DEAD_US : 0;
    const int64_t out = f->integ / 1000000 + (int64_t)e * V0_PF_KP;
    if (out < V0_PLL_MAX_PPB && out > -V0_PLL_MAX_PPB) {
        f->integ += (int64_t)e * dt_us * V0_PF_KI_NUM / V0_PF_KI_DEN;
        f->integ = (int64_t)v0_pf_clamp(f->integ / 1000000) * 1000000 + f->integ % 1000000;
    }
    f->want_ppb = v0_pf_clamp(f->integ / 1000000 + (int64_t)e * V0_PF_KP);
    f->rate_ppb = v0_pf_clamp(f->integ / 1000000);
}

static inline void v0_pf_block(v0_pf_t *f, uint64_t mid_us)
{
    int32_t med;
    f->blk_n = 0;
    if (!v0_pf_median(f->blk, &med)) {
        if (++f->bad >= V0_PF_BAD_MAX) v0_pf_reset(f, V0_PF_CADENCE);
        return;
    }
    f->bad = 0;
    const int64_t dt = (int64_t)(mid_us - f->mid_us);
    f->mid_us = mid_us;
    f->phase_us = f->ref = med;
    if (f->lock == V0_PF_FOLLOW) {
        const int32_t e = med - V0_PF_TARGET_US;
        /* Farther away than the start can be: the source left the range, or it jumped. */
        if (e > V0_PF_LOST_US || e < -V0_PF_LOST_US) v0_pf_reset(f, V0_PF_MEASURE);
        else v0_pf_control(f, dt);
        return;
    }
    if (f->fit_n == 0u) f->fit_us = mid_us;
    f->fit_t[f->fit_n] = (int32_t)((int64_t)(mid_us - f->fit_us) / 1000);
    f->fit_y[f->fit_n] = med;
    if (++f->fit_n < V0_PF_FIT) return;
    f->fit_n = 0u;
    f->rate_ppb = v0_pf_slope(f);
    if (f->rate_ppb > V0_PF_RANGE_PPB || f->rate_ppb < -V0_PF_RANGE_PPB) {
        f->lock = V0_PF_RANGE;
        return;
    }
    /* From here on the phase is counted from the VSYNC that is nearest to the target. */
    f->phase_us = f->ref = V0_PF_TARGET_US + v0_pf_wrap((int64_t)med - V0_PF_TARGET_US);
    f->integ = (int64_t)f->rate_ppb * 1000000;
    f->lock = V0_PF_FOLLOW;
    v0_pf_control(f, 0);
}

/* A picture left the decoder at t_us; vsync_us is the newest VSYNC stamp (0: none yet). It may be a little later than
 * the picture. */
static inline void v0_pf_frame(v0_pf_t *f, uint64_t t_us, uint64_t vsync_us)
{
    if (f->lock == V0_PF_IDLE || vsync_us == 0u) return;
    const int64_t after = (int64_t)(t_us - vsync_us);
    if (after > 4 * V0_PF_PERIOD_US || after < -4 * V0_PF_PERIOD_US) return;    /* the stamps have stopped */
    if (f->has_last) {
        const int64_t gap = (int64_t)(t_us - f->last_us);
        if (gap < 0 || gap > V0_PF_PAUSE_US) v0_pf_reset(f, V0_PF_MEASURE);
    }
    f->last_us = t_us;
    f->has_last = 1;
    if (!f->has_ref) {
        f->ref = v0_pf_wrap(-after);
        f->has_ref = 1;
    }
    if (f->blk_n == 0u) f->blk_us = t_us;
    f->blk[f->blk_n++] = f->ref + v0_pf_wrap(-after - (int64_t)f->ref);
    const uint64_t took = t_us - f->blk_us;
    if (took > V0_PF_BLOCK_MAX_US) v0_pf_reset(f, V0_PF_CADENCE);
    else if (f->blk_n == V0_PF_BLOCK) v0_pf_block(f, f->blk_us + took / 2u);
}

/* Every V0_PLL_TICK_US: moves the register towards what the loop wants, or takes the trim back when it does not
 * follow. 1: the register has a new value of ours. */
static inline int v0_pf_tick(v0_pf_t *f, v0_pll_t *p, uint64_t now_us)
{
    if (f->has_last) {
        const int64_t quiet = (int64_t)(now_us - f->last_us);
        if (quiet > V0_PF_PAUSE_US || quiet < -V0_PF_PAUSE_US) v0_pf_reset(f, V0_PF_MEASURE);
    }
    if (f->lock == V0_PF_FOLLOW && p->state == V0_PLL_ARMED) return v0_pll_step(p, f->want_ppb, now_us);
    (void)v0_pll_restore(p);
    return 0;
}

/* ------------------------------------------------------------------------------------------------- for the log */

static inline const char *v0_pll_state_name(const v0_pll_t *p, const v0_pf_t *f)
{
    if (p->state == V0_PLL_REFUSED || p->state == V0_PLL_OFF) return "refused";
    if (p->state == V0_PLL_FAULT || f->lock == V0_PF_IDLE || __atomic_load_n(&p->closed, __ATOMIC_SEQ_CST)) return "disarmed";
    return "armed";
}

static inline const char *v0_pf_lock_name(int lock)
{
    switch (lock) {
    case V0_PF_MEASURE: return "measuring";
    case V0_PF_FOLLOW:  return "following";
    case V0_PF_RANGE:   return "out_of_range";
    case V0_PF_CADENCE: return "no_cadence";
    default:            return "none";
    }
}

#endif /* V0_PLL_FOLLOW_H */
