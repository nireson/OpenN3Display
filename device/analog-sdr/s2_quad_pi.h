/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * s2_quad_pi.h - QUAD (mask 0x0f) probe, per-chain DC and weights of s2_ap_hook.c. Also built by tests/test_quad_pi.py.
 *   Shipped hook (QUAD_PI_LS): the probe, and the weights of sdr/n3_mrc4_ls.h, at 10 and 20 MHz.
 *   Comparison builds, for the bench only:
 *     -DODJI_QUAD_POWER_WEIGHTS (build_hooks.ps1 -PowerQuad): the weights of v0.7.0 (sdr/n3_mrc4_pi.h) at both, no
 *       ODJI_CAP_LSCMA. The rest is the shipped hook.
 *     -DODJI_QUAD_OLD_WEIGHTS (build_hooks.ps1 -OldQuad): at 10 MHz only the probe, in mode 0, for the DC and the level;
 *       the weights there are those of sdr/n3_mrc4_iq.h. At 20 MHz as v0.7.0.
 *
 * One set of 24 ring reads a job serves the gain loop, the DC and the weights.
 *   Coherent I/Q: 12 pairs over the whole job. The CP subtracts a slow DC per chain, 1/16 a job, whose words move only
 *     when they are more than 1.25 codes off. That keeps a static offset out of the int8 range. The radio's fast DC
 *     steps stay in the output for the A55, which sees every sample.
 *   Mode 7 (I/Q flag clear) and 10 MHz of the comparison build: probe places and fit of DUAL, and its DC words. In the
 *     shipped hook a cold seed there goes by the rule below; the comparison build starts the fit from 0.
 *
 * Which DC the CP subtracts depends on the A55 detector behind it. The daemon says so in every request: FM flag bit 18
 * (FM_FLG_A55_DC), set only while sdr/n3_iq_dc.h runs: whenever antennas are combined as I/Q. Not at 10 MHz with the
 * opt-out file no_iq_dc, and never on a CPU without FP16.
 *   set:   slow DC as above.
 *   clear: fast DC, the words of this job's fit, as the shipped hook sends them. The shipped detector does not follow
 *          DC steps, and with slow DC it was worse than the shipped QUAD in about half of the model's cases. With the
 *          tracking detector fast DC put the worst lines more than 0.3 dB behind slow DC in 29 % of the cases.
 * Hooks up to v0.6.3 do not read bit 18, and a daemon that does not know it leaves it clear: every pair works.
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
 * All smoothing is per job, here and in the weights, and jobs are not all 2048 samples: the read loop waits for 4096
 * only while a CP job runs and takes any backlog of 512 or more once the CP is free. On goggles the jobs came out at
 * about 2,000 samples (docs/ANALOG_RESEARCH.md 41.6), 0.13 ms each.
 *
 * The next two paragraphs are about the comparison builds only. The weights of n3_mrc4_ls.h have the noise in their
 * covariance.
 *
 * Noise of each chain (g_pi.noise, for the weights): from the same probes, see quad_pi_probe(). It rises by 1/8 of the
 * difference a job and falls by 1/32, so a chain with interference that comes and goes stays marked. It starts at 2^15
 * for all: without that the first 1 to 7 jobs of a stream gave up to a third of the signal away (host tests).
 *
 * Empty chains (DUAL at 20 MHz runs with RX0 and RX1 at 0): a chain without a carrier has next to no noise of its own.
 * As the smallest noise it would turn every live chain down to a few 1/128, and a last bit that toggles then took 25 to
 * 47 % of the weight (host model). So a chain under QUAD_PI_EMPTY and under a quarter of the loudest does not set the
 * noise floor: it goes in as very noisy. A live chain that far down has under a sixteenth of the power of the loudest.
 * Only at 20 MHz, where DUAL leaves RX0 and RX1 empty: beside a loud chain of noise, live chains of 1.5 codes and less
 * do better without the rule (host test). A last bit that toggles reads 8. Not higher than 12: at 24, live chains of up to 2.3 codes beside a loud chain of nothing
 * but noise counted as empty, and the noise took all the weight (host test).
 *
 * Chains left out (FM flag bits 20 to 23, QUAD_PI_DROP; ODJI_CAP_CHAIN_DROP): DUAL is ANT2 + ANT3 and one antenna is
 * that chain alone, while the radio goes on filling the ring with all four. A chain left out counts for nothing: probes,
 * DC and level 0, weight exactly 0. When the bits change, the job starts like a new stream (cold seed, equal weights and
 * noise for the chains that are in), so nothing of the last set stays. All bits 0 = QUAD, as before.
 *
 * Restart of the weights (FM flag bits 24 to 26, ODJI_CAP_LSCMA): a count of the A55 (sdr/n3_lscma_ctrl.h). A job with
 * another count than the last one starts the weights again (sdr/n3_mrc4_ls.h). The daemon sends its count in every I/Q
 * request with mask 0x0f, also for DUAL and one antenna: a request without it would read as count 0, a restart. Hooks
 * without the capability do not read the bits.
 *
 * From the PC (address from the link map in build/hooks/; tests/test_quad_pi.py checks it):
 *   readmem 61180970 54    (hex, 84 bytes) N3_PI_ID 0x31495051 once QUAD has run, then the rest of n3_mrc4_pi_t; the
 *                          last word is fast_dc (1 = fast DC in the last job). With -OldQuad the weights there are
 *                          live only at 20 MHz. Hooks up to v0.6.2 keep the power of chain 0 (g_mrc4) at that
 *                          address, which never gets that large.
 *   readmem 611809e8 10    (16 bytes) shipped hook: cycles (624 MHz) that probe and weights took, last job and most since
 *                          the radio was loaded, with every interrupt in between; w32 611809ec 0 clears the most. A job of
 *                          2,048 samples may take 83,100. Comparison builds: noise of RX0, RX1, ANT2, ANT3; all alike
 *                          within 2x = no chain is turned down.
 *   readmem 611809fc a4    (hex, 164 bytes) n3_ls_t of the shipped hook: C and p, int32 Re and Im, row by row: the power
 *                          of RX0, RX1, ANT2, ANT3 is at +00, +30, +60, +90. +a0 the restart count of the last request
 *                          (0x100 a step).
 */
