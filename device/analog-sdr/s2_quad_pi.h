/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * s2_quad_pi.h - QUAD probe, per-chain DC and weights of the opt-in AP hook variant (-DODJI_QUAD_PI). Included by
 * s2_ap_hook.c in place of mrc4_iq_weights(); replaces quad_dc_probe() too. Also built by tests/test_quad_pi.py.
 * Not run on goggles.
 *
 * One set of 24 ring reads a job serves the gain loop, the DC and the weights (n3_mrc4_pi.h).
 *   Coherent I/Q: 12 pairs over the whole job. The CP subtracts a slow DC per chain, 1/16 a job, whose words move only
 *     when they are more than 1.25 codes off. That keeps a static offset out of the int8 range. The radio's fast DC
 *     steps stay in the output for the A55, which sees every sample.
 *   Mode 7 (I/Q flag clear): probes, fit and DC words of the shipped hook, except after a cold seed.
 *
 * Which DC the CP subtracts depends on the A55 detector behind it. The daemon says so in every request: FM flag bit 18
 * (FM_FLG_A55_DC), set only while sdr/n3_iq_dc.h runs (file exp_iq_dc).
 *   set:   slow DC as above.
 *   clear: fast DC, the words of this job's fit, as the shipped hook sends them. The shipped detector does not follow
 *          DC steps, and with slow DC it was worse than the shipped QUAD in about half of the model's cases. With the
 *          tracking detector fast DC put the worst lines more than 0.3 dB behind slow DC in 29 % of the cases.
 * The shipped hook does not read bit 18, and a daemon that does not know it leaves it clear: every pair works.
 *
 * Cold seed (new stream, gain change): the fit starts from the mean of 24 probes spread over the job if that is more
 * than QUAD_PI_FAR from the DC in use, else from the DC in use. The shipped probe starts from 0 and takes 8 probes
 * from its 256-sample seed, too few for dcf_fit(), so a DC larger than the carrier was not found. The mean alone is
 * no answer either: while the carrier stands still (flat picture at the receive centre) it is a point on the circle,
 * one radius off, and the CP then takes the carrier away with the DC. In the model that cost a line at 33 to 56 % of
 * the gain changes with jobs of 512 to 1200 samples. With a stored DC some radii of the new carrier off the fit may
 * find nothing: after QUAD_PI_TRIES such jobs dcf_fit() takes the mean. The DC words still move by 1/16 a job after a
 * start from the DC in use: following the fit at once gave the A55 more steps to find and cost more lines. A job too
 * short for 12 pairs leaves the cold seed to the next one.
 *
 * All smoothing is per job, here and in n3_mrc4_pi.h, and jobs are not all 2048 samples: the read loop waits for 4096
 * only while a CP job runs and takes any backlog of 512 or more once the CP is free. A model of the loop gives a median
 * of 800 to 1400 samples, so the time constants are up to 3 times shorter than with full jobs. Not measured on goggles.
 *
 * From the PC (address from the link map in build/hooks/; tests/test_quad_pi.py checks it):
 *   readmem 61180970 84    N3_PI_ID 0x31495051 once QUAD has run, then the rest of n3_mrc4_pi_t; the last word is
 *                          fast_dc (1 = fast DC in the last job). The shipped hook keeps the power of chain 0 (g_mrc4)
 *                          at that address, which never gets that large.
 */
#ifndef S2_QUAD_PI_H
#define S2_QUAD_PI_H
#include "sdr/n3_mrc4_pi.h"

#define QUAD_PI_COLD 1u       /* mode bits of quad_pi_probe() */
#define QUAD_PI_IQ   2u       /* coherent I/Q; clear: mode 7 */
#define QUAD_PI_SLOW 4u       /* with QUAD_PI_IQ: the A55 follows the DC (FM_FLG_A55_DC >> 16) */
#define QUAD_PI_BAND 20480    /* 1.25 codes, Q14 */
#define QUAD_PI_FAR  6144     /* 6 x mean_abs = 3.8 carrier radii, Q10: a DC further off is found from the mean */
#define QUAD_PI_TRIES 4u      /* jobs in a row without a fit after a cold seed before dcf_fit() takes the mean */

static struct {
    n3_mrc4_pi_t w;           /* +0x00; w.id is the word the PC reads */
    uint32_t fast_dc;         /* +0x50: the last job had fast DC words (report only) */
    uint32_t cold;            /* a cold seed waits for a job long enough */
    int32_t  slow[8];         /* smoothed DC, codes in Q14, I and Q of each chain */
} g_pi;

