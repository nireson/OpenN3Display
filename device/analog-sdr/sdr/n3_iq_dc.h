/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_iq_dc.h: FM discriminator for the coherent QUAD I/Q stream (int8 I/Q at 15.36 MSPS in, int8 FM out) that tracks
 * the DC offset left in the combined I/Q. On by default (opt-out: the file no_iq_dc) on CPUs with FP16. Live results:
 * docs/ANALOG_RESEARCH.md 41.10 and 44.6.
 *
 * Why: the M7 hook takes one DC estimate per job of up to 2048 samples, while the radio's DC steps about twice per
 * millisecond. An FM carrier stays on a circle whose centre is the DC, so the centre can be measured from the samples:
 * for two samples a, b of one circle, (b - a) . c = (|b|^2 - |a|^2) / 2.
 *
 * Per block of 64 samples:
 *   1. sums over 32 such chords (spans 5 and 8 samples, starts 4 apart)                        n3_dc_sums
 *   2. information filter for the centre: prior from the last block, small drift, the block's
 *      information without its noise share, up to 4 later blocks with falling weight           n3_dc_info4, n3_dc_block
 *   3. when the later blocks do not fit the old centre: their own fit, a chi^2 test, and the
 *      sample where the step happened                                                         n3_dc_fit, n3_dc_cut
 *   4. slow estimate of the I/Q image from the mean square of the chords
 * Per sample, in half precision (n3_dc_tile): DC line off, image off, the 9 FIR taps of n3_iq_demod.h, product with the
 * previous sample, angle by division and a polynomial, click hold. With lift_on (/exp_iq_lift, off by default), while
 * the sync tips are weak (edge of the channel): the taps N3_DC_LIFT around them.
 *
 * Coordinates are the int8 codes as they are. The hook's shift rounds down, so a carrier without DC is centred on
 * (-0.5, -0.5): that is the start value of the centre and does the job of the +0.5 LSB term in n3_iq_demod.h.
 *
 * Output k is centred on input k - 4, as in n3_iq_demod.h. The stage holds back up to N3_DC_HOLD_MAX samples (24 us);
 * n3_iqdc_flush() returns them. n3_iqdc_push() plus n3_iqdc_flush() return exactly one byte per sample, and the bytes do
 * not depend on how the stream was cut into pushes.
 *
 * The NEON path and the plain C path compute the same integers in step 1 and the same half precision values per sample
 * (n3_h_* round like the FP16 instructions). The tracker is one float32 source for both; the compiler may fuse its
 * multiply-adds on AArch64, so its last bit can differ between a host and the goggles.
 * No libc, no libm, no allocation, no tables. The caller must check for FP16 before it uses the stage on AArch64.
 */
#ifndef N3_IQ_DC_H
#define N3_IQ_DC_H

#include <stdint.h>
#include <stddef.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#if !defined(N3_DC_NO_NEON) && !defined(N3_DC_NEON)
#define N3_DC_NEON 1
#endif
#define N3_DC_FP16 __attribute__((target("fullfp16"), noinline))
#define N3_DC_FP16I __attribute__((target("fullfp16"), always_inline))
#else
#define N3_DC_FP16
#define N3_DC_FP16I
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#endif

#define N3_DC_B        64u                                   /* samples per block */
#define N3_DC_LA       4u                                    /* later blocks looked at */
#define N3_DC_REACH    8u                                    /* longest chord */
#define N3_DC_CUT_MAX  (2u * N3_DC_B + 24u)                  /* samples from a block's start on that a search may read */
#define N3_DC_NEED     (N3_DC_B * (1u + N3_DC_LA) + N3_DC_REACH)  /* samples from a block's start on to work on it */
#define N3_DC_HOLD_MAX (N3_DC_NEED + 32u)                    /* most samples held back between two pushes */
#define N3_DC_CAP      2176u                                 /* samples of the work buffer */
#define N3_DC_ROOM     256u                                  /* samples free behind wp after a push */
#define N3_DC_KB       (N3_DC_CAP / N3_DC_B + 2u)

#define N3_DC_DRIFT    0.015f   /* DC drift per block, share of the radius */
#define N3_DC_KAPPA    5.0f     /* noise share taken off a block's information */
#define N3_DC_VMIN     0.2f     /* smallest chord noise, code^2 */
#define N3_DC_LAM      0.7f     /* weight per block of the look-ahead */
#define N3_DC_CHI      40.0f    /* step test, 2 degrees of freedom */
#define N3_DC_CHI1     16.0f    /* the same without the block that says most */
#if defined(N3_DC_CHI0_OFF)
#define N3_DC_CHI0     0.0f     /* host test only: every search does the full fit */
#else
#define N3_DC_CHI0     4.0f     /* the raw step must reach this before the full fit is worth it. Not a proven bound: where the
                                 * DC steps every 60 to 300 samples, about 1 step in 10,000 is missed (none with a limit of
                                 * 0.25). With steps 1600 samples apart or more: none missed in 10,000. */
#endif
#define N3_DC_CHI_ARC  25.0f    /* step test when one block alone shows a clean arc */
#define N3_DC_STEP2    0.0025f  /* smallest step, share of radius^2 */
#define N3_DC_GAP      4.0f     /* information left of the centre after a gap, in 1 / radius^2 */
#define N3_DC_ARC      0.25f    /* clean arc: chord spread per chord, share of radius^2, in both directions */
#define N3_DC_ARC_R    0.12f    /* clean arc: residual, share of radius^2 */
#define N3_DC_DIP      0.62f    /* radius^2 of a block against the slow one: below it the block holds half a sync tip or
                                 * more that the radio's channel filter has weakened */
#define N3_DC_DIP_MAX  2u       /* blocks in a row: a line's tip has no more, a fade has */
#define N3_DC_WEAK_ON  0.34f    /* lowest block of every 16 (one line), mean over 8 lines: tips 7 dB down or more */
#define N3_DC_WEAK_OFF 0.42f    /* above it the tips are strong again. Between 3 and 7 dB the place of a tip in the blocks
                                 * decides whether it is seen as a dip: lifting some and not others moves line edges */

_Static_assert(N3_DC_CUT_MAX <= N3_DC_ROOM, "flush needs room behind the last sample");

typedef float   n3_v4  __attribute__((vector_size(16)));
typedef int32_t n3_v4i __attribute__((vector_size(16)));
#if defined(N3_DC_NEON) || defined(__aarch64__)
typedef float16_t n3_f16;
#else
typedef float n3_f16;           /* holds values already rounded to half precision */
#endif

enum { N3K_XX, N3K_XY, N3K_YY, N3K_BX, N3K_BY, N3K_MM, N3K_SX, N3K_SY, N3K_ZZ, N3K_N, N3K_COUNT };
typedef float n3_dc_sums_t[N3K_COUNT][N3_DC_KB];             /* sums by kind, then by block: 4 blocks load as a vector */

typedef struct { float xx, xy, yy; } n3_dc_sym;
typedef struct { n3_v4 xx, xy, yy, hx, hy, r, p; } n3_dc_info;   /* information, information x centre, residual, radius^2 */

typedef struct {
    int8_t   xi[N3_DC_CAP], xq[N3_DC_CAP];
    n3_dc_sums_t k;
    uint32_t wp, rp, op, kn;    /* samples in, start of the next block, next output, blocks summed */
    float    cx, cy;            /* centre */
    float    v, vo, rm;         /* chord noise around the centre, around the blocks' own centres, slow radius^2 */
    n3_dc_sym j;                /* information of the centre */
    float    u[5];              /* information of the next block: xx xy yy hx hy */
    float    px, py;            /* DC at the middle of the last block */
    float    ax, ay, hx, hy;    /* hold: DC before and after sample hcut of the next output interval */
    uint32_t hcut;
    uint8_t  hold, fresh, cold;     /* hold: 1 no line yet, 2 a step was taken in the last block */
    float    env;               /* mean |I| + |Q| */
    uint8_t  seed;              /* the next block sets env */
    uint8_t  back;              /* the block before rp is still there */
    uint8_t  lift_on;           /* 1: lift weak sync tips. Set by the caller after n3_iqdc_init(); a reset keeps it */
    uint8_t  low, lift;         /* blocks in a row with a dip, up to rp; the last one was lifted */
    uint8_t  weak, dcnt;        /* the tips are weak: lift them; blocks in dmin */
    float    dmin, dip;         /* lowest radius^2 / rm of these 16 blocks, its mean */
    int8_t   pang;              /* last output (click hold) */
    uint32_t starve;
    float    ex, ey, evar, isx, isy, isn, aix, aiy;   /* image: mean, variance, sums, value in use */
    uint32_t icnt, iup;
    n3_f16   wi[8], wq[8];      /* last corrected samples: FIR history */
    n3_f16   pi, pq;            /* last filtered sample */
    uint32_t steps, fits;       /* since start: DC steps taken, full step fits done */
} n3_iqdc_t;

/* ---- half precision in plain C: each result is rounded once, to nearest even, as FP16 instructions do ---- */
static inline float n3_dc_rnd16(double x)
{
    union { double d; uint64_t u; } b, s;
    b.d = x;
    const uint64_t sg = b.u & 0x8000000000000000ull, m = b.u ^ sg;
    const int e = (int)(m >> 52) - 1023;
    if (m > 0x7ff0000000000000ull) return (float)x;
    if (e < -25) { b.u = sg; return (float)b.d; }
    if (e > 15) { b.u = sg | 0x7ff0000000000000ull; return (float)b.d; }
    const uint32_t drop = e < -14 ? 42u + (uint32_t)(-14 - e) : 42u;
    uint64_t f = (m & 0xfffffffffffffull) | 0x10000000000000ull;
    const uint64_t half = 1ull << (drop - 1u), rest = f & ((1ull << drop) - 1ull);
    f >>= drop;
    if (rest > half || (rest == half && (f & 1u))) f++;
    s.u = (uint64_t)(e - 52 + (int)drop + 1023) << 52;
    double r = (double)f * s.d;
    if (r >= 65520.0) { s.u = 0x7ff0000000000000ull; r = s.d; }
    return (float)(sg ? -r : r);
}
static inline float n3_h_add(float a, float b) { return n3_dc_rnd16((double)a + b); }
static inline float n3_h_mul(float a, float b) { return n3_dc_rnd16((double)a * b); }
static inline float n3_h_div(float a, float b) { return n3_dc_rnd16((double)a / b); }
static inline float n3_h_fma(float a, float b, float c) { return n3_dc_rnd16((double)a + (double)b * c); }
static inline float n3_h_fms(float a, float b, float c) { return n3_dc_rnd16((double)a - (double)b * c); }
#if defined(__aarch64__)
#define N3_F16(x) ((float16_t)(x))
#else
#define N3_F16(x) n3_dc_rnd16((double)(x))
#endif