#ifndef S2_QUAD_PI_H
#define S2_QUAD_PI_H
#if !defined(ODJI_QUAD_OLD_WEIGHTS) && !defined(ODJI_QUAD_POWER_WEIGHTS)
#define QUAD_PI_LS 1
#define N3_PI_SHARED_ONLY
#include "sdr/n3_mrc4_ls.h"
#define QUAD_PI_ROWS 5u       /* probes of the four chains, and work space of n3_mrc4_ls_update() */
#else
#include "sdr/n3_mrc4_pi.h"
#define QUAD_PI_ROWS 4u
#endif

#define QUAD_PI_COLD 1u       /* mode bits of quad_pi_probe() */
#define QUAD_PI_IQ   2u       /* coherent I/Q; clear: mode 7 */
#define QUAD_PI_SLOW 4u       /* with QUAD_PI_IQ: the A55 follows the DC (FM_FLG_A55_DC >> 16) */
#define QUAD_PI_X2   8u       /* 30.72 MSPS slots, two per output: strides doubled, the pairs span the same time */
#ifndef ODJI_QUAD_OLD_WEIGHTS
#define QUAD_PI_DROP 0xf0u    /* chains left out: 16 << chain (RX0, RX1, ANT2, ANT3), FM flag bits 20 to 23 >> 16 */
#else
#define QUAD_PI_DROP 0u       /* the comparison build has no room for it, and does not report the capability */
#endif
#ifdef QUAD_PI_LS
#define QUAD_PI_REQ  0x700u   /* the A55's restart count: FM flag bits 24 to 26 >> 16 */
#else
#define QUAD_PI_REQ  0u
#endif
#define QUAD_PI_BAND 20480    /* 1.25 codes, Q14 */
#define QUAD_PI_FAR  6144     /* 6 x mean_abs = 3.8 carrier radii, Q10: a DC further off is found from the mean */
#define QUAD_PI_TRIES 4u      /* jobs in a row without a fit after a cold seed before dcf_fit() takes the mean */
#define QUAD_PI_EMPTY 12u     /* 0.75 codes, in the 1/16 codes of g_qdc.ma */