/* Fills g_pi.w.par, the CP's parameter words, for the job about to be submitted. Returns the largest mean_abs of the
 * four chains: what the shipped quad_dc_probe() puts in *out_ma. */
static __attribute__((noinline)) uint32_t quad_pi_probe(const uint32_t *src, uint32_t n_samps, uint32_t mode)
{
    uint32_t z[4][N3_PI_PROBES];
    uint32_t n, pitch = 80u, spans = 10u;             /* mode 7: pairs 5 samples apart, one every 80 */
    mode |= g_pi.cold;
    const uint32_t fast = !(mode & QUAD_PI_SLOW);
    g_pi.fast_dc = fast;
    if (mode) {
        pitch = n_samps / 12u;
        spans = 13u;                                  /* 5 and 8 samples apart, in turn */
        n = pitch > 8u ? N3_PI_PROBES : 0u;
    } else {
        n = dcf_count(n_samps, 80u);
        if (n > N3_PI_PROBES) n = N3_PI_PROBES;
    }
    uint32_t span = DCF_SHORT;
    for (uint32_t k = 0u; k < n; k++) {
        uint32_t ww[2];
#if defined(__ARM_FEATURE_DSP)
        __asm__("ldrd %0, %1, [%2]" : "=r"(ww[0]), "=r"(ww[1]) : "r"(src), "m"(*(const uint32_t (*)[2])src));
#else
        ww[0] = src[0]; ww[1] = src[1];
#endif
        const int8_t *b = (const int8_t *)ww;
        for (uint32_t c = 0u; c < 4u; c++) {
            z[c][k] = ((uint32_t)(uint16_t)(b[2u * c] * 16)) | ((uint32_t)(uint16_t)(b[2u * c + 1u] * 16) << 16);
        }
        if (k & 1u) { src += 2u * (pitch - span); span = spans - span; }
        else src += 2u * span;
    }
    const uint32_t cold = n ? (mode & QUAD_PI_COLD) : 0u;
    g_pi.cold = (mode & QUAD_PI_COLD) ^ cold;
    uint32_t max_ma = 0u;
    for (uint32_t c = 0u; c < 4u; c++) {
        int32_t *const q = &g_qdc.dc_q10[2u * c];
        if (cold) {
            int32_t si = 0, sq = 0;
            for (uint32_t k = 0u; k < n; k++) { si += (int16_t)z[c][k]; sq += (int32_t)z[c][k] >> 16; }
            si = si * 128 / 3;                        /* / 24 probes * 1024 */
            sq = sq * 128 / 3;
            const int32_t far = (int32_t)(g_qdc.ma[c] * QUAD_PI_FAR);
            if (n3_pi_abs(si - q[0]) > far || n3_pi_abs(sq - q[1]) > far) { q[0] = si; q[1] = sq; }
            g_qdc.ma[c] = 0u;
            g_qdc.idle[c] = DCF_IDLE - QUAD_PI_TRIES;
            g_pi.w.gain = 0;
        }
        const uint32_t d = dcf_fit(z[c], n, &q[0], &q[1], &g_qdc.ma[c], &g_qdc.idle[c]);
        if (g_qdc.ma[c] > max_ma) max_ma = g_qdc.ma[c];
        for (uint32_t i = 0u; i < 2u; i++) {
            const int32_t f = (i ? (int32_t)d >> 16 : (int16_t)d) * 1024;
            int32_t *const s = &g_pi.slow[2u * c + i];
            n3_pi_i16 *const h = (n3_pi_i16 *)&g_pi.w.dc[c] + i;       /* the DC in use, 1/16 code */
            *s += (f - *s) >> 4;
            const int32_t e = *s - *h * 1024;
            if (cold || fast) *s = f;
            else if (e <= QUAD_PI_BAND && e >= -QUAD_PI_BAND) continue;
            const int32_t v = (*s + 8192) >> 14;      /* whole codes */
            *h = (int16_t)(v * 16);
            ((n3_pi_i16 *)g_pi.w.par)[c + (c & 2u) + 2u * i] = (int16_t)-v;
        }
    }
    g_pi.w.id = N3_PI_ID;
    if (n && (mode & QUAD_PI_IQ)) n3_mrc4_pi_update(&g_pi.w, (const uint32_t (*)[N3_PI_PROBES])z);
    return max_ma;
}
#endif /* S2_QUAD_PI_H */