/* FIR taps of n3_iq_demod.h */
#define N3_DC_H0 (12834.0f / 16384.0f)
#define N3_DC_H1 (2870.0f / 16384.0f)
#define N3_DC_H2 (-1385.0f / 16384.0f)
#define N3_DC_H3 (330.0f / 16384.0f)
#define N3_DC_H4 (-40.0f / 16384.0f)
/* The radio's own 10 MHz filter ends at the sync tips: about -3 dB at 4.85 MHz from the centre, -12 at 5.15, -16 at 5.25,
 * -21 at 5.35 (raw four-antenna recordings, all antennas alike). The taps above take another 3 to 4 dB there while the
 * noise inside the channel stays, and the tip is lost first. These lift 5.2 MHz by 9 dB. They are even at 0.7 and 2.9 MHz
 * (within 0.1 dB), where the carrier and the sideband of the colour burst lie, and the sum of |tap| is that of the taps
 * above, so the bound of N3_DC_SCALE holds. Their overall gain is 0.39: it does not touch the angle, only the click hold. */
#define N3_DC_LIFT { 10719.0f / 16384.0f, -2657.0f / 16384.0f, -264.0f / 16384.0f, 1484.0f / 16384.0f, -885.0f / 16384.0f, \
                     0.0f, 0.0f, 0.0f }
#define N3_DC_LIFT_G2 0.1523f   /* gain^2 in the channel */
/* atan on [0, 1], the polynomial of n3_iq_atan_unit() in 1/256 turn */
#define N3_DC_TURN 40.7436654f
#define N3_DC_P0 (0.99997726f * N3_DC_TURN)
#define N3_DC_P1 (-0.33262347f * N3_DC_TURN)
#define N3_DC_P2 (0.19354346f * N3_DC_TURN)
#define N3_DC_P3 (-0.11643287f * N3_DC_TURN)
#define N3_DC_P4 (0.05265332f * N3_DC_TURN)
#define N3_DC_EPS 6.103515625e-05f   /* smallest normal half: 0 / 0 becomes 0 */
/* corrected samples are kept at a quarter of the int8 scale: with DC and samples within +-128 no product passes 65504 */
#define N3_DC_SCALE 0.25f

typedef struct {
    float px, py, sx, sy;       /* DC of sample i of the interval: p + (i + 0.5) / 64 x s ... */
    const n3_f16 *dx, *dy;      /* ... or, when set, one value per sample */
    float g1, g2, be;           /* scale and image */
    float thr;                  /* click hold below this product, < 0: off */
    uint32_t lift;              /* 1: taps N3_DC_LIFT */
} n3_dc_par;

static inline float n3_dc_ramp(uint32_t i) { return ((float)i + 0.5f) * (1.0f / 64.0f); }

/* n samples, the first is sample i0 of the interval. Reference for the NEON path, and its tail. */
static inline void n3_dc_tile_c(n3_iqdc_t *st, const int8_t *xi, const int8_t *xq, uint32_t i0, uint32_t n,
                                const n3_dc_par *P, int8_t *fm)
{
    float wi[8u + N3_DC_B], wq[8u + N3_DC_B];
    for (uint32_t i = 0u; i < 8u; i++) { wi[i] = st->wi[i]; wq[i] = st->wq[i]; }
    const float px = n3_dc_rnd16(P->px), py = n3_dc_rnd16(P->py), sx = n3_dc_rnd16(P->sx), sy = n3_dc_rnd16(P->sy);
    const float g1 = n3_dc_rnd16(P->g1), g2 = n3_dc_rnd16(P->g2), be = n3_dc_rnd16(P->be), thr = n3_dc_rnd16(P->thr);
    static const float taps[2][8] = { { N3_DC_H0, N3_DC_H1, N3_DC_H2, N3_DC_H3, N3_DC_H4, 0.0f, 0.0f, 0.0f }, N3_DC_LIFT };
    const float *const h = taps[P->lift];
    const float h0 = n3_dc_rnd16(h[0]), h1 = n3_dc_rnd16(h[1]), h2 = n3_dc_rnd16(h[2]), h3 = n3_dc_rnd16(h[3]), h4 = n3_dc_rnd16(h[4]);
    const float p0 = n3_dc_rnd16(N3_DC_P0), p1 = n3_dc_rnd16(N3_DC_P1), p2 = n3_dc_rnd16(N3_DC_P2),
                p3 = n3_dc_rnd16(N3_DC_P3), p4 = n3_dc_rnd16(N3_DC_P4);
    float pi = st->pi, pq = st->pq;
    int8_t pang = st->pang;
    for (uint32_t i = 0u; i < n; i++) {
        const float t = n3_dc_ramp(i0 + i);
        const float dx = P->dx ? (float)P->dx[i] : n3_h_fma(px, t, sx), dy = P->dy ? (float)P->dy[i] : n3_h_fma(py, t, sy);
        const float yi = n3_h_add(xi[i], -dx), yq = n3_h_add(xq[i], -dy);
        wi[8u + i] = n3_h_fms(n3_h_mul(yi, g1), yq, be);
        wq[8u + i] = n3_h_fms(n3_h_mul(yq, g2), yi, be);
        const float *a = wi + 4u + i, *q = wq + 4u + i;
        float fi = n3_h_mul(a[0], h0), fq = n3_h_mul(q[0], h0);
        fi = n3_h_fma(fi, n3_h_add(a[-1], a[1]), h1); fq = n3_h_fma(fq, n3_h_add(q[-1], q[1]), h1);
        fi = n3_h_fma(fi, n3_h_add(a[-2], a[2]), h2); fq = n3_h_fma(fq, n3_h_add(q[-2], q[2]), h2);
        fi = n3_h_fma(fi, n3_h_add(a[-3], a[3]), h3); fq = n3_h_fma(fq, n3_h_add(q[-3], q[3]), h3);
        fi = n3_h_fma(fi, n3_h_add(a[-4], a[4]), h4); fq = n3_h_fma(fq, n3_h_add(q[-4], q[4]), h4);
        const float re = n3_h_fma(n3_h_mul(fq, pq), fi, pi), im = n3_h_fms(n3_h_mul(fq, pi), fi, pq);
        pi = fi; pq = fq;
        const float ar = re < 0.0f ? -re : re, ai = im < 0.0f ? -im : im;
        const float hi = ar > ai ? ar : ai, lo = ar > ai ? ai : ar;
        if (hi < thr) { fm[i] = pang; continue; }
        const float r = n3_h_div(lo, hi > N3_DC_EPS ? hi : N3_DC_EPS), r2 = n3_h_mul(r, r);
        float p = n3_h_fma(p3, p4, r2);
        p = n3_h_fma(p2, p, r2); p = n3_h_fma(p1, p, r2); p = n3_h_fma(p0, p, r2);
        float an = n3_h_mul(p, r);                       /* 0 .. 32 */
        if (ai > ar) an = n3_h_add(64.0f, -an);
        if (re < 0.0f) an = n3_h_add(128.0f, -an);       /* 0 .. 128 */
        int c = (int)an;                                 /* nearest, ties to even */
        const float rest = an - (float)c;
        if (rest > 0.5f || (rest == 0.5f && (c & 1))) c++;
        if (im < 0.0f) c = -c;
        pang = (int8_t)(c > 127 ? 127 : c);
        fm[i] = pang;
    }
    for (uint32_t i = 0u; i < 8u; i++) { st->wi[i] = (n3_f16)wi[n + i]; st->wq[i] = (n3_f16)wq[n + i]; }
    st->pi = (n3_f16)pi; st->pq = (n3_f16)pq; st->pang = pang;
}

#if defined(N3_DC_NEON)
/* The same, 32 samples a turn; n is 32 or 64, i0 is 0 or 32. The samples are split by place modulo 4 (one load instruction
 * does it). So a FIR tap is a shift by one or two places inside one of four vectors, the sample before is in the vector
 * next to it, and the four chains of dependent instructions fill each other's gaps on the in-order A55. */
