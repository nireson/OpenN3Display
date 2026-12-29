/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_mrc4_ls.h - coherent 4-antenna weights that null an interferer: least-squares constant-modulus steps (LS-CMA) that
 * keep hold of the video's channel vector. The weights of the AP hook at 10 and 20 MHz, through s2_quad_pi.h, in place
 * of the power method of n3_mrc4_pi.h, which moves towards the loudest signal whatever it is (issue 83).
 *
 *   C_ab = sum_k conj(z_a) z_b    covariance of the 24 probes, half of it kept from job to job
 *   y    = sum_c u_c z_c, t = y / |y|    what the output would be if it were a clean FM carrier
 *   p_a  = sum_k conj(z_a) t      the channel vector of whatever the output follows, half kept
 *   u    = (C + load)^-1 p        the weights that come closest to t: what does not fit t is nulled
 *
 * A step starts from the weights in use. If p has turned away from the p of the last job (|cos|^2 under 15/16), the
 * output has begun to follow something else: a burst. The step is then done again from (C + load)^-1 p_last, the
 * covariance of this job with the direction of the video, so the null is there in the job in which the burst begins.
 *
 * A steady FM carrier that is there from the start looks like video to all this. Only the A55 can tell: it finds no sync.
 * It then counts up FM flag bits 24 to 26 (n3_lscma_ctrl.h) and the weights start again at a right angle to p, from the
 * chain that the low two bits name, followed by three steps without the old p. A new stream takes the count over without
 * a restart: hook and daemon do not start together, and equal weights are a fresh start already. So does a job with chains
 * left out: a direction at a right angle to p would give them weight.
 *
 * load, on the diagonal: 1/168 of the video's own power (never a share of the total power: that would fill the null. It also
 * limits how far a noisy chain is turned down; less of it costs more in fading), a floor
 * for the rounding of int8, 2^-13 of the loudest chain so that every pivot stays positive, and, from a first
 * elimination, half the smallest pivot. That pivot is what no other chain explains, the noise; without it the inverse
 * fits the noise of 48 probes and a weak fading picture loses 1 to 5 dB (host model).
 *
 * Nothing received: b = 0 has no direction, and the weights stay. They must never all be 0: y, t and p would then be 0
 * for good.
 *
 * Bounds for any ring content (int8) and DC words within +-256 codes (dcf_pack), c = largest |I| or |Q| of a probe:
 *   probe less DC, halved: c <= 3072 in 1/8 code. Lossless: ring and DC words are whole codes, 1/16 code units.
 *   C: 24 x 2 c^2, x 2 for what is kept = 9.1e8. With load, at most x 1.5 + 2^-13 = 1.4e9.
 *   sum |Re u| + |Im u| <= 256: |y| <= 7.9e5, y x 1024 <= 8.1e8.
 *   |t| <= 1054, |p_a| <= 4345 x 1054 x 48 = 2.2e8, its square in 64 bits.
 *   solve: C is shifted up until the loudest chain has 2^28 to 2^29, and 2^-13 of it on the diagonal is a pivot of 2^15 or
 *   more. One 32-bit division a pivot, products in 64 bits. tests/test_quad_lscma.py searches for the worst case.
 * Integer only. 64-bit shifts by constants alone, which need no libgcc.
 */
#ifndef N3_MRC4_LS_H
#define N3_MRC4_LS_H

#include "n3_mrc4_pi.h"

#define N3_LS_COLD   1u           /* mode: the gain has changed, keep nothing of C and p */
#define N3_LS_DROP   0xf0u        /* mode: chains left out, 16 << chain; their probes are 0 */
#define N3_LS_REQ    0x700u       /* mode: the A55's restart count, FM flag bits 24 to 26 >> 16 */
#define N3_LS_FLOOR  128          /* load for rounding, units of C */
#define N3_LS_REDO   2u           /* passes left + 1 after a turn of p */
#define N3_LS_RESTART 4u          /* ... after a restart */

typedef struct {
    int32_t  c[4][5][2];          /* +0x00: C, Re and Im; column 4 is p */
    uint32_t req;                 /* +0xa0: N3_LS_REQ of the last job */
} n3_ls_t;

/* A direction: int16 pairs whose largest part has 13 bits, the sum of their squares, and the power behind it */
typedef struct { uint32_t v[4]; int32_t n, sig; } n3_ls_vec_t;

/* Out of line and with the options that make them smallest: the hook has 24 KiB. The second option also keeps gcc from
 * calling a memset() that the hook does not have. */
#if defined(__ARM_FEATURE_DSP)
#define N3_LS_FN static __attribute__((noinline, noclone, optimize("no-schedule-insns2", "no-tree-loop-distribute-patterns", "no-tree-loop-im", "no-move-loop-invariants")))
#else
#define N3_LS_FN static __attribute__((noinline))
#endif

