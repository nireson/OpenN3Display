/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_mrc4_pi.h - coherent 4-antenna weights that follow fading: one step of the power method per job, on
 * differences of nearby samples, and one common scale that fills the int8 I/Q the CP sends.
 *
 * n3_mrc4_pi_update() made the weights of every coherent I/Q stream in v0.7.0, through s2_quad_pi.h: 10 MHz QUAD
 * (CP_OP_MRC4_IQ_15M), and 20 MHz on 2 or 4 antennas (CP_OP_MRC4_IQ_30M). The shipped hook has those of n3_mrc4_ls.h now
 * and takes only the state, the scale and the CP words from here (N3_PI_SHARED_ONLY). The comparison builds still run it:
 * build_hooks.ps1 -PowerQuad at both bandwidths, -OldQuad at 20 MHz (at 10 MHz that one has n3_mrc4_iq.h).
 *
 *   d_k,c = z_c(probe 2k) - z_c(probe 2k + 1)     5 or 8 samples apart: the DC offset of the chain cancels
 *   y_k   = sum_c u_c d_k,c                       the combiner output for that difference
 *   s_c   = f_c sum_k y_k conj(d_k,c) + nb / 256 / 2^N3_PI_PULL u_c
 *   f_c   = min(1, 2 noise_min / noise_c + 1/128)
 *   u_c   = 256 s_c / sum_c |s_c|
 * f_c: the best weight is channel / noise power, and the covariance alone rates a loud noisy chain as a good one. With
 * one chain 6 to 20 dB louder in noise it left QUAD at the level of DUAL in the model, with f_c 6 dB above it. The
 * 2x dead zone keeps chains that are alike exactly alike: the estimate comes from 12 pairs a job. f_c never gets to 0:
 * a silent or stuck chain has the smallest noise of all, and with f_c = 0 for the live ones nothing but the pull was
 * left, nb ran out and QUAD lost the signal (host tests). The idea to rate a chain by how steady its envelope is comes
 * from the reference-chain weights of feat/quad4r-tracking-decode.
 * With f_c = 1, s is (sample covariance) x u, so one step lands on the channel vector, which is the MRC weight, to within
 * noise / signal. There is no reference chain and s keeps the phase of the output, so nothing steps when the strongest
 * chain changes. nb is the usual size of s: the pull towards the weights in use is 1/16 of a normal job, and holds the
 * weights in a job whose carrier stands still (flat picture at the receive centre), where the differences are noise.
 *
 * Scale: the held peak of the combined probes goes to N3_PI_PEAK codes. It stays while the peak comes out between
 * N3_PI_LOW and N3_PI_HIGH, so a still scene keeps one scale. Above it drops at once. Below it rises, slowly: a step
 * is 1 dB, but the held peak falls by 1/32 (0.27 dB) a job and only a fallen peak allows the next step. After a drop of
 * 6, 10 or 12 dB the output is back at N3_PI_LOW after about 18, 34 and 38 jobs (2 to 5 ms at 2048 samples a job).
 * That costs little: a scale without any hold gained nothing at 20 dB CNR and at most 0.5 dB noise-free after 6 and
 * 10 dB (OFFLINE model).
 * N3_PI_GMAX is 4x because 4x already leaves the ring's own int8 steps as the larger rounding error, and a larger
 * scale has to drop in one big step when the level rises. In the model (OFFLINE) such a step cost one bad line after
 * a 12 dB rise at 24x, and none of that size at 4x.
 *
 * Bounds, for any ring content (int8) and DC words within +-256 codes (dcf_pack): the magnitude estimate is never
 * short, so sum |u| <= 256. |d| <= 5770 (1/16 code), |y| <= 1443 after the shift, |s_c| <= 1.0e8, norm and nb
 * <= 4.8e8: all inside int32. Weights are at most 256 x 4 = 1024 in Q8, so int16 holds them. The CP kernel sums
 * sum |w| |v| <= 1024 x 384 x 1.42 = 5.6e5 in 32 bits, shifts by 8 and saturates to int8.
 */
#ifndef N3_MRC4_PI_H
#define N3_MRC4_PI_H

#include <stdint.h>
#include "s2_dcf.h"      /* dcf_sub */

#define N3_PI_PROBES 24u          /* 12 differences a job; also the peak for the scale */
#define N3_PI_ID     0x31495051u  /* 'QPI1' */
#define N3_PI_PEAK   104          /* codes: largest |I| or |Q| of the combined probes after the scale */
#define N3_PI_HIGH   116
#define N3_PI_LOW    84
#define N3_PI_GMAX   (4 * 256)    /* Q8 */
#define N3_PI_PULL   4
#define N3_PI_OUT    0x7fffffff   /* noise[] of a chain that is left out: its probes are 0, and so is its weight */
#ifndef ODJI_QUAD_OLD_WEIGHTS
#define N3_PI_IS_OUT(nz) ((nz) == N3_PI_OUT)
#else
#define N3_PI_IS_OUT(nz) 0        /* the comparison build leaves no chain out: 7 bytes free */
#endif