static const float16_t n3_dc_lane[8][8] = {
#define N3_L(p) { (p + 0.5f) / 64, (p + 4.5f) / 64, (p + 8.5f) / 64, (p + 12.5f) / 64, (p + 16.5f) / 64, (p + 20.5f) / 64, (p + 24.5f) / 64, (p + 28.5f) / 64 }
    N3_L(0), N3_L(1), N3_L(2), N3_L(3), N3_L(32), N3_L(33), N3_L(34), N3_L(35)
#undef N3_L
};
/* 9 taps on 32 samples: p the 4 vectors before (places 6 and 7 count), w these. Output k is centred on sample k - 4. */
static inline N3_DC_FP16I void n3_dc_fir4(const float16x8_t p[4], const float16x8_t w[4], float16x8_t H, float16_t *o)
{
    const float16x8_t a0 = vextq_f16(p[0], w[0], 7), a1 = vextq_f16(p[1], w[1], 7), a2 = vextq_f16(p[2], w[2], 7), a3 = vextq_f16(p[3], w[3], 7);
    const float16x8_t b0 = vextq_f16(p[0], w[0], 6), b1 = vextq_f16(p[1], w[1], 6), b2 = vextq_f16(p[2], w[2], 6), b3 = vextq_f16(p[3], w[3], 6);
#define N3_TAPS(c, r1, l1, r2, l2, r3, l3, r4, l4) \
    vfmaq_laneq_f16(vfmaq_laneq_f16(vfmaq_laneq_f16(vfmaq_laneq_f16(vmulq_laneq_f16(c, H, 0), \
        vaddq_f16(l1, r1), H, 1), vaddq_f16(l2, r2), H, 2), vaddq_f16(l3, r3), H, 3), vaddq_f16(l4, r4), H, 4)
    vst1q_f16(o,      N3_TAPS(a0, a1, b3, a2, b2, a3, b1, w[0], b0));
    vst1q_f16(o + 8,  N3_TAPS(a1, a2, a0, a3, b3, w[0], b2, w[1], b1));
    vst1q_f16(o + 16, N3_TAPS(a2, a3, a1, w[0], a0, w[1], b3, w[2], b2));
    vst1q_f16(o + 24, N3_TAPS(a3, w[0], a2, w[1], a1, w[2], a0, w[3], b3));
#undef N3_TAPS
}
/* n samples of one channel; h: the last 8 samples before them, then the last 8 of them; H: the taps, centre first */
static inline N3_DC_FP16I void n3_dc_fir(n3_f16 h[8], const float16_t *x, float16_t *o, uint32_t n, float16x8_t H)
{
    float16x8x4_t p = { { H, H, H, H } };
    p = vld4q_lane_f16(h, p, 6); p = vld4q_lane_f16(h + 4, p, 7);
    const float16x8x4_t w = { { vld1q_f16(x), vld1q_f16(x + 8), vld1q_f16(x + 16), vld1q_f16(x + 24) } };
    n3_dc_fir4(p.val, w.val, H, o);
    if (n == 32u) { vst4q_lane_f16(h, w, 6); vst4q_lane_f16(h + 4, w, 7); return; }
    const float16x8x4_t z = { { vld1q_f16(x + 32), vld1q_f16(x + 40), vld1q_f16(x + 48), vld1q_f16(x + 56) } };
    n3_dc_fir4(w.val, z.val, H, o + 32);
    vst4q_lane_f16(h, z, 6); vst4q_lane_f16(h + 4, z, 7);
}
N3_DC_FP16 static void n3_dc_tile_neon(n3_iqdc_t *st, const int8_t *xi, const int8_t *xq, uint32_t i0, uint32_t n,
                                       const n3_dc_par *P, int8_t *fm)
{
    float16_t wi[N3_DC_B], wq[N3_DC_B];                  /* corrected samples, 4 vectors a turn */
    float16_t bi[N3_DC_B + 8u], bq[N3_DC_B + 8u];        /* filtered; the vector in front: the sample before in place 7 */
    float16_t mag[N3_DC_B];                              /* the larger product of each sample */
    {
        const float16_t cf[8] = { (float16_t)P->g1, (float16_t)P->g2, (float16_t)P->be, 0.0f, (float16_t)P->px, (float16_t)P->sx,
                                  (float16_t)P->py, (float16_t)P->sy };
        const float16x8_t C = vld1q_f16(cf);
        for (uint32_t i = 0u; i < n; i += 32u) {
            const int8x8x4_t ri = vld4_s8(xi + i), rq = vld4_s8(xq + i);
            float16x8x4_t dx, dy;
            if (P->dx) { dx = vld4q_f16(P->dx + i); dy = vld4q_f16(P->dy + i); }
            else for (uint32_t p = 0u; p < 4u; p++) {
                const float16x8_t t = vld1q_f16(n3_dc_lane[(i0 + i) / 8u + p]);
                dx.val[p] = vfmaq_laneq_f16(vdupq_laneq_f16(C, 4), t, C, 5);
                dy.val[p] = vfmaq_laneq_f16(vdupq_laneq_f16(C, 6), t, C, 7);
            }
            for (uint32_t p = 0u; p < 4u; p++) {
                const float16x8_t yi = vsubq_f16(vcvtq_f16_s16(vmovl_s8(ri.val[p])), dx.val[p]);
                const float16x8_t yq = vsubq_f16(vcvtq_f16_s16(vmovl_s8(rq.val[p])), dy.val[p]);
                vst1q_f16(wi + i + 8u * p, vfmsq_laneq_f16(vmulq_laneq_f16(yi, C, 0), yq, C, 2));
                vst1q_f16(wq + i + 8u * p, vfmsq_laneq_f16(vmulq_laneq_f16(yq, C, 1), yi, C, 2));
            }
        }
    }
    static const float16_t taps[2][8] = { { N3_DC_H0, N3_DC_H1, N3_DC_H2, N3_DC_H3, N3_DC_H4, 0.0f, 0.0f, 0.0f }, N3_DC_LIFT };
    const float16x8_t H = vld1q_f16(taps[P->lift]);
    n3_dc_fir(st->wi, wi, bi + 8, n, H);
    n3_dc_fir(st->wq, wq, bq + 8, n, H);
    static const float16_t poly[8] = { N3_DC_P0, N3_DC_P1, N3_DC_P2, N3_DC_P3, N3_DC_P4, 0.0f, 0.0f, 0.0f };
    const float16x8_t K = vld1q_f16(poly), eps = vdupq_n_f16((float16_t)N3_DC_EPS);
    const uint16x8_t c64 = vdupq_n_u16(0x5400u), c128 = vdupq_n_u16(0x5800u);      /* 64.0 and 128.0 */
    float16x8_t low = vdupq_n_f16((float16_t)65504.0f), oi = vdupq_n_f16(st->pi), oq = vdupq_n_f16(st->pq);
    st->pi = bi[8u + n - 1u]; st->pq = bq[8u + n - 1u];
    for (uint32_t i = 0u; i < n; i += 32u) {
        const float16x8_t li = vld1q_f16(bi + 32u + i), lq = vld1q_f16(bq + 32u + i);
        float16x8_t pi = vextq_f16(oi, li, 7), pq = vextq_f16(oq, lq, 7);
        int8x16_t c[4], s[4];
        for (uint32_t p = 0u; p < 4u; p++) {
            const float16x8_t fi = p == 3u ? li : vld1q_f16(bi + 8u + i + 8u * p), fq = p == 3u ? lq : vld1q_f16(bq + 8u + i + 8u * p);
            const float16x8_t re = vfmaq_f16(vmulq_f16(fq, pq), fi, pi), im = vfmsq_f16(vmulq_f16(fq, pi), fi, pq);
            const float16x8_t ar = vabsq_f16(re), ai = vabsq_f16(im), hi = vmaxq_f16(ar, ai), lo = vminq_f16(ar, ai);
            const float16x8_t r = vdivq_f16(lo, vmaxq_f16(hi, eps)), r2 = vmulq_f16(r, r);
            vst1q_f16(mag + i + 8u * p, hi);
            low = vminq_f16(low, hi);
            float16x8_t g = vfmaq_laneq_f16(vdupq_laneq_f16(K, 3), r2, K, 4);
            g = vfmaq_f16(vdupq_laneq_f16(K, 2), g, r2); g = vfmaq_f16(vdupq_laneq_f16(K, 1), g, r2);
            g = vfmaq_f16(vdupq_laneq_f16(K, 0), g, r2);
            g = vmulq_f16(g, r);                         /* 0 .. 32; then 64 - g and 128 - g as distances */
            g = vabdq_f16(g, vreinterpretq_f16_u16(vminq_u16(vcgtq_f16(ai, ar), c64)));
            g = vabdq_f16(g, vreinterpretq_f16_u16(vminq_u16(vcltzq_f16(re), c128)));
            c[p] = vreinterpretq_s8_s16(vcvtnq_s16_f16(g));
            s[p] = vreinterpretq_s8_u16(vcltzq_f16(im));
            pi = fi; pq = fq;
        }
        oi = li; oq = lq;
        int8x16x2_t o;
        for (uint32_t p = 0u; p < 2u; p++) {             /* the low bytes: places 0 and 2, then 1 and 3 */
            const int8x16_t v = vnegq_s8(vtrn1q_s8(c[p], c[p + 2u]));    /* -128 .. 0; minus that saturates at 127 */
            o.val[p] = vbslq_s8(vreinterpretq_u8_s8(vtrn1q_s8(s[p], s[p + 2u])), v, vqnegq_s8(v));
        }
        vst2q_s8(fm + i, o);
    }
    const float16x8_t thr = vdupq_n_f16((float16_t)P->thr);
    if (vminvq_f16(low) < vgetq_lane_f16(thr, 0)) {      /* held samples repeat the last good one */
        static const uint8_t place[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
        const uint8x16_t id = vld1q_u8(place), zero = vdupq_n_u8(0u);
        int8x16_t last = vdupq_n_s8(st->pang);
        for (uint32_t i = 0u; i < n; i += 32u) {
            uint8x16_t h[2];
            for (uint32_t p = 0u; p < 2u; p++) {
                const uint16x8_t a = vcltq_f16(vld1q_f16(mag + i + 8u * p), thr), b = vcltq_f16(vld1q_f16(mag + i + 16u + 8u * p), thr);
                h[p] = vtrn1q_u8(vreinterpretq_u8_u16(a), vreinterpretq_u8_u16(b));
            }
            for (uint32_t k = 0u; k < 32u; k += 16u) {
                uint8x16_t m = vbicq_u8(id, k ? vzip2q_u8(h[0], h[1]) : vzip1q_u8(h[0], h[1]));
                /* m: place of the last good sample up to here, 0: none */
                m = vmaxq_u8(m, vextq_u8(zero, m, 15)); m = vmaxq_u8(m, vextq_u8(zero, m, 14));
                m = vmaxq_u8(m, vextq_u8(zero, m, 12)); m = vmaxq_u8(m, vextq_u8(zero, m, 8));
                last = vbslq_s8(vceqq_u8(m, zero), last, vqtbl1q_s8(vld1q_s8(fm + i + k), vsubq_u8(m, vdupq_n_u8(1u))));
                vst1q_s8(fm + i + k, last);
                last = vdupq_laneq_s8(last, 15);
            }
        }
    }
    st->pang = fm[n - 1u];
}
#endif

/* output bytes for the samples op .. to of the buffer; i0: place of op in its interval */
static inline uint32_t n3_dc_emit(n3_iqdc_t *st, uint32_t to, uint32_t i0, const n3_dc_par *P, int8_t *fm)
{
    const uint32_t n = to - st->op;
    if (n == 0u) return 0u;
    const int8_t *xi = st->xi + st->op, *xq = st->xq + st->op;
    if (st->fresh) {   /* start: the filter sees the first sample as if it had stood there before */
        const float x = P->dx ? (float)P->dx[0] : P->px, y = P->dy ? (float)P->dy[0] : P->py;
        for (uint32_t i = 0u; i < 8u; i++) {
            st->wi[i] = N3_F16(((float)xi[0] - x) * N3_DC_SCALE);
            st->wq[i] = N3_F16(((float)xq[0] - y) * N3_DC_SCALE);
        }
        st->pi = st->wi[0]; st->pq = st->wq[0];
        st->fresh = 0u;
    }
    uint32_t k = 0u;
#if defined(N3_DC_NEON)
    k = (i0 & 31u) ? 0u : n & ~31u;
    if (k) n3_dc_tile_neon(st, xi, xq, i0, k, P, fm);
#endif
    if (k < n) {
        n3_dc_par T = *P;
        if (T.dx) { T.dx += k; T.dy += k; }
        n3_dc_tile_c(st, xi + k, xq + k, i0 + k, n - k, &T, fm + k);
    }
    st->op = to;
    return n;
}

/* ---- chord sums ---- */
/* sums of ns chord starts, 4 samples apart, into column b. Exact integers, then rounded once to float. */
static inline void n3_dc_sums(const int8_t *x, const int8_t *y, uint32_t ns, n3_dc_sums_t k, uint32_t b)
{
    int32_t xx = 0, xy = 0, yy = 0, bx = 0, by = 0, sx = 0, sy = 0, zz = 0;
    uint64_t mm = 0u;
#if defined(N3_DC_NEON)
    if (ns == 16u) {
        /* One load splits the block by place modulo 4: the starts, and in the next vector the ends 5 samples on, one place
         * further. The ends 8 samples on are the starts two places further. The last ends come from the next 8 samples. */
        const int8x16x4_t xs = vld4q_s8(x), ys = vld4q_s8(y);
        const int8x8_t xt = vld1_s8(x + 64), yt = vld1_s8(y + 64), xu = vuzp1_s8(xt, xt), yu = vuzp1_s8(yt, yt);
        const int8x8_t xw = vuzp1_s8(xu, xu), yw = vuzp1_s8(yu, yu);
        const int8x16_t x0 = xs.val[0], y0 = ys.val[0];
        const int8x16_t x5 = vextq_s8(xs.val[1], vdupq_lane_s8(xt, 1), 1), y5 = vextq_s8(ys.val[1], vdupq_lane_s8(yt, 1), 1);
        const int8x16_t x8 = vextq_s8(x0, vcombine_s8(xw, xw), 2), y8 = vextq_s8(y0, vcombine_s8(yw, yw), 2);
#define N3_SQ_LO(a, c) vreinterpretq_u16_s16(vmlal_s8(vmull_s8(vget_low_s8(a), vget_low_s8(a)), vget_low_s8(c), vget_low_s8(c)))
#define N3_SQ_HI(a, c) vreinterpretq_u16_s16(vmlal_high_s8(vmull_high_s8(a, a), c, c))
        const uint16x8_t pl = N3_SQ_LO(x0, y0), ph = N3_SQ_HI(x0, y0);
        int32x4_t vxx = vdupq_n_s32(0), vxy = vxx, vyy = vxx, vbx = vxx, vby = vxx;
        uint32x4_t vmm = vdupq_n_u32(0u);
#define N3_ACC(s, a, c) s = vmlal_high_s16(vmlal_s16(s, vget_low_s16(a), vget_low_s16(c)), a, c)
        /* |z|^2 is at most 32768: the halving difference of the unsigned values is the exact m. vmm: 8 squares of at most
         * 2^28 per lane fit 32 bit */
#define N3_SPAN(x1, y1) do { \
        const int16x8_t ml = vreinterpretq_s16_u16(vhsubq_u16(N3_SQ_LO(x1, y1), pl)); \
        const int16x8_t mh = vreinterpretq_s16_u16(vhsubq_u16(N3_SQ_HI(x1, y1), ph)); \
        const int16x8_t dxl = vsubl_s8(vget_low_s8(x1), vget_low_s8(x0)), dxh = vsubl_high_s8(x1, x0); \
        const int16x8_t dyl = vsubl_s8(vget_low_s8(y1), vget_low_s8(y0)), dyh = vsubl_high_s8(y1, y0); \
        N3_ACC(vxx, dxl, dxl); N3_ACC(vyy, dyl, dyl); N3_ACC(vxy, dxl, dyl); N3_ACC(vbx, dxl, ml); N3_ACC(vby, dyl, ml); \
        N3_ACC(vxx, dxh, dxh); N3_ACC(vyy, dyh, dyh); N3_ACC(vxy, dxh, dyh); N3_ACC(vbx, dxh, mh); N3_ACC(vby, dyh, mh); \
        vmm = vaddq_u32(vmm, vreinterpretq_u32_s32(vmlal_high_s16(vmull_s16(vget_low_s16(ml), vget_low_s16(ml)), ml, ml))); \
        vmm = vaddq_u32(vmm, vreinterpretq_u32_s32(vmlal_high_s16(vmull_s16(vget_low_s16(mh), vget_low_s16(mh)), mh, mh))); \
        } while (0)
        N3_SPAN(x5, y5);
        N3_SPAN(x8, y8);
#undef N3_SPAN
#undef N3_ACC
        /* four sums a vector: one conversion for them */
        const int32x4_t zs = vreinterpretq_s32_u32(vpaddq_u32(vpaddlq_u16(pl), vpaddlq_u16(ph)));
        const int32x4_t xys = vpaddq_s32(vpaddlq_s16(vpaddlq_s8(x0)), vpaddlq_s16(vpaddlq_s8(y0)));
        const float32x4_t f0 = vcvtq_f32_s32(vpaddq_s32(vpaddq_s32(vxx, vxy), vpaddq_s32(vyy, vbx)));
        const float32x4_t f1 = vcvtq_f32_s32(vpaddq_s32(vpaddq_s32(vby, zs), xys));
        const float32x4_t f2 = vmulq_n_f32(f1, 0.0625f);
        vst1q_lane_f32(&k[N3K_XX][b], f0, 0); vst1q_lane_f32(&k[N3K_XY][b], f0, 1);
        vst1q_lane_f32(&k[N3K_YY][b], f0, 2); vst1q_lane_f32(&k[N3K_BX][b], f0, 3);
        vst1q_lane_f32(&k[N3K_BY][b], f1, 0); vst1q_lane_f32(&k[N3K_ZZ][b], f2, 1);
        vst1q_lane_f32(&k[N3K_SX][b], f2, 2); vst1q_lane_f32(&k[N3K_SY][b], f2, 3);
        k[N3K_MM][b] = (float)vaddlvq_u32(vmm);
        k[N3K_N][b] = 32.0f;
        return;
#undef N3_SQ_LO
#undef N3_SQ_HI
    }
#endif
    for (uint32_t s = 0u; s < ns; s++) {
        const int32_t a = x[4u * s], q = y[4u * s], pa = a * a + q * q;
        sx += a; sy += q; zz += pa;
        for (uint32_t h = 0u; h < 2u; h++) {
            const uint32_t o = 4u * s + (h ? 8u : 5u);
            const int32_t dx = x[o] - a, dy = y[o] - q, m = (x[o] * x[o] + y[o] * y[o] - pa) >> 1;
            xx += dx * dx; xy += dx * dy; yy += dy * dy; bx += dx * m; by += dy * m;
            mm += (uint32_t)(m * m);
        }
    }
    const float r = ns == 16u ? 0.0625f : ns ? 1.0f / (float)ns : 0.0f;
    k[N3K_XX][b] = (float)xx; k[N3K_XY][b] = (float)xy; k[N3K_YY][b] = (float)yy;
    k[N3K_BX][b] = (float)bx; k[N3K_BY][b] = (float)by; k[N3K_MM][b] = (float)mm;
    k[N3K_SX][b] = (float)sx * r; k[N3K_SY][b] = (float)sy * r; k[N3K_ZZ][b] = (float)zz * r;
    k[N3K_N][b] = 2.0f * (float)ns;
}