static struct quad_pi {
    n3_mrc4_pi_t w;           /* +0x00; w.id is the word the PC reads */
    uint32_t fast_dc;         /* +0x50: the last job had fast DC words (report only) */
    uint32_t cold;            /* a cold seed waits for a job long enough */
    int32_t  slow[8];         /* smoothed DC, codes in Q14, I and Q of each chain */
#ifdef QUAD_PI_LS
    uint32_t cyc[4];          /* +0x78: DWT cycles of probe and weights, last job and most since the radio was loaded; 2 spare */
#else
    int32_t  noise[4];        /* +0x78: smoothed noise power of each chain */
#endif
#ifndef ODJI_QUAD_OLD_WEIGHTS
    uint32_t drop;            /* +0x88: QUAD_PI_DROP bits of the last job */
#endif
#ifdef QUAD_PI_LS
    n3_ls_t  ls;              /* +0x8c: covariance, channel vector, restart count */
#endif
} g_pi;

/* Fills g_pi.w.par, the CP's parameter words, for the job about to be submitted. Returns the largest mean_abs of the
 * four chains: what the shipped quad_dc_probe() puts in *out_ma. */
N3_PI_FN uint32_t quad_pi_probe(const uint32_t *src, uint32_t n_samps, uint32_t mode)
{
    uint32_t z[QUAD_PI_ROWS][N3_PI_PROBES];
    struct quad_pi *pi = &g_pi;
#if defined(__ARM_FEATURE_DSP)
    __asm__("" : "+r"(pi));                           /* one base register: short load and store forms */
#endif
    uint32_t n, pitch = 80u, spans = 10u;             /* mode 7: pairs 5 samples apart, one every 80 */
#ifndef ODJI_QUAD_OLD_WEIGHTS
    const uint32_t drop = mode & QUAD_PI_DROP;
    if (drop != pi->drop) {                           /* other antennas: as after a cold start of the stream */
        pi->drop = drop;
        pi->w.nb = 0;
#ifndef QUAD_PI_LS
        for (uint32_t c = 0u; c < 4u; c++) pi->noise[c] = 0;
#endif
        mode |= QUAD_PI_COLD;
    }
#endif
    mode |= pi->cold;
    const uint32_t fast = !(mode & QUAD_PI_SLOW);
    pi->fast_dc = fast;
    if (mode) {                                       /* a restart count (QUAD_PI_REQ) only comes with QUAD_PI_IQ */
        pitch = n_samps / 12u;
        spans = 13u;                                  /* 5 and 8 samples apart, in turn */
        n = pitch > 8u ? N3_PI_PROBES : 0u;
    } else {
        n = dcf_count(n_samps, 80u);
        if (n > N3_PI_PROBES) n = N3_PI_PROBES;
    }
    uint32_t span = DCF_SHORT;
    if (mode & QUAD_PI_X2) { pitch *= 2u; spans *= 2u; span *= 2u; }   /* output samples -> ring slots */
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
    uint32_t cold = mode & QUAD_PI_COLD;
    pi->cold = 0u;
    if (!n) { pi->cold = cold; cold = 0u; }
    uint32_t max_ma = 0u;
    for (uint32_t c = 0u; c < 4u; c++) {
        int32_t *const q = &g_qdc.dc_q10[2u * c];
#ifndef ODJI_QUAD_OLD_WEIGHTS
        if (drop & (16u << c)) {
            for (uint32_t k = n; k--;) z[c][k] = 0u;
            g_qdc.ma[c] = 0u;
            pi->w.dc[c] = 0u;
            continue;
        }
#endif
        if (cold) {
            int32_t si = 0, sq = 0;
            for (uint32_t k = n; k--;) { si += (int16_t)z[c][k]; sq += (int32_t)z[c][k] >> 16; }
            si *= 43;                                 /* / 24 probes * 1024, to 1 % */
            sq *= 43;
            const int32_t far = (int32_t)(g_qdc.ma[c] * QUAD_PI_FAR);
            if (n3_pi_abs(si - q[0]) > far || n3_pi_abs(sq - q[1]) > far) { q[0] = si; q[1] = sq; }
            g_qdc.ma[c] = 0u;
            g_qdc.idle[c] = DCF_IDLE - QUAD_PI_TRIES;
            pi->w.gain = pi->w.peak = 0;
        }
        const uint32_t d = dcf_fit(z[c], n, &q[0], &q[1], &g_qdc.ma[c], &g_qdc.idle[c]);
        if (g_qdc.ma[c] > max_ma) max_ma = g_qdc.ma[c];
#ifndef QUAD_PI_LS
        /* How noisy the chain is, whatever its level: a carrier's envelope is flat, so the difference of the two
         * probes of a pair is noise. (sum |p0 - p1|)^2 / sum p, p = power, is ~7,900 x the noise power in codes^2. */
        uint32_t m = 256u, v = 512u, last = 0u;
        for (uint32_t k = n; k--;) {
            const uint32_t p = dcf_sq(dcf_sub(z[c][k], d));
            m += p;
            if (!(k & 1u)) v += (uint32_t)n3_pi_abs((int32_t)(p - last));
            last = p;
        }
        int32_t nz = pi->noise[c];
        if (!nz) nz = 1 << 15;                        /* first job: all alike, 24 probes say little */
        const int32_t e = (int32_t)((v >> 8) * (v / (m >> 8))) - nz;
        pi->noise[c] = nz + 16 + (e >> (e > 0 ? 3 : 5));
#endif
        for (uint32_t i = 0u; i < 2u; i++) {
            const int32_t f = (i ? (int32_t)d >> 16 : (int16_t)d) * 1024;
            int32_t *const s = &pi->slow[2u * c + i];
            n3_pi_i16 *const h = (n3_pi_i16 *)&pi->w.dc[c] + i;       /* the DC in use, 1/16 code */
            *s += (f - *s) >> 4;
            if (cold || fast) *s = f;
            else if (n3_pi_abs(*s - *h * 1024) <= QUAD_PI_BAND) continue;
            *h = (int16_t)(((*s + 8192) >> 14) * 16); /* whole codes */
        }
    }
    pi->w.id = N3_PI_ID;
    n3_pi_put(pi->w.par, pi->w.dc, -16);              /* 1/16 code -> negated codes */
#ifdef QUAD_PI_LS
    if (n && (mode & QUAD_PI_IQ)) n3_mrc4_ls_update(&pi->w, &pi->ls, z, (mode & (QUAD_PI_DROP | QUAD_PI_REQ)) | cold);
#else
    if (n && (mode & QUAD_PI_IQ)) {
        int32_t nz[4];
        for (uint32_t c = 0u; c < 4u; c++) {
            const uint32_t ma = g_qdc.ma[c];
            nz[c] = ((mode & QUAD_PI_X2) && ma < QUAD_PI_EMPTY && ma * 4u < max_ma) ? 1 << 30 : pi->noise[c];
#ifndef ODJI_QUAD_OLD_WEIGHTS
            if (drop & (16u << c)) nz[c] = N3_PI_OUT;
#endif
        }
        n3_mrc4_pi_update(&pi->w, (const uint32_t (*)[N3_PI_PROBES])z, nz);
    }
#endif
    return max_ma;
}
#endif /* S2_QUAD_PI_H */