typedef struct {
    uint32_t id;       /* N3_PI_ID, set by the first QUAD job */
    uint32_t par[8];   /* the CP's 8 words: negated DC in codes {I01, Q01, I23, Q23}, then u x gain in Q8
                        * {Wr01, Wi01, Wr23, Wi23}, packed int16 pairs */
    uint32_t dc[4];    /* the same DC per chain, not negated, I | Q << 16 in 1/16 code */
    uint32_t u[4];     /* weights per chain, Re | Im << 16, sum |u| = 256 */
    int32_t  gain;     /* Q8; 0 = take the target at once */
    int32_t  peak;     /* held peak of the combined probes before the scale, 1/8 code */
    int32_t  nb;       /* usual size of s; 0 = no weights yet: start from equal ones */
} n3_mrc4_pi_t;

typedef int16_t __attribute__((may_alias)) n3_pi_i16;

/* The hook has 24 KiB. These options save 60 bytes in these functions; the last one keeps GCC from calling memset(). */
#if defined(__ARM_FEATURE_DSP)
#define N3_PI_FN static __attribute__((noinline, noclone, \
                                optimize("no-move-loop-invariants", "no-schedule-insns2", "no-tree-loop-distribute-patterns")))
#else
#define N3_PI_FN static __attribute__((noinline))
#endif