/* ---- tracker ---- */
static inline n3_v4 n3_v4_set(float a) { return (n3_v4){ a, a, a, a }; }
static inline n3_v4 n3_v4_ld(const float *p) { n3_v4 r; __builtin_memcpy(&r, p, sizeof r); return r; }
static inline n3_v4 n3_v4_sel(n3_v4i m, n3_v4 a, n3_v4 b) { return (n3_v4)(((n3_v4i)a & m) | ((n3_v4i)b & ~m)); }
#if defined(__aarch64__)
static inline n3_v4 n3_v4_max(n3_v4 a, n3_v4 b) { return (n3_v4)vmaxq_f32((float32x4_t)a, (float32x4_t)b); }
static inline n3_v4 n3_v4_min(n3_v4 a, n3_v4 b) { return (n3_v4)vminq_f32((float32x4_t)a, (float32x4_t)b); }
static inline n3_v4 n3_v4_sqrt(n3_v4 a) { return (n3_v4)vsqrtq_f32((float32x4_t)a); }
static inline float n3_v4_sum(n3_v4 a) { return vaddvq_f32((float32x4_t)a); }
static inline float n3_dc_sqrt(float a) { return vget_lane_f32(vsqrt_f32(vdup_n_f32(a)), 0); }
#else
static inline n3_v4 n3_v4_max(n3_v4 a, n3_v4 b) { return n3_v4_sel(a > b, a, b); }
static inline n3_v4 n3_v4_min(n3_v4 a, n3_v4 b) { return n3_v4_sel(a < b, a, b); }
static inline float n3_v4_sum(n3_v4 a) { return (a[0] + a[1]) + (a[2] + a[3]); }
#if defined(__SSE2__)
static inline n3_v4 n3_v4_sqrt(n3_v4 a) { return (n3_v4)_mm_sqrt_ps((__m128)a); }
#else
static inline n3_v4 n3_v4_sqrt(n3_v4 a)
{
    n3_v4 r;
    for (int i = 0; i < 4; i++) {
        union { float f; uint32_t u; } b;
        b.f = a[i];
        if (!(a[i] > 0.0f)) { r[i] = 0.0f; continue; }
        b.u = 0x1fbd1df5u + (b.u >> 1);
        for (int k = 0; k < 4; k++) b.f = 0.5f * (b.f + a[i] / b.f);
        r[i] = b.f;
    }
    return r;
}
#endif
static inline float n3_dc_sqrt(float a) { return n3_v4_sqrt(n3_v4_set(a))[0]; }
#endif

