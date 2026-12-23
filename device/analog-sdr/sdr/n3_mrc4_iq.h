/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_mrc4_iq.h — Fixed-point coherent 4-antenna Maximal-Ratio Combining (MRC)
 * outputting combined 8-bit complex baseband I/Q (interleaved int8 I, int8 Q).
 *
 * The Sparrow2 AP Cortex-M7 computes the weights, the CP applies them.
 *
 * Input: 8-byte IQ8X4 ring slots, one per sample with all 4 chains in the same path mode
 *   (w0 = [I0, Q0, I1, Q1], w1 = [I2, Q2, I3, Q3] as signed int8).
 * Per-chain negated DC offsets come from quad_dc_probe() packed as int16x2:
 *   dc_w[0] = -(dcI0, dcI1), dc_w[1] = -(dcQ0, dcQ1),
 *   dc_w[2] = -(dcI2, dcI3), dc_w[3] = -(dcQ2, dcQ3).
 *
 * Coherent combining math (Brennan 1959):
 *   1. Score each carrier by power less envelope variation, smoothed at 1/16.
 *   2. Choose the highest score, keeping the current reference until a
 *      challenger beats it by 2x. Switching steps the combined carrier phase.
 *   3. Estimate smoothed cross-correlation C[c] = E[z_ref * conj(z_c)].
 *      Multiplying z_c by W[c] = C[c] / norm aligns z_c's carrier phase to z_ref
 *      and favours coherent paths.
 *   4. Normalize the approximate magnitudes to 256 (Q8) before packing.
 */
#ifndef N3_MRC4_IQ_H
#define N3_MRC4_IQ_H

#include <stdint.h>

typedef struct {
    int32_t  pwr[4];     /* smoothed, variation-adjusted carrier score */
    int32_t  cr[4];      /* smoothed Re(z_ref * conj(z_c)) */
    int32_t  ci[4];      /* smoothed Im(z_ref * conj(z_c)) */
    uint32_t wr[2];      /* packed int16x2 Q8 real weights: [Wr0, Wr1], [Wr2, Wr3] */
    uint32_t wi[2];      /* packed int16x2 Q8 imag weights: [Wi0, Wi1], [Wi2, Wi3] */
    uint32_t ref;        /* active reference chain (0..3) */
    uint32_t seeded;     /* 0 until first block updates weights */
} n3_mrc4_state_t;

static inline void n3_mrc4_reset(n3_mrc4_state_t *st)
{
    for (uint32_t i = 0u; i < 4u; i++) {
        st->pwr[i] = 0;
        st->cr[i]  = 0;
        st->ci[i]  = 0;
    }
    st->wr[0]  = 0x00000100u; /* chain 0 = 1.0 (256 in Q8) until seeded */
    st->wr[1]  = 0u;
    st->wi[0]  = 0u;
    st->wi[1]  = 0u;
    st->ref    = 0u;
    st->seeded = 0u;
}

static inline int32_t n3_mrc4_abs32(int32_t v)
{
    return v < 0 ? -v : v;
}

static inline uint32_t n3_mrc4_pack16(int32_t lo, int32_t hi)
{
    return ((uint32_t)(uint16_t)(int16_t)lo) | (((uint32_t)(uint16_t)(int16_t)hi) << 16);
}

static inline int8_t n3_mrc4_sat8(int32_t v)
{
    if (v > 127)  return 127;
    if (v < -128) return -128;
    return (int8_t)v;
}

/* One IQ8X4 slot (2 words at s) plus the negated DC nd = {ndI0..3, ndQ0..3} -> v = {I0..I3, Q0..Q3}.
 * Not inlined: both passes over the probe copy share it (the AP hook's ITCM is 24 KiB). */
static __attribute__((noinline)) void n3_mrc4_probe(const uint32_t *s, const int32_t nd[8], int32_t v[8])
{
    const uint32_t w0 = s[0], w1 = s[1];
    v[0] = (int8_t)(w0)       + nd[0];
    v[1] = (int8_t)(w0 >> 16) + nd[1];
    v[2] = (int8_t)(w1)       + nd[2];
    v[3] = (int8_t)(w1 >> 16) + nd[3];
    v[4] = (int8_t)(w0 >> 8)  + nd[4];
    v[5] = (int8_t)(w0 >> 24) + nd[5];
    v[6] = (int8_t)(w1 >> 8)  + nd[6];
    v[7] = (int8_t)(w1 >> 24) + nd[7];
}