/* Combiner output for probe k: Q8 weights x 1/8 code */
N3_LS_FN void n3_ls_out(int32_t y[2], const uint32_t *u, const uint32_t (*z)[N3_PI_PROBES], uint32_t k)
{
    int32_t r = 0, i = 0;
    for (uint32_t c = 0u; c < 4u; c++) {
        r = n3_pi_sub(r, u[c], z[c][k]);
        i = n3_pi_addx(i, u[c], z[c][k]);
    }
    y[0] = r;
    y[1] = i;
}

/* s += sum_n conj(a) b */
N3_LS_FN void n3_ls_dot(int32_t s[2], const uint32_t *a, const uint32_t *b, uint32_t n)
{
    int32_t r = s[0], i = s[1];
    do {
        const uint32_t x = *a++, y = *b++;
        r = n3_pi_add(r, x, y);
        i = n3_pi_subx(i, x, y);
    } while (--n);
    s[0] = r;
    s[1] = i;
}

/* o = v[], four complex numbers `step` words apart */
N3_LS_FN void n3_ls_pack(n3_ls_vec_t *o, const int32_t *v, uint32_t step)
{
    int32_t m = 1, n = 0, sig = 0;
    for (uint32_t i = 0u; i < 8u; i++) {
        const int32_t x = v[(i >> 1) * step + (i & 1u)];
        m |= n3_pi_abs(x);
        sig += (int32_t)(((int64_t)x * x) >> 33);     /* for p: 1/168 of the power it stands for in C */
    }
    o->sig = sig;
    const int32_t s = 19 - __builtin_clz((uint32_t)m);
    for (uint32_t i = 0u; i < 8u; i++) {
        const int32_t x = v[(i >> 1) * step + (i & 1u)], a = s >= 0 ? x >> s : x * (1 << -s);
        ((n3_pi_i16 *)o->v)[i] = (int16_t)a;
        n += a * a;
    }
    o->n = n;
}

/* d -= m v, m in Q16. mi = -m[1]: d -= conj(m) v */
static inline __attribute__((always_inline)) void n3_ls_sub(int32_t *d, const int32_t *m, const int32_t *v, int32_t mi)
{
    const int32_t re = (int32_t)(((int64_t)m[0] * v[0] - (int64_t)mi * v[1]) >> 16);
    const int32_t im = (int32_t)(((int64_t)m[0] * v[1] + (int64_t)mi * v[0]) >> 16);
    d[0] -= re;
    d[1] -= im;
}

/* u = (C + load)^-1 b, scaled to sum |Re u| + |Im u| <= 256. b = 0: u stays. */
N3_LS_FN void n3_ls_solve(uint32_t *u, const n3_ls_t *ls, const n3_ls_vec_t *b)
{
    int32_t a[4][5][2], inv[4], q[4], load = b->sig + N3_LS_FLOOR;
    for (uint32_t pass = 2u; pass--;) {
        int32_t mx = 0, lo = 0x7fffffff;
        for (uint32_t i = 0u; i < 4u; i++) if (ls->c[i][i][0] > mx) mx = ls->c[i][i][0];
        load += mx >> 13;
        mx += load;
        const uint32_t sh = (uint32_t)__builtin_clz((uint32_t)mx) - 1u;
        for (uint32_t i = 0u; i < 4u; i++) {
            for (uint32_t k = 0u; k < 4u; k++) for (uint32_t h = 0u; h < 2u; h++)
                a[i][k][h] = ((ls->c[i][k][h] + ((i == k && !h) ? load : 0)) * (1 << sh)) >> 2;
            a[i][4][0] = (int16_t)b->v[i] * 1024;
            a[i][4][1] = ((int32_t)b->v[i] >> 16) * 1024;
        }
        for (uint32_t j = 0u; j < 4u; j++) {          /* L D L^H: below the diagonal L in Q16, b goes along */
            const int32_t p = a[j][j][0], s = 16 - __builtin_clz((uint32_t)(p | 0x8000));
            if (p < lo) lo = p;
            q[j] = s;
            inv[j] = (int32_t)(0x7fffffffu / ((uint32_t)p >> s | 1u));
            for (uint32_t i = j + 1u; i < 4u; i++) {
                int32_t *const m = a[i][j];
                for (uint32_t h = 0u; h < 2u; h++) m[h] = (int32_t)(((int64_t)m[h] * inv[j]) >> 15) >> s;
                for (uint32_t k = j + 1u; k < 5u; k++) n3_ls_sub(a[i][k], m, a[j][k], m[1]);
            }
        }
        load += (lo >> (sh >= 2u ? sh - 2u : 0u)) >> 1;
    }
    for (uint32_t j = 4u; j--;) {
        int32_t *const x = a[j][4];
        for (uint32_t h = 0u; h < 2u; h++) x[h] = (int32_t)(((int64_t)x[h] * inv[j]) >> 10) >> q[j];
        for (uint32_t k = j + 1u; k < 4u; k++) n3_ls_sub(x, a[k][j], a[k][4], -a[k][j][1]);
    }
    n3_ls_vec_t t;
    int32_t norm = 1;
    n3_ls_pack(&t, a[0][4], 10u);
    for (uint32_t i = 0u; i < 8u; i++) norm += n3_pi_abs(((const n3_pi_i16 *)t.v)[i]);
    if (norm > 1) for (uint32_t i = 0u; i < 8u; i++) ((n3_pi_i16 *)u)[i] = (int16_t)(((const n3_pi_i16 *)t.v)[i] * 256 / norm);
}