/* of one block, around a centre: mean squared radius, and the sum of the squared chord residuals */
static inline float n3_dc_p(const float *k, float cx, float cy)
{
    const float p = k[N3K_ZZ] - 2.0f * (k[N3K_SX] * cx + k[N3K_SY] * cy) + (cx * cx + cy * cy);
    return p > 4.0f ? p : 4.0f;
}
static inline float n3_dc_q(const float *k, float cx, float cy)
{
    const float ax = k[N3K_XX] * cx + k[N3K_XY] * cy, ay = k[N3K_XY] * cx + k[N3K_YY] * cy;
    const float q = k[N3K_MM] - 2.0f * (k[N3K_BX] * cx + k[N3K_BY] * cy) + ax * cx + ay * cy;
    return q > 0.0f ? q : 0.0f;
}
static inline n3_v4 n3_dc_p4(const n3_dc_sums_t k, uint32_t b, float cx, float cy)
{
    const n3_v4 p = n3_v4_ld(&k[N3K_ZZ][b]) - 2.0f * (n3_v4_ld(&k[N3K_SX][b]) * cx + n3_v4_ld(&k[N3K_SY][b]) * cy)
                  + (cx * cx + cy * cy);
    return n3_v4_max(p, n3_v4_set(4.0f));
}

static inline void n3_dc_solve(n3_dc_sym a, float bx, float by, float *x, float *y)
{
    const float det = a.xx * a.yy - a.xy * a.xy, i = det > 1e-20f ? 1.0f / det : 0.0f;
    *x = (a.yy * bx - a.xy * by) * i;
    *y = (a.xx * by - a.xy * bx) * i;
}

/* What the four blocks from b on say about the centre, seen from (cx, cy). The noise share is taken off the chord
 * matrix along its eigenvectors, and each direction keeps the same share of its innovation: a standing carrier says
 * nothing. A block without chords gives zeros. */
static inline void n3_dc_info4(const n3_dc_sums_t k, uint32_t b, float cx, float cy, float v, n3_dc_info *o)
{
    const n3_v4 zero = n3_v4_set(0.0f), n = n3_v4_ld(&k[N3K_N][b]), p = n3_dc_p4(k, b, cx, cy);
    const n3_v4 xx = n3_v4_ld(&k[N3K_XX][b]), xy = n3_v4_ld(&k[N3K_XY][b]), yy = n3_v4_ld(&k[N3K_YY][b]);
    const n3_v4 bx = n3_v4_ld(&k[N3K_BX][b]), by = n3_v4_ld(&k[N3K_BY][b]);
    const n3_v4 ax = xx * cx + xy * cy, ay = xy * cx + yy * cy;
    const n3_v4 q = n3_v4_max(n3_v4_ld(&k[N3K_MM][b]) - 2.0f * (bx * cx + by * cy) + ax * cx + ay * cy, zero);
    /* r = q / (p n), vk = max(r, v), w = 1 / (p vk) */
    const n3_v4 n1 = n3_v4_max(n, n3_v4_set(1.0f)), pn = p * n1, pk = n3_v4_max(q, pn * v), ipn = 1.0f / (pn * pk);
    const n3_v4 r = q * pk * ipn, w = n1 * pn * ipn, nv = pk * (pk * ipn) * n, s = n * (N3_DC_KAPPA * v);
    const n3_v4 tr = 0.5f * (xx + yy), df = 0.5f * (xx - yy), rt = n3_v4_sqrt(df * df + xy * xy) + 1e-6f;
    const n3_v4 e1 = tr + rt, e2 = n3_v4_max(tr - rt, 1e-6f * tr + 1e-6f);
    const n3_v4 l1 = n3_v4_max(e1 - s, zero), l2 = n3_v4_max(tr - rt - s, zero);
    const n3_v4 ie = 0.5f / (e1 * e2 * rt);              /* one division for 1 / rt, 1 / e1 and 1 / e2 */
    const n3_v4 ir = ie * (e1 * e2), m = 0.5f * (l1 + l2), g = (l1 - l2) * ir;
    o->xx = (m + g * df) * w; o->yy = (m - g * df) * w; o->xy = g * xy * w;
    const n3_v4 rx = bx - ax - nv * (n3_v4_ld(&k[N3K_SX][b]) - cx), ry = by - ay - nv * (n3_v4_ld(&k[N3K_SY][b]) - cy);
    const n3_v4 a1 = l1 * e2, a2 = l2 * e1, gm = (a1 + a2) * (ie * rt), gd = (a1 - a2) * (2.0f * ie * ir * rt);
    const n3_v4 qx = (gm + gd * df) * rx + gd * xy * ry, qy = gd * xy * rx + (gm - gd * df) * ry;
    o->hx = qx * w + o->xx * cx + o->xy * cy;
    o->hy = qy * w + o->xy * cx + o->yy * cy;
    o->r = r; o->p = p;
}

/* d' (J^-1 + A^-1)^-1 d: how unlikely the step d is */
static inline float n3_dc_chi(const n3_dc_sym *J, const n3_dc_sym *A, float dx, float dy)
{
    const float dj = J->xx * J->yy - J->xy * J->xy, da = A->xx * A->yy - A->xy * A->xy;
    if (!(dj > 0.0f && da > 0.0f)) return 0.0f;
    /* multiplied through by dj da: one division */
    const n3_dc_sym S = { J->yy * da + A->yy * dj, -J->xy * da - A->xy * dj, J->xx * da + A->xx * dj };
    const float det = S.xx * S.yy - S.xy * S.xy;
    if (!(det > 0.0f)) return 0.0f;
    return (S.yy * dx * dx - 2.0f * S.xy * dx * dy + S.xx * dy * dy) * (dj * da / det);
}

/* eight chords of span o, starts 4 apart */
static inline void n3_dc_chord8(const int8_t *x, const int8_t *y, uint32_t o, int16_t *dx, int16_t *dy, int16_t *m)
{
#if defined(N3_DC_NEON)
    const int8x8_t x0 = vld4_s8(x).val[0], y0 = vld4_s8(y).val[0], x1 = vld4_s8(x + o).val[0], y1 = vld4_s8(y + o).val[0];
    vst1q_s16(dx, vsubl_s8(x1, x0)); vst1q_s16(dy, vsubl_s8(y1, y0));
    vst1q_s16(m, vreinterpretq_s16_u16(vhsubq_u16(vreinterpretq_u16_s16(vmlal_s8(vmull_s8(x1, x1), y1, y1)),
                                                  vreinterpretq_u16_s16(vmlal_s8(vmull_s8(x0, x0), y0, y0)))));
#else
    for (uint32_t i = 0u; i < 8u; i++) {
        const int32_t a = x[4u * i], q = y[4u * i], c = x[4u * i + o], d = y[4u * i + o];
        dx[i] = (int16_t)(c - a); dy[i] = (int16_t)(d - q);
        m[i] = (int16_t)((c * c + d * d - a * a - q * q) >> 1);
    }
#endif
}
static inline n3_v4 n3_v4_s16(const int16_t *p)
{
#if defined(__aarch64__)
    return (n3_v4)vcvtq_f32_s32(vmovl_s16(vld1_s16(p)));
#else
    return (n3_v4){ p[0], p[1], p[2], p[3] };
#endif
}
static inline void n3_dc_wide8(const int8_t *p, n3_v4 *lo, n3_v4 *hi)
{
#if defined(__aarch64__)
    const int16x8_t w = vmovl_s8(vld1_s8(p));
    *lo = (n3_v4)vcvtq_f32_s32(vmovl_s16(vget_low_s16(w))); *hi = (n3_v4)vcvtq_f32_s32(vmovl_high_s16(w));
#else
    *lo = (n3_v4){ p[0], p[1], p[2], p[3] }; *hi = (n3_v4){ p[4], p[5], p[6], p[7] };
#endif
}

/* The sample, counted from a, from which on the centre (rx, ry) fits better than (cx, cy); looks at nb (1 or 2) blocks
 * and reads at most N3_DC_CUT_MAX samples from a on. First the running sum of capped chord residuals, 4 samples fine,
 * then the distances to both circles nearby. back: the samples before a are valid too. */