/* Probes per weight update. The AP hook reads src from uncached SHARERAM, so each probe slot is read exactly once
 * (2 words into a 192 B stack copy) and both passes below read the copy. */
#define N3_MRC4_PROBES 24u

/* Update coherent MRC weights from N3_MRC4_PROBES strided IQ8X4 probes across [0, n_slots).
 * A slot is 2 words (8 B). Sums are unshifted (weak chains keep their low bits; the weights are
 * ratios, so only the norm < 16 floor sees the scale). dcf_pack clamps to +/-4095 before rounding to
 * int8 units, so |v| <= 384. The correlation magnitude is at most 24 * 2 * 384^2.
 * Even the max + min/2 approximation (factor <= sqrt(1.25)) fits int32 after Q8 scaling. */
static inline void n3_mrc4_update_weights(
    n3_mrc4_state_t *st, const uint32_t *src, uint32_t n_slots,
    const uint32_t dc_w[4], int cold_seed)
{
    if (n_slots == 0u) return;
    /* Unpack per-chain negated DC offsets into signed int32: nd[0..3] = I0..I3, nd[4..7] = Q0..Q3 */
    int32_t nd[8];
    for (uint32_t c = 0u; c < 4u; c++) {
        const uint32_t sh = (c & 1u) << 4;
        nd[c]      = (int16_t)(dc_w[c & 2u] >> sh);
        nd[4u + c] = (int16_t)(dc_w[(c & 2u) + 1u] >> sh);
    }
    int32_t v[8];

    /* Up to N3_MRC4_PROBES evenly-spaced probe slots across the chunk: the only reads of src */
    uint32_t step = n_slots / N3_MRC4_PROBES;
    if (step == 0u) step = 1u;
    const uint32_t n_probes = n_slots < N3_MRC4_PROBES ? n_slots : N3_MRC4_PROBES;
    uint32_t pw[2u * N3_MRC4_PROBES];

    /* No aggregate initializers here or below: in the -nostdlib M7 hooks GCC turns them into memset calls. */
    int32_t prev[4], p_acc[4], cr_acc[4], ci_acc[4];
    for (uint32_t c = 0u; c < 4u; c++) {
        prev[c] = p_acc[c] = 0;
        cr_acc[c] = ci_acc[c] = 0;
    }

    const int reset = cold_seed || !st->seeded;
    /* A constant-envelope FM carrier keeps its power across probes. For independent
     * complex Gaussian noise, power is exponential and E|p - p_prev| = E[p].
     * Penalize that variation before smoothing. Starting prev at zero cancels
     * the first sample. On a cold seed halve the penalty since there is only
     * one block to judge and no history to recover from a low estimate. */
    for (uint32_t k = 0u; k < n_probes; k++) {
        const uint32_t *s = src + (k * step) * 2u;
        pw[2u * k]      = s[0];
        pw[2u * k + 1u] = s[1];
        n3_mrc4_probe(pw + 2u * k, nd, v);
        for (uint32_t c = 0u; c < 4u; c++) {
            const int32_t p = v[c] * v[c] + v[4u + c] * v[4u + c];
            p_acc[c] += p;
            p_acc[c] -= n3_mrc4_abs32(p - prev[c]) >> reset;
            prev[c] = p;
        }
    }

    for (uint32_t c = 0u; c < 4u; c++) {
        const int32_t score = reset ? p_acc[c] : st->pwr[c] + ((p_acc[c] - st->pwr[c]) >> 4);
        st->pwr[c] = score > 0 ? score : 0;
    }

    /* Apply the 2x hysteresis once against the incumbent. */
    uint32_t best = st->ref & 3u;
    const int32_t best_p = st->pwr[best];
    int32_t thresh = reset ? best_p : best_p * 2;
    for (uint32_t c = 0u; c < 4u; c++) {
        if (st->pwr[c] > thresh) {
            best = c;
            thresh = st->pwr[c];
        }
    }
    const int ref_changed = reset || (best != st->ref);
    st->ref = best;

    /* Pass 2 (stack copy): cross-correlation z_ref * conj(z_c) */
    for (uint32_t k = 0u; k < n_probes; k++) {
        n3_mrc4_probe(pw + 2u * k, nd, v);
        const int32_t ri = v[best], rq = v[4u + best];
        for (uint32_t c = 0u; c < 4u; c++) {
            cr_acc[c] += ri * v[c] + rq * v[4u + c];
            ci_acc[c] += rq * v[c] - ri * v[4u + c];
        }
    }

    /* Keep the peer correlation estimate on similar paths. A dominant
     * reference must not be capped to the level of an arbitrarily weak copy.
     * Track phase at 1/4 when the carrier score exceeds 3/8 of the current
     * total reference power, otherwise smooth noisy probes at 1/16. */
    int32_t norm = 0, ref_w = st->pwr[best];
    const int shift = ref_w * 8 > cr_acc[best] * 3 ? 2 : 4;
    for (uint32_t c = 0u; c < 4u; c++) {
        st->cr[c] = ref_changed ? cr_acc[c] : (st->cr[c] + ((cr_acc[c] - st->cr[c]) >> shift));
        st->ci[c] = ref_changed ? ci_acc[c] : (st->ci[c] + ((ci_acc[c] - st->ci[c]) >> shift));
        if (c != best) {
            int32_t ar = n3_mrc4_abs32(st->cr[c]);
            int32_t ai = n3_mrc4_abs32(st->ci[c]);
            int32_t mag = (ar > ai) ? (ar + (ai >> 1)) : (ai + (ar >> 1));
            norm += mag;
            if (mag > ref_w) ref_w = mag;
        }
    }
    norm += ref_w;

    int16_t wr[4], wi[4];
    for (uint32_t c = 0u; c < 4u; c++) {
        const int32_t rc = (c == best) ? ref_w : st->cr[c];
        wr[c] = norm < 16 ? (c == best ? 256 : 0) : (rc * 256) / norm;
        wi[c] = norm < 16 ? 0 : (st->ci[c] * 256) / norm;
    }

    st->wr[0]  = n3_mrc4_pack16(wr[0], wr[1]);
    st->wr[1]  = n3_mrc4_pack16(wr[2], wr[3]);
    st->wi[0]  = n3_mrc4_pack16(wi[0], wi[1]);
    st->wi[1]  = n3_mrc4_pack16(wi[2], wi[3]);
    st->seeded = 1u;
}