/* One job. z[0..3][k]: the probes of each chain, int16 I | Q << 16 at 16x the ring's int8, 0 for a chain left out; z[4]
 * is work space. st->dc[] holds the DC of this job. Leaves the weights in st->u and st->par[4..7]. */
N3_LS_FN void n3_mrc4_ls_update(n3_mrc4_pi_t *st, n3_ls_t *ls, uint32_t z[5][N3_PI_PROBES], uint32_t mode)
{
    uint32_t *const u = st->u;
    n3_ls_vec_t pp, ps;                               /* p of the last job, p of this one */
    uint32_t cold = mode & N3_LS_COLD, left = 0u;
    const uint32_t req = mode & N3_LS_REQ;
    uint32_t orth = req != ls->req && !(mode & N3_LS_DROP);      /* with chains left out only QUAD's count is taken over */
    int32_t prev[4][2], y[2];
    ls->req = req;
    if (st->nb == 0) {                                /* new stream or other antennas */
        st->nb = 1;
        cold = 1u;
        orth = 0u;
        for (uint32_t c = 0u; c < 4u; c++) {
            u[c] = (mode & (16u << c)) ? 0u : 64u;
            ls->c[c][4][0] = ls->c[c][4][1] = 0;
        }
    }
    for (uint32_t c = 0u; c < 4u; c++) {
        for (uint32_t k = 0u; k < N3_PI_PROBES; k++) z[c][k] = dcf_hsub(z[c][k], st->dc[c]);
        for (uint32_t h = 0u; h < 2u; h++) prev[c][h] = ls->c[c][4][h];
    }
    n3_ls_pack(&pp, prev[0], 2u);
    do {
        for (uint32_t k = 0u; k < N3_PI_PROBES; k++) {
            n3_ls_out(y, u, (const uint32_t (*)[N3_PI_PROBES])z, k);
            const int32_t r = n3_pi_abs(y[0]), i = n3_pi_abs(y[1]);
            const int32_t m = (r > i ? r + ((i * 3) >> 3) : i + ((r * 3) >> 3)) + 1;      /* |y| to 7 % */
            z[4][k] = ((uint32_t)(y[0] * 1024 / m) & 0xffffu) | ((uint32_t)(y[1] * 1024 / m) << 16);
        }
        for (uint32_t c = 0u; c < 4u; c++) for (uint32_t b = left ? 4u : 0u; b < 5u; b++) {
            int32_t *const g = ls->c[c][b];
            const int32_t *const o = b == 4u ? prev[c] : g;
            const uint32_t keep = !(cold | (orth && b == 4u));
            for (uint32_t h = 0u; h < 2u; h++) g[h] = keep ? o[h] >> 1 : 0;
            n3_ls_dot(g, z[c], z[b], N3_PI_PROBES);
        }
        n3_ls_pack(&ps, ls->c[0][4], 10u);
        if (!left) {
            int32_t d[2] = { 0, 0 };
            n3_ls_dot(d, pp.v, ps.v, 4u);
            if (orth) {                               /* p conj(p_j) - e_j |p|^2 */
                const uint32_t j = (req >> 8) & 3u;
                for (uint32_t c = 0u; c < 4u; c++) {
                    prev[c][0] = c == j ? -pp.n : 0;
                    prev[c][1] = 0;
                    n3_ls_dot(prev[c], &pp.v[j], &pp.v[c], 1u);
                }
                n3_ls_pack(&pp, prev[0], 2u);
                pp.sig = ps.sig;
                left = N3_LS_RESTART;
            } else if ((int64_t)d[0] * d[0] + (int64_t)d[1] * d[1] < (int64_t)pp.n * (ps.n - (ps.n >> 4))) left = N3_LS_REDO;
            if (left) { n3_ls_solve(u, ls, &pp); continue; }
        }
        n3_ls_solve(u, ls, &ps);
    } while (left && --left);

    /* the common scale: as n3_mrc4_pi_update(), whose probes have twice the size */
    int32_t gain = st->gain, pk = st->peak - (st->peak >> 5);
    for (uint32_t k = N3_PI_PROBES; k--;) {
        n3_ls_out(y, u, (const uint32_t (*)[N3_PI_PROBES])z, k);
        for (uint32_t h = 0u; h < 2u; h++) {
            const int32_t v = n3_pi_abs(y[h] >> 8);
            if (v > pk) pk = v;
        }
    }
    st->peak = pk;
    st->gain = gain = n3_pi_scale(gain, pk);
    n3_pi_put(&st->par[4], u, gain);
}

#endif /* N3_MRC4_LS_H */