static inline int n3_dc_cut(const int8_t *a, const int8_t *q, uint32_t nb, int back, float cx, float cy, float rx, float ry,
                            float pm)
{
    const float s = 2.8284271f / pm, scx = s * cx, scy = s * cy, srx = s * rx, sry = s * ry;
    const n3_v4 one = n3_v4_set(1.0f);
    float d[2u * N3_DC_B / 4u];
    const uint32_t ns = nb * (N3_DC_B / 4u);             /* chord starts */
    for (uint32_t g = 0u; g < ns; g += 8u) {
        int16_t dx[2][8], dy[2][8], m[2][8];
        n3_dc_chord8(a + 4u * g, q + 4u * g, 5u, dx[0], dy[0], m[0]);
        n3_dc_chord8(a + 4u * g, q + 4u * g, 8u, dx[1], dy[1], m[1]);
        for (uint32_t i = 0u; i < 8u; i += 4u) {
            const n3_v4 ax = n3_v4_s16(dx[0] + i), ay = n3_v4_s16(dy[0] + i), am = n3_v4_s16(m[0] + i) * s;
            const n3_v4 bx = n3_v4_s16(dx[1] + i), by = n3_v4_s16(dy[1] + i), bm = n3_v4_s16(m[1] + i) * s;
            const n3_v4 ac = ax * scx + ay * scy - am, ar = ax * srx + ay * sry - am;
            const n3_v4 bc = bx * scx + by * scy - bm, br = bx * srx + by * sry - bm;
            const n3_v4 z = n3_v4_min(ac * ac, one) - n3_v4_min(ar * ar, one) + (n3_v4_min(bc * bc, one) - n3_v4_min(br * br, one));
            __builtin_memcpy(d + g + i, &z, sizeof z);
        }
    }
    float acc = 0.0f, best = 0.0f;
    uint32_t bi = 0u;
    for (uint32_t i = 0u; i < ns; i++) { acc += d[i]; if (acc < best) { best = acc; bi = i + 1u; } }
    const int at = (int)(4u * bi);
    if (at < 8 && !back) return at ? at + 2 : 0;
    /* a chord sees the step up to 8 samples early: 24 samples from at - 8 on, the step after the 4th .. 20th */
    n3_v4 u[6], w[6];
    for (uint32_t i = 0u; i < 6u; i += 2u) {
        n3_v4 x[2], y[2];
        n3_dc_wide8(a + at - 8 + 4 * (int)i, &x[0], &x[1]); n3_dc_wide8(q + at - 8 + 4 * (int)i, &y[0], &y[1]);
        for (uint32_t h = 0u; h < 2u; h++) {
            const n3_v4 ux = x[h] - cx, uy = y[h] - cy, wx = x[h] - rx, wy = y[h] - ry;
            u[i + h] = ux * ux + uy * uy; w[i + h] = wx * wx + wy * wy;
        }
    }
    const float l = 0.25f * n3_v4_sum(u[0]), r = 0.25f * n3_v4_sum(w[5]);
    int k = 4;
    acc = 0.0f; best = 0.0f;
    for (uint32_t i = 1u; i < 5u; i++) {
        const n3_v4 z = (u[i] - l) * (u[i] - l) - (w[i] - r) * (w[i] - r);
        for (uint32_t h = 0u; h < 4u; h++) { acc += z[h]; if (acc < best) { best = acc; k = (int)(4u * i + h) + 1; } }
    }
    k += at - 8;
    return k > 0 ? k : 0;
}

#define N3_DC_NOCUT ((int)(N3_DC_B * (N3_DC_LA + 1u)))

/* The nw blocks behind block b do not fit (cx, cy): fit them alone. Returns the sample of block b (or behind it) from
 * which on (*rx, *ry) with information *A holds, N3_DC_NOCUT when there is no step. */
static inline int n3_dc_fit(n3_iqdc_t *st, uint32_t b, uint32_t nw, const float *kb, const n3_dc_sym *J, float pr,
                            const n3_dc_info *in, float *rx, float *ry, n3_dc_sym *A)
{
    const n3_v4 n = n3_v4_ld(&st->k[N3K_N][b + 1u]);
    const float cx = st->cx, cy = st->cy, v = st->v;
    /* raw fit; the prior says a step is a share of the radius: N(c, radius^2 / 2) */
    const n3_v4 w = n3_v4_sel(n > n3_v4_set(0.0f), 1.0f / in->p, n3_v4_set(0.0f));
    float pm = 0.0f;
    for (uint32_t i = 0u; i < nw; i++) if (in->p[i] > pm) pm = in->p[i];
    const float e = 2.0f / pm, ev = e * v;
    const n3_v4 xx = n3_v4_ld(&st->k[N3K_XX][b + 1u]), xy = n3_v4_ld(&st->k[N3K_XY][b + 1u]), yy = n3_v4_ld(&st->k[N3K_YY][b + 1u]);
    const n3_dc_sym s = { n3_v4_sum(w * xx) + ev, n3_v4_sum(w * xy), n3_v4_sum(w * yy) + ev };
    float fx, fy;
    n3_dc_solve(s, n3_v4_sum(w * n3_v4_ld(&st->k[N3K_BX][b + 1u])) + ev * cx,
                n3_v4_sum(w * n3_v4_ld(&st->k[N3K_BY][b + 1u])) + ev * cy, &fx, &fy);
    /* Noise starts a fit in nearly every second block, and most of them can end here: chi^2 of the raw step, with every
     * chord counted in full, is far below what a real step shows. */
    const n3_dc_sym sv = { s.xx / v, s.xy / v, s.yy / v };
    if (n3_dc_chi(J, &sv, fx - cx, fy - cy) < N3_DC_CHI0) return N3_DC_NOCUT;
    st->fits++;
    /* once more around the raw fit, without the noise share */
    n3_dc_info f;
    n3_dc_info4(st->k, b + 1u, fx, fy, v, &f);
    const n3_v4 inf = f.xx + f.yy;
    uint32_t im = 0u;
    for (uint32_t i = 1u; i < 4u; i++) if (inf[i] > inf[im]) im = i;
    A->xx = n3_v4_sum(f.xx) + e; A->xy = n3_v4_sum(f.xy); A->yy = n3_v4_sum(f.yy) + e;
    const float hx = n3_v4_sum(f.hx) + e * cx, hy = n3_v4_sum(f.hy) + e * cy;
    n3_dc_solve(*A, hx, hy, rx, ry);
    const float dx = *rx - cx, dy = *ry - cy, chi = n3_dc_chi(J, A, dx, dy);
    if (!(chi > N3_DC_CHI_ARC)) return N3_DC_NOCUT;
    const n3_v4 pw = n3_dc_p4(st->k, b + 1u, *rx, *ry);
    /* A chord across the step looks like a sharp measurement when the carrier stands still, but it sits in one block.
     * So either the other blocks say the same, or the block that says most holds a clean arc: chords in all directions
     * and all of them on one circle. */
    float t = N3_DC_ARC * n[im] * pw[im];
    if (!(xx[im] * yy[im] - xy[im] * xy[im] > t * (xx[im] + yy[im] - t) && xx[im] + yy[im] > 2.0f * t
          && f.r[im] < N3_DC_ARC_R * f.p[im])) {
        if (!(chi > N3_DC_CHI)) return N3_DC_NOCUT;
        const n3_dc_sym A1 = { A->xx - f.xx[im], A->xy - f.xy[im], A->yy - f.yy[im] };
        float x1, y1;
        n3_dc_solve(A1, hx - f.hx[im], hy - f.hy[im], &x1, &y1);
        if (!(n3_dc_chi(J, &A1, x1 - cx, y1 - cy) > N3_DC_CHI1)) return N3_DC_NOCUT;
    }
    /* A step does not change the radius. A new radius is taken at once when the four blocks show a round, clean circle
     * (level step), else the slow radius creeps towards it. */
    float ps = 0.0f;
    for (uint32_t i = 0u; i < nw; i++) ps += pw[i];
    const float want = st->rm * (float)nw;
    if (ps < 0.4f * want || ps > 1.8f * want) {
        int round = 0;
        if (nw == 4u) {
            const float a = n3_v4_sum(xx), d = n3_v4_sum(yy), c = n3_v4_sum(xy);
            t = N3_DC_ARC * 32.0f * ps;
            round = a * d - c * c > t * (a + d - t) && a + d > 2.0f * t;
            for (uint32_t i = 0u; i < 4u; i++) round &= f.r[i] < N3_DC_ARC_R * f.p[i];
        }
        if (!round) { st->rm *= ps < want ? 0.97f : 1.03f; return N3_DC_NOCUT; }
        st->rm = 0.25f * ps;
    }
    const float pb = n3_dc_p(kb, *rx, *ry);
    pm = pr < pb ? pr : pb;
    if (!(dx * dx + dy * dy > N3_DC_STEP2 * pm)) return N3_DC_NOCUT;
    /* where: by blocks first, from the residual sums; sample by sample only when it is in this block or at its end */
    const float cap = 0.125f * pm * pm;
    const n3_v4 zc = n3_v4_min(in->r * in->p, n3_v4_set(cap)), zr = n3_v4_min(f.r * f.p, n3_v4_set(cap)), z = (zc - zr) * n;
    const float capb = cap * kb[N3K_N], qc = n3_dc_q(kb, cx, cy), qr = n3_dc_q(kb, *rx, *ry);
    float acc = (qc < capb ? qc : capb) - (qr < capb ? qr : capb), best = acc < 0.0f ? acc : 0.0f;
    uint32_t at = acc < 0.0f;
    for (uint32_t i = 0u; i < 4u; i++) { acc += z[i]; if (acc < best) { best = acc; at = i + 2u; } }
    if (at > 1u) return (int)((at - 1u) * N3_DC_B);
    /* a place found in the next block is searched again from there: this fit may be about another step */
    return n3_dc_cut(st->xi + st->rp, st->xq + st->rp, at + 1u, st->back, cx, cy, *rx, *ry, pm);
}

/* half an output interval (32 samples from i0 on): p + ramp x s before sample c, alt from there on; x and y */
static inline void n3_dc_fill(n3_f16 *dx, n3_f16 *dy, uint32_t i0, uint32_t c, float px, float sx, float ax,
                              float py, float sy, float ay)
{
    n3_v4 i = n3_v4_set((float)i0) + (n3_v4){ 0.0f, 1.0f, 2.0f, 3.0f };
    const n3_v4 vc = n3_v4_set((float)c), vax = n3_v4_set(ax), vay = n3_v4_set(ay);
    for (uint32_t k = i0; k < i0 + 32u; k += 4u, i += 4.0f) {
        const n3_v4 t = (i + 0.5f) * (1.0f / 64.0f);
        const n3_v4 x = n3_v4_sel(i < vc, px + t * sx, vax), y = n3_v4_sel(i < vc, py + t * sy, vay);
#if defined(__aarch64__)
        vst1_f16(dx + k, vcvt_f16_f32((float32x4_t)x)); vst1_f16(dy + k, vcvt_f16_f32((float32x4_t)y));
#else
        for (uint32_t h = 0u; h < 4u; h++) { dx[k + h] = N3_F16(x[h]); dy[k + h] = N3_F16(y[h]); }
#endif
    }
}