#if defined(__ARM_FEATURE_DSP)
#define N3_PI_MAC(name, op) static inline int32_t name(int32_t s, uint32_t a, uint32_t b) \
{ int32_t r; __asm__(op " %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(s)); return r; }
N3_PI_MAC(n3_pi_add,  "smlad")     /* s + a.lo b.lo + a.hi b.hi */
N3_PI_MAC(n3_pi_sub,  "smlsd")     /* s + a.lo b.lo - a.hi b.hi */
N3_PI_MAC(n3_pi_addx, "smladx")    /* s + a.lo b.hi + a.hi b.lo */
N3_PI_MAC(n3_pi_subx, "smlsdx")    /* s + a.lo b.hi - a.hi b.lo */
#else
#define N3_PI_LO(a) ((int32_t)(int16_t)(a))
#define N3_PI_HI(a) ((int32_t)(a) >> 16)
static inline int32_t n3_pi_add(int32_t s, uint32_t a, uint32_t b)
{ return s + N3_PI_LO(a) * N3_PI_LO(b) + N3_PI_HI(a) * N3_PI_HI(b); }
static inline int32_t n3_pi_sub(int32_t s, uint32_t a, uint32_t b)
{ return s + N3_PI_LO(a) * N3_PI_LO(b) - N3_PI_HI(a) * N3_PI_HI(b); }
static inline int32_t n3_pi_addx(int32_t s, uint32_t a, uint32_t b)
{ return s + N3_PI_LO(a) * N3_PI_HI(b) + N3_PI_HI(a) * N3_PI_LO(b); }
static inline int32_t n3_pi_subx(int32_t s, uint32_t a, uint32_t b)
{ return s + N3_PI_LO(a) * N3_PI_HI(b) - N3_PI_HI(a) * N3_PI_LO(b); }
#endif

static inline int32_t n3_pi_abs(int32_t v) { return v < 0 ? -v : v; }

/* par[0..3] = v[] x g in Q8, as the CP wants it: {Re01, Im01, Re23, Im23} */
N3_PI_FN void n3_pi_put(uint32_t *par, const uint32_t v[4], int32_t g)
{
    for (uint32_t c = 0u; c < 4u; c++) {
        n3_pi_i16 *const w = (n3_pi_i16 *)par + c + (c & 2u);
        w[0] = (int16_t)(((int16_t)v[c] * g) >> 8);
        w[2] = (int16_t)((((int32_t)v[c] >> 16) * g) >> 8);
    }
}

/* DC of a weighted 30.72 MSPS pair for CP_OP_MRC4_IQ_30M. p[0..7] = {dI01, dQ01, dI23, dQ23, Wr01, Wi01, Wr23, Wi23},
 * the DC negated, in codes; k[0] = 2 * sum(dI * Wr - dQ * Wi), k[1] = 2 * sum(dI * Wi + dQ * Wr), so that
 * (sum of W * (raw pair) + k) >> 9 is n3_mrc4_combine_30m_ref(). |d| <= 256, |W| <= 1024: far inside int32. */
static inline void n3_mrc4_dc30(volatile uint32_t *k, const uint32_t p[8])
{
    int32_t ki = 0, kn = 0, kq = 0;
    for (uint32_t i = 0u; i < 4u; i += 2u) {
        ki = n3_pi_add(ki, p[i], p[i + 4u]);
        kn = n3_pi_add(kn, p[i + 1u], p[i + 5u]);
        kq = n3_pi_add(kq, p[i], p[i + 5u]);
        kq = n3_pi_add(kq, p[i + 1u], p[i + 4u]);
    }
    k[0] = (uint32_t)((ki - kn) * 2);
    k[1] = (uint32_t)(kq * 2);
}

/* The scale for a held peak pk: see the head of this file. */
static inline int32_t n3_pi_scale(int32_t gain, int32_t pk)
{
    const int32_t out = (pk * gain) >> 11;            /* codes the peak comes out at with the scale in use */
    if (gain == 0 || out > N3_PI_HIGH) gain = (N3_PI_PEAK << 11) / (pk + 1);
    else if (out < N3_PI_LOW) gain += (gain >> 3) + 1;
    return gain > N3_PI_GMAX ? N3_PI_GMAX : gain;
}

#ifndef N3_PI_SHARED_ONLY
/* z[c][k]: the probes of chain c, int16 I | Q << 16 at 16x the ring's int8. Probes 2k and 2k + 1 are a pair.
 * noise[c]: noise power of chain c, any common scale from 256 up to 2^30, or N3_PI_OUT.
 * st->par[0..3] and st->dc[] hold the DC of this job. */
N3_PI_FN void n3_mrc4_pi_update(n3_mrc4_pi_t *st, const uint32_t z[4][N3_PI_PROBES], const int32_t noise[4])
{
    uint32_t *const u = st->u;
    uint32_t rounds = 1u;
    int32_t lo = noise[0];
    for (uint32_t c = 1u; c < 4u; c++) if (noise[c] < lo) lo = noise[c];
    if (st->nb == 0) {                                /* equal weights, then a few steps on the first job */
        for (uint32_t c = 0u; c < 4u; c++) u[c] = N3_PI_IS_OUT(noise[c]) ? 0u : 64u;
        rounds = 4u;
    }
    do {
        int32_t s[8], norm = 0;
        for (uint32_t i = 0u; i < 8u; i++) s[i] = 0;
        for (uint32_t k = 0u; k < N3_PI_PROBES; k += 2u) {
            uint32_t d[4];
            int32_t yr = 0, yi = 0;
            for (uint32_t c = 0u; c < 4u; c++) {
                d[c] = dcf_sub(z[c][k], z[c][k + 1u]);
                yr = n3_pi_sub(yr, u[c], d[c]);
                yi = n3_pi_addx(yi, u[c], d[c]);
            }
            const uint32_t y = ((uint32_t)(yr >> 10) & 0xffffu) | ((uint32_t)(yi >> 10) << 16);
            for (uint32_t c = 0u; c < 4u; c++) {
                s[2u * c]      = n3_pi_add(s[2u * c], y, d[c]);
                s[2u * c + 1u] = n3_pi_subx(s[2u * c + 1u], d[c], y);
            }
        }
        for (uint32_t c = 4u; c--;) {
            int32_t f = lo / (noise[c] >> 8) + 1, a[2];
            if (f > 128) f = 128;
            for (uint32_t i = 0u; i < 2u; i++) {
                int32_t *const t = &s[2u * c + i];
                *t = (*t >> 7) * f + (((st->nb >> 8) * ((n3_pi_i16 *)&u[c])[i]) >> N3_PI_PULL);
                a[i] = n3_pi_abs(*t);
            }
            norm += (a[0] > a[1]) ? (a[0] + (a[1] >> 1)) : (a[1] + (a[0] >> 1));
        }
        st->nb += (norm - st->nb) >> 3;
        if (norm < 512) break;                        /* nothing received: keep the weights */
        uint32_t q = 0u;
        while (norm > 0x3fffff) { norm >>= 1; q++; }
        for (uint32_t i = 0u; i < 8u; i++) ((n3_pi_i16 *)u)[i] = (int16_t)(((s[i] >> q) * 256) / norm);
    } while (--rounds);

    int32_t gain = st->gain, pk = st->peak - (st->peak >> 5);
    for (uint32_t k = N3_PI_PROBES; k--;) {
        int32_t yr = 0, yi = 0;
        for (uint32_t c = 0u; c < 4u; c++) {
            const uint32_t d = dcf_sub(z[c][k], st->dc[c]);
            yr = n3_pi_sub(yr, u[c], d);
            yi = n3_pi_addx(yi, u[c], d);
        }
        yr = n3_pi_abs(yr >> 9);
        yi = n3_pi_abs(yi >> 9);
        if (yr > pk) pk = yr;
        if (yi > pk) pk = yi;
    }
    st->peak = pk;
    st->gain = gain = n3_pi_scale(gain, pk);
    n3_pi_put(&st->par[4], u, gain);
}
#endif /* N3_PI_SHARED_ONLY */

#endif /* N3_MRC4_PI_H */