/* Reference scalar 15.36 MSPS coherent 4-ant MRC -> interleaved int8 (I, Q). */
static inline void n3_mrc4_combine_15m_ref(
    const n3_mrc4_state_t *st, const uint32_t *src, int8_t *dst_iq,
    uint32_t n_out, const uint32_t dc_w[4])
{
    const int32_t ndi[4] = {
        (int16_t)(dc_w[0] & 0xffffu), (int16_t)(dc_w[0] >> 16),
        (int16_t)(dc_w[2] & 0xffffu), (int16_t)(dc_w[2] >> 16)
    };
    const int32_t ndq[4] = {
        (int16_t)(dc_w[1] & 0xffffu), (int16_t)(dc_w[1] >> 16),
        (int16_t)(dc_w[3] & 0xffffu), (int16_t)(dc_w[3] >> 16)
    };
    const int32_t wr[4] = {
        (int16_t)(st->wr[0] & 0xffffu), (int16_t)(st->wr[0] >> 16),
        (int16_t)(st->wr[1] & 0xffffu), (int16_t)(st->wr[1] >> 16)
    };
    const int32_t wi[4] = {
        (int16_t)(st->wi[0] & 0xffffu), (int16_t)(st->wi[0] >> 16),
        (int16_t)(st->wi[1] & 0xffffu), (int16_t)(st->wi[1] >> 16)
    };
    for (uint32_t k = 0u; k < n_out; k++) {
        const uint32_t w0 = src[k * 2u];
        const uint32_t w1 = src[k * 2u + 1u];
        const int32_t vi[4] = {
            (int8_t)(w0) + ndi[0], (int8_t)(w0 >> 16) + ndi[1],
            (int8_t)(w1) + ndi[2], (int8_t)(w1 >> 16) + ndi[3]
        };
        const int32_t vq[4] = {
            (int8_t)(w0 >> 8) + ndq[0], (int8_t)(w0 >> 24) + ndq[1],
            (int8_t)(w1 >> 8) + ndq[2], (int8_t)(w1 >> 24) + ndq[3]
        };
        int32_t oi = 0, oq = 0;
        for (uint32_t c = 0u; c < 4u; c++) {
            oi += wr[c] * vi[c] - wi[c] * vq[c];
            oq += wi[c] * vi[c] + wr[c] * vq[c];
        }
        dst_iq[2u * k]      = n3_mrc4_sat8(oi >> 8);
        dst_iq[2u * k + 1u] = n3_mrc4_sat8(oq >> 8);
    }
}