/* keeps a DC value in the range of the samples, also when the arithmetic went wrong (NaN) */
static inline float n3_dc_lim(float x) { return x > -128.0f ? (x < 128.0f ? x : 128.0f) : -128.0f; }

/* start of a new stream: nothing known */
static inline void n3_iqdc_reset(n3_iqdc_t *st)
{
    st->wp = st->op = st->rp = N3_DC_B; st->kn = 1u;
    st->cx = st->cy = st->px = st->py = st->ax = st->ay = st->hx = st->hy = -0.5f;
    st->hcut = 0u; st->hold = 1u; st->fresh = 1u; st->cold = 8u; st->starve = 0u; st->back = 0u; st->low = st->lift = 0u;
    st->weak = 0u; st->dcnt = 0u; st->dmin = st->dip = 1.0f;
    st->env = 0.0f; st->seed = 1u;
    st->v = st->vo = 4.0f; st->rm = 0.0f;
    st->j.xx = st->j.yy = 1e-6f; st->j.xy = 0.0f;
    for (uint32_t i = 0u; i < 5u; i++) st->u[i] = 0.0f;
    st->ex = st->ey = st->isx = st->isy = st->isn = st->aix = st->aiy = 0.0f;
    st->evar = 1e-3f; st->icnt = st->iup = 0u;
    for (uint32_t i = 0u; i < 8u; i++) st->wi[i] = st->wq[i] = (n3_f16)0.0f;
    st->pi = st->pq = (n3_f16)0.0f;
    st->pang = 0;
}
static inline void n3_iqdc_init(n3_iqdc_t *st) { n3_iqdc_reset(st); st->lift_on = 0u; st->steps = st->fits = 0u; }

/* The signal goes on after a gap (marker run). The DC may have stepped meanwhile, so the old centre counts little; noise,
 * radius and image stay. Call after n3_iqdc_flush(). */
static inline void n3_iqdc_restart(n3_iqdc_t *st)
{
    st->j.xx = st->j.yy = st->rm > 4.0f ? N3_DC_GAP / st->rm : 1e-6f; st->j.xy = 0.0f;
    st->cold = 8u; st->fresh = 1u; st->seed = 1u; st->pang = 0;
}

/* samples taken in and not yet given back */
static inline uint32_t n3_iqdc_pending(const n3_iqdc_t *st) { return st->wp - st->op; }

/* image: E[d^2] of the chords is 0 without one; mean of 32 blocks, then a running mean, used as far as it stands out */
static inline void n3_dc_image(n3_iqdc_t *st)
{
    st->icnt = 0u;
    if (st->isn > 32.0f) {
        const float i = 1.0f / st->isn, mx = st->isx * i - st->ex, my = st->isy * i - st->ey, d2 = mx * mx + my * my;
        const float g = st->iup < 63u ? 1.0f / (float)(st->iup + 1u) : 1.0f / 64.0f;
        st->ex += g * mx; st->ey += g * my;
        st->evar += (d2 - st->evar) * g;
        if (st->iup < 63u) st->iup++;
        const float e2 = st->ex * st->ex + st->ey * st->ey, s2 = 1.5f * st->evar * (st->iup < 63u ? g : 0.01f);
        float k = st->iup > 8u && e2 > s2 ? 1.0f - s2 / e2 : 0.0f;
        if (e2 > 0.0036f) k *= 0.0036f / e2;
        st->aix = k * st->ex; st->aiy = k * st->ey;
    }
    st->isx = st->isy = st->isn = 0.0f;
}

/* Work on the block at rp and give out the samples up to its middle. end: index behind the last sample when the stream
 * ends here, else 0; then the last block gives out everything. Returns the number of bytes. */
static inline uint32_t n3_dc_block(n3_iqdc_t *st, uint32_t end, int8_t *fm)
{
    const uint32_t b = st->rp / N3_DC_B;
    float kb[N3K_COUNT];
    for (uint32_t i = 0u; i < N3K_COUNT; i++) kb[i] = st->k[i][b];
    float cx = st->cx, cy = st->cy, v = st->v, fx = cx, fy = cy, rx = 0.0f, ry = 0.0f;
    const float pr = n3_dc_p(kb, cx, cy);
    n3_dc_sym J = st->j, A = { 0.0f, 0.0f, 0.0f };
    {   /* drift: J = (J^-1 + q I)^-1 */
        const float q = N3_DC_DRIFT * N3_DC_DRIFT * pr, det = J.xx * J.yy - J.xy * J.xy;
        const float a = 1.0f + q * J.xx, d = 1.0f + q * J.yy, e = q * J.xy, i = 1.0f / (a * d - e * e);
        J.xx = (J.xx + q * det) * i; J.yy = (J.yy + q * det) * i; J.xy *= i;
    }
    n3_dc_info in;
    n3_dc_info4(st->k, b + 1u, cx, cy, v, &in);
    uint32_t nw = N3_DC_LA;                              /* blocks with chords: all, but not at the end of the stream */
    if (__builtin_expect(end != 0u, 0)) for (nw = 0u; nw < N3_DC_LA && st->k[N3K_N][b + 1u + nw] > 0.0f;) nw++;
    int cut = N3_DC_NOCUT;
    const float vg = v < 1.5f * st->vo ? v : 1.5f * st->vo;
    /* not right behind a step: it was measured with these blocks, and this bounds the work */
    if (nw && st->hold != 2u && (st->cold || n3_v4_sum(in.r) > 12.0f * vg)) cut = n3_dc_fit(st, b, nw, kb, &J, pr, &in, &rx, &ry, &A);
    if (st->cold) st->cold--;
    const int here = cut < (int)N3_DC_B;                 /* the step is in this block: old centre up to it, new one after */
    if (here) {
        st->steps++;
        rx = n3_dc_lim(rx); ry = n3_dc_lim(ry);
    } else {
        const float jx = J.xx * cx + J.xy * cy + st->u[3], jy = J.xy * cx + J.yy * cy + st->u[4];
        J.xx += st->u[0]; J.xy += st->u[1]; J.yy += st->u[2];
        n3_dc_solve(J, jx, jy, &cx, &cy);
        /* chord noise: down fast, up slowly */
        const float nb = kb[N3K_N] > 1.0f ? kb[N3K_N] : 1.0f, inb = nb == 32.0f ? 0.03125f : 1.0f / nb, ipr = 1.0f / pr;
        float up = n3_dc_q(kb, cx, cy) * inb * ipr;
        if (up > 4.0f * v) up = 4.0f * v;
        v += (up - v) * (up < v ? 0.125f : 0.03125f);
        {   /* noise around the block's own centre: bounds v, so that a wrong centre does not pass as noise */
            const n3_dc_sym a = { kb[N3K_XX] + 0.5f, kb[N3K_XY], kb[N3K_YY] + 0.5f };
            float x, y;
            n3_dc_solve(a, kb[N3K_BX] - kb[N3K_XX] * cx - kb[N3K_XY] * cy, kb[N3K_BY] - kb[N3K_XY] * cx - kb[N3K_YY] * cy, &x, &y);
            x += cx; y += cy;
            const float own = n3_dc_q(kb, x, y) * inb / n3_dc_p(kb, x, y);
            st->vo += (own - st->vo) * (own < st->vo ? 0.125f : 0.03125f);
        }
        /* 48 blocks without information: trust the centre, the noise and the radius less */
        if ((st->u[0] + st->u[2]) * pr * v > 0.05f * nb) st->starve = 0u;
        else if (++st->starve >= 48u) {
            st->starve = 0u;
            v *= 0.5f; J.xx *= 0.25f; J.xy *= 0.25f; J.yy *= 0.25f; st->rm *= 0.5f;
        }
        if (!(st->vo >= 0.0f && st->vo < 1e6f)) st->vo = 4.0f;       /* written so that NaN is caught too */
        if (!(v <= 3.0f * st->vo)) v = 3.0f * st->vo;
        if (!(v >= N3_DC_VMIN)) v = N3_DC_VMIN;
        st->rm += (pr - st->rm) * (1.0f / 64.0f);
        if (!(st->rm > pr * (1.0f / 64.0f) && st->rm < 1e6f)) st->rm = pr;   /* also the first block */
        /* the later blocks up to the step, with falling weight, for the DC in use now */
        n3_v4 w = { N3_DC_LAM, N3_DC_LAM * N3_DC_LAM, N3_DC_LAM * N3_DC_LAM * N3_DC_LAM,
                    N3_DC_LAM * N3_DC_LAM * N3_DC_LAM * N3_DC_LAM };
        if (cut < N3_DC_NOCUT) for (uint32_t i = 0u; i < 4u; i++) if (cut < (int)(N3_DC_B * (i + 2u))) w[i] = 0.0f;
        const n3_dc_sym T = { J.xx + n3_v4_sum(w * in.xx), J.xy + n3_v4_sum(w * in.xy), J.yy + n3_v4_sum(w * in.yy) };
        n3_dc_solve(T, J.xx * cx + J.xy * cy + n3_v4_sum(w * in.hx), J.xy * cx + J.yy * cy + n3_v4_sum(w * in.hy), &fx, &fy);
        cx = n3_dc_lim(cx); cy = n3_dc_lim(cy); fx = n3_dc_lim(fx); fy = n3_dc_lim(fy);
        st->isx += (kb[N3K_XX] - kb[N3K_YY]) * ipr; st->isy += 2.0f * kb[N3K_XY] * ipr;
        st->isn += 2.0f * (kb[N3K_XX] + kb[N3K_YY]) * ipr;
    }

    /* output: a line from the DC at the middle of the last block to this one, or the pieces around a step */
    n3_dc_par P = { st->px, st->py, fx - st->px, fy - st->py, NULL, NULL,
                    N3_DC_SCALE * (1.0f - st->aix), N3_DC_SCALE * (1.0f + st->aix), N3_DC_SCALE * st->aiy, -1.0f, 0u };
    /* click hold as in n3_iq_demod.h: product below (mean |I| + |Q|)^2 / 128, off below a mean of 10 codes. That
     * file compares |re| | |im| (bitwise or), 1.17 x the larger of the two on average, so 0.85 here. The mean is
     * 4 / pi x radius and has the same time constant, 256 blocks (1.1 ms): in a short fade the hold stays on. */
    const float mag = 1.2732395f * n3_dc_sqrt(pr);
    st->env += (mag - st->env) * (1.0f / 256.0f);
    if (!(st->env > 0.0f && st->env < 512.0f) || st->seed) st->env = mag;
    st->seed = 0u;
    if (st->env >= 10.0f) P.thr = st->env * st->env * (0.85f * N3_DC_SCALE * N3_DC_SCALE / 128.0f);
    n3_f16 dx[N3_DC_B], dy[N3_DC_B];
    uint32_t to = st->rp + 32u, got = 0u;
    if (end && to > end) to = end;
    uint32_t i0 = st->op + 32u - st->rp;
    if (st->hold || here) {
        const uint32_t c = here ? 32u + (uint32_t)cut : N3_DC_B;
        if (st->hold) {
            n3_dc_fill(dx, dy, 0u, st->hcut, st->ax, 0.0f, st->hx, st->ay, 0.0f, st->hy);
            n3_dc_fill(dx, dy, 32u, c, fx, 0.0f, rx, fy, 0.0f, ry);
        } else {
            n3_dc_fill(dx, dy, 0u, 32u, P.px, P.sx, 0.0f, P.py, P.sy, 0.0f);
            n3_dc_fill(dx, dy, 32u, c, P.px, P.sx, rx, P.py, P.sy, ry);
        }
        P.dx = dx + i0; P.dy = dy + i0;
    }
    /* A tip (72 samples) fills more than half of one block. Lift from the middle of the block before it, so that its front
     * edge is in, to the end of the block: the burst starts 9 samples behind the tip. Not where the DC steps: there the
     * radius is taken from the wrong centre. */
    const uint32_t was = st->lift;
    if (st->lift_on) {
        const uint32_t low = pr < N3_DC_DIP * st->rm;
        st->low = (uint8_t)(!low ? 0u : st->low <= N3_DC_DIP_MAX ? st->low + 1u : st->low);
        if (pr < st->dmin * st->rm) st->dmin = pr / st->rm;
        if (++st->dcnt >= 16u) {
            st->dip += (st->dmin - st->dip) * 0.125f;
            if (!(st->dip >= 0.0f && st->dip <= 1.0f)) st->dip = 1.0f;
            st->weak = st->dip < (st->weak ? N3_DC_WEAK_OFF : N3_DC_WEAK_ON);
            st->dcnt = 0u; st->dmin = 1.0f;
        }
        st->lift = st->weak && low && !here && st->low <= N3_DC_DIP_MAX;
    }
    if (st->lift) { P.lift = 1u; P.thr *= N3_DC_LIFT_G2; }
    else if (was && i0 < 32u) {
        const float thr = P.thr;
        P.lift = 1u; P.thr = thr * N3_DC_LIFT_G2;
        got = n3_dc_emit(st, to < st->rp ? to : st->rp, i0, &P, fm);
        P.lift = 0u; P.thr = thr;
        if (P.dx) { P.dx += 32u - i0; P.dy += 32u - i0; }
        i0 = 32u;
    }
    if (st->op < to) got += n3_dc_emit(st, to, i0, &P, fm + got);
    st->px = fx; st->py = fy; st->hold = 0u;

    if (here) {
        cx = rx; cy = ry;
        J.xx = 0.25f * A.xx; J.xy = 0.25f * A.xy; J.yy = 0.25f * A.yy;
        n3_dc_info4(st->k, b + 1u, cx, cy, v, &in);
        st->hold = 2u; st->ax = fx; st->ay = fy; st->hx = rx; st->hy = ry;
        st->hcut = cut > 32 ? (uint32_t)cut - 32u : 0u;
    }
    if (!(J.xx * J.yy - J.xy * J.xy > 0.0f && J.xx + J.yy < 1e12f)) { J.xx = J.yy = 1e-6f; J.xy = 0.0f; }
    st->u[0] = in.xx[0]; st->u[1] = in.xy[0]; st->u[2] = in.yy[0]; st->u[3] = in.hx[0]; st->u[4] = in.hy[0];
    st->cx = cx; st->cy = cy; st->v = v; st->j = J;
    if (++st->icnt == 32u) n3_dc_image(st);
    st->rp += N3_DC_B; st->back = 1u;

    if (end && st->rp >= end && st->op < end) {          /* behind the middle of the last block */
        const float x = st->hold ? st->ax : fx, y = st->hold ? st->ay : fy;
        n3_dc_fill(dx, dy, 0u, st->hold ? st->hcut : 32u, x, 0.0f, st->hx, y, 0.0f, st->hy);
        P.dx = dx; P.dy = dy;
        got += n3_dc_emit(st, end, 0u, &P, fm + got);
    }
    return got;
}

/* move the samples still needed to the front; whole blocks, so the sums move with them */
static inline void n3_dc_compact(n3_iqdc_t *st)
{
    const uint32_t bs = st->rp / N3_DC_B - 1u, sh = bs * N3_DC_B;
    if (bs == 0u) return;
    for (uint32_t i = sh; i < st->wp; i += 16u) {        /* sh >= 64: a piece never overlaps its own target */
        __builtin_memcpy(st->xi + i - sh, st->xi + i, 16u);
        __builtin_memcpy(st->xq + i - sh, st->xq + i, 16u);
    }
    /* at most 7 blocks are left (N3_DC_NEED + 63 samples and the one before), and bs + 8 stays inside the row */
    for (uint32_t f = 0u; f < N3K_COUNT; f++) for (uint32_t i = 0u; i < 8u; i += 4u) {
        const n3_v4 t = n3_v4_ld(&st->k[f][bs + i]);
        __builtin_memcpy(&st->k[f][i], &t, sizeof t);
    }
    st->wp -= sh; st->rp -= sh; st->op -= sh; st->kn -= bs;
}

/* n I/Q samples in, returns the number of FM bytes written to fm (at most n + N3_DC_HOLD_MAX) */
static inline uint32_t n3_iqdc_push(n3_iqdc_t *st, const int8_t *iq, uint32_t n, int8_t *fm)
{
    uint32_t got = 0u;
    while (n) {
        uint32_t t = N3_DC_CAP - st->wp, i = 0u;
        if (t > n) t = n;
        int8_t *di = st->xi + st->wp, *dq = st->xq + st->wp;
#if defined(N3_DC_NEON)
        for (; i + 64u <= t; i += 64u) {
            const int8x16x2_t a = vld2q_s8(iq + 2u * i), b = vld2q_s8(iq + 2u * i + 32u);
            const int8x16x2_t c = vld2q_s8(iq + 2u * i + 64u), d = vld2q_s8(iq + 2u * i + 96u);
            vst1q_s8(di + i, a.val[0]); vst1q_s8(di + i + 16u, b.val[0]); vst1q_s8(di + i + 32u, c.val[0]); vst1q_s8(di + i + 48u, d.val[0]);
            vst1q_s8(dq + i, a.val[1]); vst1q_s8(dq + i + 16u, b.val[1]); vst1q_s8(dq + i + 32u, c.val[1]); vst1q_s8(dq + i + 48u, d.val[1]);
        }
#endif
        for (; i < t; i++) { di[i] = iq[2u * i]; dq[i] = iq[2u * i + 1u]; }
        st->wp += t; iq += 2u * t; n -= t;
        for (; st->kn * N3_DC_B + N3_DC_B + N3_DC_REACH <= st->wp; st->kn++)
            n3_dc_sums(st->xi + st->kn * N3_DC_B, st->xq + st->kn * N3_DC_B, 16u, st->k, st->kn);
        while (st->rp + N3_DC_NEED <= st->wp) got += n3_dc_block(st, 0u, fm + got);
        if (N3_DC_CAP - st->wp < N3_DC_ROOM) n3_dc_compact(st);
    }
    return got;
}

/* The stream ends or pauses here: give back what is held (at most N3_DC_HOLD_MAX bytes). The next push goes on with the
 * same centre and filter history; only the look-ahead was shorter for the last samples. */
static inline uint32_t n3_iqdc_flush(n3_iqdc_t *st, int8_t *fm)
{
    uint32_t got = 0u;
    const uint32_t end = st->wp;
    if (st->op == end) return 0u;
    /* The step search looks past the end, where older samples may lie. Repeat the last sample there: chords inside the
     * repeat are zero and say nothing. n3_iqdc_push() returns with at least N3_DC_ROOM samples free. */
    for (uint32_t i = end; i < end + N3_DC_CUT_MAX; i++) { st->xi[i] = st->xi[end - 1u]; st->xq[i] = st->xq[end - 1u]; }
    for (const uint32_t last = (end + N3_DC_B - 1u) / N3_DC_B + N3_DC_LA; st->kn < last; st->kn++) {
        const uint32_t s = st->kn * N3_DC_B;
        uint32_t ns = 0u;                                /* chords with both ends in the buffer */
        if (s + N3_DC_REACH < end) { ns = (end - s - N3_DC_REACH + 3u) / 4u; if (ns > 16u) ns = 16u; }
        n3_dc_sums(st->xi + (ns ? s : 0u), st->xq + (ns ? s : 0u), ns, st->k, st->kn);
    }
    while (st->op < end) got += n3_dc_block(st, end, fm + got);
    st->wp = st->op = st->rp = N3_DC_B; st->kn = 1u;
    st->hold = 1u; st->hcut = 0u; st->hx = st->cx; st->hy = st->cy; st->back = 0u; st->low = st->lift = 0u;
    for (uint32_t i = 0u; i < 5u; i++) st->u[i] = 0.0f;
    return got;
}

#endif /* N3_IQ_DC_H */