/* Reference scalar 30.72 -> 15.36 MSPS pair-averaged coherent 4-ant MRC -> int8 (I, Q).
 * Consumes 2 * n_out IQ8X4 slots (16 B per output sample). Exact 16-bit pair sum before
 * coherent weighting (zero >>1 quantization loss on low-amplitude samples). */
static inline void n3_mrc4_combine_30m_ref(
    const n3_mrc4_state_t *st, const uint32_t *src, int8_t *dst_iq,
    uint32_t n_out, const uint32_t dc_w[4])
{
    const int32_t ndi2[4] = {
        2 * (int16_t)(dc_w[0] & 0xffffu), 2 * (int16_t)(dc_w[0] >> 16),
        2 * (int16_t)(dc_w[2] & 0xffffu), 2 * (int16_t)(dc_w[2] >> 16)
    };
    const int32_t ndq2[4] = {
        2 * (int16_t)(dc_w[1] & 0xffffu), 2 * (int16_t)(dc_w[1] >> 16),
        2 * (int16_t)(dc_w[3] & 0xffffu), 2 * (int16_t)(dc_w[3] >> 16)
    };
    const int32_t wr[4] = {
        (int16_t)(st->wr[0] & 0xffffu), (int16_t)(st->wr[0] >> 16),
        (int16_t)(st->wr[1] & 0xffffu), (int16_t)(st->wr[1] >> 16)
    };
    const int32_t wi[4] = {
        (int16_t)(st->wi[0] & 0xffffu), (int16_t)(st->wi[0] >> 16),
        (int16_t)(st->wi[1] & 0xffffu), (int16_t)(st->wi[1] >> 16)
    };
    for (uint32_t k = 0u; k < n_out; k++) {
        const uint32_t a0 = src[k * 4u],      a1 = src[k * 4u + 1u];
        const uint32_t b0 = src[k * 4u + 2u], b1 = src[k * 4u + 3u];
        const int32_t vi[4] = {
            (int8_t)(a0) + (int8_t)(b0) + ndi2[0],
            (int8_t)(a0 >> 16) + (int8_t)(b0 >> 16) + ndi2[1],
            (int8_t)(a1) + (int8_t)(b1) + ndi2[2],
            (int8_t)(a1 >> 16) + (int8_t)(b1 >> 16) + ndi2[3]
        };
        const int32_t vq[4] = {
            (int8_t)(a0 >> 8) + (int8_t)(b0 >> 8) + ndq2[0],
            (int8_t)(a0 >> 24) + (int8_t)(b0 >> 24) + ndq2[1],
            (int8_t)(a1 >> 8) + (int8_t)(b1 >> 8) + ndq2[2],
            (int8_t)(a1 >> 24) + (int8_t)(b1 >> 24) + ndq2[3]
        };
        int32_t oi = 0, oq = 0;
        for (uint32_t c = 0u; c < 4u; c++) {
            oi += wr[c] * vi[c] - wi[c] * vq[c];
            oq += wi[c] * vi[c] + wr[c] * vq[c];
        }
        dst_iq[2u * k]      = n3_mrc4_sat8(oi >> 9);
        dst_iq[2u * k + 1u] = n3_mrc4_sat8(oq >> 9);
    }
}

#endif /* N3_MRC4_IQ_H */
