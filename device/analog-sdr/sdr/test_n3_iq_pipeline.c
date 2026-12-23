/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host unit test and SNR benchmark for n3_mrc4_iq.h + n3_iq_demod.h. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include "n3_mrc4_iq.h"
#include "n3_iq_demod.h"

static uint32_t g_rng = 0x12345678u;
static double randu(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return (double)(g_rng & 0xffffffu) / 16777216.0;
}
static double randn(void)
{
    double u1 = randu();
    if (u1 < 1e-7) u1 = 1e-7;
    double u2 = randu();
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}
static int8_t clip8(double v)
{
    long x = lrint(v);
    if (x > 127)  return 127;
    if (x < -128) return -128;
    return (int8_t)x;
}

static void gen_iq8x4(uint32_t *ring, uint32_t n_slots, const double amps[4],
                      const double phases[4], const int dc_i[4], const int dc_q[4],
                      double noise_sd, double f_norm, double fm_dev)
{
    double ph = 0.0;
    for (uint32_t k = 0; k < n_slots; k++) {
        double inst = f_norm + fm_dev * sin(2.0 * 3.141592653589793 * k / 192.0);
        ph += 2.0 * 3.141592653589793 * inst;
        uint8_t b[8];
        for (int c = 0; c < 4; c++) {
            double vi = amps[c] * cos(ph + phases[c]) + noise_sd * randn() + dc_i[c];
            double vq = amps[c] * sin(ph + phases[c]) + noise_sd * randn() + dc_q[c];
            b[2 * c]     = (uint8_t)clip8(vi);
            b[2 * c + 1] = (uint8_t)clip8(vq);
        }
        ring[2 * k + 0] = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
        ring[2 * k + 1] = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
    }
}

static int diff_quad_demod(const uint32_t *ring, const int dc_i[4], const int dc_q[4],
                           const int8_t *lut64, int8_t *out, uint32_t n)
{
    int32_t pi[4] = {1, 1, 1, 1}, pq[4] = {0, 0, 0, 0};
    int8_t pang = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t w0 = ring[2 * k], w1 = ring[2 * k + 1];
        int32_t ci[4] = { (int8_t)w0 - dc_i[0], (int8_t)(w0 >> 16) - dc_i[1],
                          (int8_t)w1 - dc_i[2], (int8_t)(w1 >> 16) - dc_i[3] };
        int32_t cq[4] = { (int8_t)(w0 >> 8) - dc_q[0], (int8_t)(w0 >> 24) - dc_q[1],
                          (int8_t)(w1 >> 8) - dc_q[2], (int8_t)(w1 >> 24) - dc_q[3] };
        int32_t re = 0, im = 0;
        for (int c = 0; c < 4; c++) {
            re += ci[c] * pi[c] + cq[c] * pq[c];
            im += cq[c] * pi[c] - ci[c] * pq[c];
            pi[c] = ci[c];
            pq[c] = cq[c];
        }
        out[k] = n3_iq_lut_step(lut64, re, im, 0u, &pang);
    }
    return 0;
}

int main(void)
{
    int fail = 0;
    enum { N = 4096 };
    static uint32_t ring[4 * N];   /* 8 B a slot, 2 N slots for 30M */
    static int8_t iq[2 * N], fm_a[N], fm_b[N], fm_d[N];

    n3_mrc4_state_t mrc;
    n3_iq_demod_t dem, dem_s;
    n3_iq_demod_init(&dem);
    n3_iq_demod_init(&dem_s);

    /* 1. Coherent phase alignment across 4 arbitrary phases + large RX1 DC offset */
    const double amps[4]   = { 55.0, 45.0, 60.0, 50.0 };
    const double phases[4] = { 0.0, 1.27, -2.48, 2.81 };
    const int dc_i[4]      = { -3, 2, 2, -1 };
    const int dc_q[4]      = { 3, -55, 4, -4 };
    const uint32_t dc_w[4] = {
        n3_mrc4_pack16(-dc_i[0], -dc_i[1]), n3_mrc4_pack16(-dc_q[0], -dc_q[1]),
        n3_mrc4_pack16(-dc_i[2], -dc_i[3]), n3_mrc4_pack16(-dc_q[2], -dc_q[3])
    };
    const double f_tone = 0.125; /* +1.92 MHz -> expected FM code = 0.125 * 256 = +32 */
    gen_iq8x4(ring, N, amps, phases, dc_i, dc_q, 1.5, f_tone, 0.0);

    n3_mrc4_reset(&mrc);
    n3_mrc4_update_weights(&mrc, ring, N, dc_w, 1);
    n3_mrc4_combine_15m_ref(&mrc, ring, iq, N, dc_w);
    n3_iq_demod_reset(&dem);
    n3_iq_demod_block(&dem, iq, fm_a, N);

    double mean_err = 0.0;
    for (uint32_t k = 64; k < N - 16; k++) mean_err += fabs((double)fm_a[k] - 32.0);
    mean_err /= (double)(N - 80);
    printf("15M steady tone mean_err=%.2f (expect < 2.0)\n", mean_err);
    if (!(mean_err < 2.0)) { fprintf(stderr, "FAIL: 15M tone error %.2f\n", mean_err); fail++; }

    /* 2. Exact continuity across arbitrary chunk splits (FIR + discriminator state) */
    dem.use_click = 0; dem_s.use_click = 0;
    n3_iq_demod_reset(&dem);
    n3_iq_demod_block(&dem, iq, fm_a, N);
    n3_iq_demod_reset(&dem_s);
    uint32_t splits[] = { 391, 1024, 513, N - 391 - 1024 - 513 };
    uint32_t off = 0;
    for (int s = 0; s < 4; s++) {
        n3_iq_demod_block(&dem_s, iq + 2u * off, fm_b + off, splits[s]);
        off += splits[s];
    }
    int diff_cnt = 0;
    for (uint32_t k = 0; k < N; k++) if (fm_a[k] != fm_b[k]) diff_cnt++;
    printf("Chunk split continuity mismatches=%d (expect 0)\n", diff_cnt);
    if (diff_cnt != 0) { fprintf(stderr, "FAIL: chunk split mismatch %d\n", diff_cnt); fail++; }
    dem.use_click = 1; dem_s.use_click = 1;

    /* 3. 20 MHz (30.72 -> 15.36 MSPS pair-averaged) steady tone */
    gen_iq8x4(ring, N * 2u, amps, phases, dc_i, dc_q, 1.5, f_tone / 2.0, 0.0);
    n3_mrc4_reset(&mrc);
    n3_mrc4_update_weights(&mrc, ring, N * 2u, dc_w, 1);
    n3_mrc4_combine_30m_ref(&mrc, ring, iq, N, dc_w);
    n3_iq_demod_reset(&dem);
    n3_iq_demod_block(&dem, iq, fm_a, N);
    double err30 = 0.0;
    for (uint32_t k = 64; k < N - 16; k++) err30 += fabs((double)fm_a[k] - 32.0);
    err30 /= (double)(N - 80);
    printf("30M pair-avg steady tone mean_err=%.2f (expect < 2.0)\n", err30);
    if (!(err30 < 2.0)) { fprintf(stderr, "FAIL: 30M tone error %.2f\n", err30); fail++; }

    /* 4. Weak-signal FM threshold benchmark (6 dB per-branch CNR, FM video modulation):
     *    Compare coherent 4-ant MRC + 6 MHz IF LPF + click blank vs differential 4-ant MRC (no LPF). */
    const double weak_amps[4] = { 30.0, 22.0, 32.0, 25.0 };
    const double noise_sd = 15.0; /* ~3-6 dB per branch */
    gen_iq8x4(ring, N, weak_amps, phases, dc_i, dc_q, noise_sd, 0.05, 0.14);

    /* Ground truth (clean) */
    double mse_coh = 0.0, mse_diff = 0.0;
    int clk_coh = 0, clk_diff = 0;
    n3_mrc4_reset(&mrc);
    n3_mrc4_update_weights(&mrc, ring, N, dc_w, 1);
    n3_mrc4_combine_15m_ref(&mrc, ring, iq, N, dc_w);
    n3_iq_demod_reset(&dem);
    n3_iq_demod_block(&dem, iq, fm_a, N);
    diff_quad_demod(ring, dc_i, dc_q, dem.lut64, fm_d, N);

    for (uint32_t k = 64; k < N - 16; k++) {
        /* 9-tap symmetric FIR has 4-sample group delay */
        double truth_c = (0.05 + 0.14 * sin(2.0 * 3.141592653589793 * (k - 4.0) / 192.0)) * 256.0;
        double truth_d = (0.05 + 0.14 * sin(2.0 * 3.141592653589793 * (double)k / 192.0)) * 256.0;
        double ec = (double)fm_a[k] - truth_c;
        double ed = (double)fm_d[k] - truth_d;
        mse_coh  += ec * ec;
        mse_diff += ed * ed;
        if (fabs(ec) > 40.0) clk_coh++;
        if (fabs(ed) > 40.0) clk_diff++;
    }
    double snr_gain_db = 10.0 * log10(mse_diff / (mse_coh > 1e-6 ? mse_coh : 1e-6));
    printf("Weak-signal FM (4-ant, noise_sd=15): diff_mse=%.1f (clicks=%d) vs coh_lpf_mse=%.1f (clicks=%d) -> gain=%+.2f dB\n",
           mse_diff / (N - 80), clk_diff, mse_coh / (N - 80), clk_coh, snr_gain_db);
    if (!(snr_gain_db > 4.0)) { fprintf(stderr, "FAIL: expected >4.0 dB gain, got %.2f\n", snr_gain_db); fail++; }
    if (!(clk_coh * 10 <= clk_diff)) {
        fprintf(stderr, "FAIL: expected >= 10x fewer clicks, got %d vs %d\n", clk_coh, clk_diff); fail++;
    }

    /* 5. Output digest over every path of n3_iq_demod_block (LPF on/off x click on/off, odd splits for the
     *    scalar tails and tile edges, weak signal and full-scale random I/Q). tests/test_iq_mrc.py builds this
     *    file twice, plain (scalar path) and with -DN3_IQ_NEON -include test_neon_emul.h (NEON path), and
     *    requires the same digest: the two paths must compute the same bytes. */
    {
        static int8_t raw[2 * N];
        for (uint32_t k = 0; k < 2u * N; k++) raw[k] = (int8_t)(int32_t)((randu() * 256.0) - 128.0);
        raw[0] = 127; raw[1] = -128; raw[2] = -128; raw[3] = -128; /* extremes through the FIR */
        const int8_t *srcs[2] = { iq, raw };
        const uint32_t sp[] = { 391, 1024, 7, 513, 1, 255, 257, N - 391 - 1024 - 7 - 513 - 1 - 255 - 257 };
        uint32_t h = 2166136261u;
        for (int s = 0; s < 2; s++) {
            for (int cfg = 0; cfg < 4; cfg++) {
                dem.use_lpf = (uint8_t)(cfg & 1); dem.use_click = (uint8_t)(cfg >> 1);
                n3_iq_demod_reset(&dem);
                uint32_t o = 0;
                for (uint32_t q = 0; q < sizeof sp / sizeof sp[0]; q++) {
                    n3_iq_demod_block(&dem, srcs[s] + 2u * o, fm_b + o, sp[q]);
                    o += sp[q];
                }
                for (uint32_t k = 0; k < N; k++) { h ^= (uint8_t)fm_b[k]; h *= 16777619u; }
                const uint32_t tail[4] = { dem.ma_iq, (uint32_t)dem.prev_i, (uint32_t)dem.prev_q, (uint8_t)dem.prev_ang };
                for (int t = 0; t < 4; t++) { h ^= tail[t]; h *= 16777619u; }
            }
        }
        dem.use_lpf = 1; dem.use_click = 1;
        printf("digest=%08x\n", h);
    }

    /* 5b. Step 5 kernel (n3_iq_lut_hold) against the serial per-sample reference (n3_iq_lut_step's hold rule):
     *     tiles without a blanked sample (the dependency-free fast path, also forced onto the serial loop by
     *     passing the blank bit), tiles with blanks at the start, the end and in runs, every length 0 .. 256. */
    {
        uint16_t ix[N3_IQ_TILE] = {0};
        int8_t got[N3_IQ_TILE], ref[N3_IQ_TILE], slow[N3_IQ_TILE];
        int bad = 0, fast_tiles = 0, slow_tiles = 0;
        for (uint32_t t = 0; t < 2000u; t++) {
            const uint32_t len = t % (N3_IQ_TILE + 1u);
            const uint32_t blank_mode = (t / 257u) % 4u;   /* 0: none, 1: sparse, 2: runs, 3: first and last */
            uint32_t any = 0u;
            for (uint32_t j = 0; j < len; j++) {
                uint32_t x = (uint32_t)(randu() * 4096.0) & 4095u;
                if ((blank_mode == 1u && randu() < 0.05) || (blank_mode == 2u && (j / 9u) % 3u == 1u) ||
                    (blank_mode == 3u && (j == 0u || j + 1u == len)))
                    x |= N3_IQ_BLANK;
                ix[j] = (uint16_t)x;
                any |= x;
            }
            const int8_t p0 = (int8_t)(int32_t)(randu() * 256.0 - 128.0);
            int8_t pr = p0;
            for (uint32_t j = 0; j < len; j++) {
                const uint32_t x = ix[j];
                if (!(x & N3_IQ_BLANK)) pr = dem.lut64[x];
                ref[j] = pr;
            }
            const int8_t pg = n3_iq_lut_hold(dem.lut64, ix, len, any, p0, got);
            const int8_t ps = n3_iq_lut_hold(dem.lut64, ix, len, N3_IQ_BLANK, p0, slow);
            if (any & N3_IQ_BLANK) slow_tiles++; else fast_tiles++;
            if (pg != pr || ps != pr) bad++;
            for (uint32_t j = 0; j < len; j++) bad += (got[j] != ref[j]) + (slow[j] != ref[j]);
        }
        printf("LUT hold kernel: %d mismatches over %d fast and %d blanked tiles (expect 0)\n", bad, fast_tiles, slow_tiles);
        if (bad != 0 || fast_tiles < 400 || slow_tiles < 400) { fprintf(stderr, "FAIL: LUT hold kernel\n"); fail++; }
    }

    /* 6. Weight phase stability over 400 updates (~213 ms) of a weak, near-equal-power 4-chain signal:
     *    a weight phase step on one update is a carrier phase step on one sample (an FM spike), and a
     *    reference switch re-seeds every weight. Then chain 1 turns by 90 deg and must be tracked again. */
    {
        const double eq_amps[4] = { 30.0, 30.0, 30.0, 30.0 };   /* equal power: worst case for chatter */
        double ph6[4] = { 0.0, 1.27, -2.48, 2.81 };
        n3_mrc4_reset(&mrc);
        double max_step = 0.0, prev[4] = { 0 };
        int ref_switches = 0;
        uint32_t ref0 = 0;
        for (int u = 0; u < 400; u++) {
            gen_iq8x4(ring, N, eq_amps, ph6, dc_i, dc_q, 15.0, 0.05, 0.14);
            n3_mrc4_update_weights(&mrc, ring, N, dc_w, u == 0);
            if (u == 0) ref0 = mrc.ref;
            else if (mrc.ref != ref0) { ref_switches++; ref0 = mrc.ref; }
            for (uint32_t c = 0; c < 4u; c++) {
                const double wr = (int16_t)(mrc.wr[c >> 1] >> ((c & 1u) * 16u));
                const double wi = (int16_t)(mrc.wi[c >> 1] >> ((c & 1u) * 16u));
                const double a = atan2(wi, wr);
                if (u >= 32) {   /* after the initial settling period */
                    double d = fabs(a - prev[c]);
                    if (d > 3.141592653589793) d = 2.0 * 3.141592653589793 - d;
                    if (d > max_step) max_step = d;
                }
                prev[c] = a;
            }
        }
        max_step *= 180.0 / 3.141592653589793;
        printf("MRC weight phase: max step %.2f deg per update, %d ref switches (expect < 3 deg, 0)\n",
               max_step, ref_switches);
        if (!(max_step < 3.0)) { fprintf(stderr, "FAIL: weight phase step %.2f deg\n", max_step); fail++; }
        if (ref_switches != 0) { fprintf(stderr, "FAIL: %d reference switches\n", ref_switches); fail++; }

        /* Head turn: chain 1 rotates by 90 deg; after 150 updates (80 ms) its weight follows. */
        ph6[1] += 1.5707963267948966;
        for (int u = 0; u < 150; u++) {
            gen_iq8x4(ring, N, eq_amps, ph6, dc_i, dc_q, 15.0, 0.05, 0.14);
            n3_mrc4_update_weights(&mrc, ring, N, dc_w, 0);
        }
        const double wr1 = (int16_t)(mrc.wr[0] >> 16), wi1 = (int16_t)(mrc.wi[0] >> 16);
        double err = atan2(wi1, wr1) - (ph6[mrc.ref] - ph6[1]);
        while (err > 3.141592653589793)  err -= 2.0 * 3.141592653589793;
        while (err < -3.141592653589793) err += 2.0 * 3.141592653589793;
        err = fabs(err) * 180.0 / 3.141592653589793;
        printf("MRC tracks a 90 deg turn of chain 1: weight phase error %.2f deg after 80 ms (expect < 10)\n", err);
        if (!(err < 10.0)) { fprintf(stderr, "FAIL: weight phase error %.2f deg after a turn\n", err); fail++; }
    }

    /* A strong path and a weak copy, equal receiver noise floors. In the
     * noise-free limit the amplitude ratio should survive normalization. */
    {
        const uint32_t zero[4] = {0};
        n3_mrc4_reset(&mrc);
        for (int k = 0; k < 24; k++) {
            ring[2*k] = 80u | (10u << 16);
            ring[2*k+1] = 0;
        }
        n3_mrc4_update_weights(&mrc, ring, 24, zero, 1);
        int strong = (int16_t)mrc.wr[0], weak = (int16_t)(mrc.wr[0] >> 16);
        printf("8:1 paths, Q8 weights %d and %d\n", strong, weak);
        if (weak <= 0 || strong < 7 * weak || strong > 9 * weak) fail++;

        /* Two challengers clear the original reference's 3 dB margin.
         * The strongest one must win regardless of scan order. */
        for (int k = 0; k < 24; k++) {
            ring[2*k] = 10u;
            ring[2*k+1] = 0;
        }
        n3_mrc4_update_weights(&mrc, ring, 24, zero, 1);
        for (int k = 0; k < 24; k++) {
            ring[2*k] = 10u | (64u << 16);
            ring[2*k+1] = 72u;
        }
        n3_mrc4_update_weights(&mrc, ring, 24, zero, 0);
        printf("Handoff to chain %u (expect 2)\n", mrc.ref);
        if (mrc.ref != 2) fail++;

        /* A loud, noise-only input vs three copies of the same FM signal.
         * Each Gaussian component has SD 40, giving the bad input twice
         * the total power of a 40-code carrier. */
        const double good[4] = { 0, 40, 40, 40 };
        const int no_dc[4] = {0};
        int noisy_refs = 0;
        for (int u = 0; u < 200; u++) {
            gen_iq8x4(ring, 24, good, phases, no_dc, no_dc, 4.0, 0.05, 0.14);
            for (int k = 0; k < 24; k++) {
                const uint8_t ni = (uint8_t)clip8(40.0 * randn());
                const uint8_t nq = (uint8_t)clip8(40.0 * randn());
                ring[2*k] = (ring[2*k] & 0xffff0000u) | ni | ((uint32_t)nq << 8);
            }
            n3_mrc4_update_weights(&mrc, ring, 24, zero, u == 0);
            if (u >= 50 && mrc.ref == 0) noisy_refs++;
        }
        printf("Noise-only reference after settling: %d/150\n", noisy_refs);
        if (noisy_refs) fail++;

        /* Rotate one coherent path by 90 degrees. Check the recovered
         * weight after 12 updates (~6.4 ms with full 2048-sample jobs). */
        for (int k = 0; k < 24; k++) {
            ring[2*k] = 60u | (40u << 16);
            ring[2*k+1] = 0;
        }
        n3_mrc4_update_weights(&mrc, ring, 24, zero, 1);
        for (int k = 0; k < 24; k++) ring[2*k] = 60u | (40u << 24);
        for (int u = 0; u < 12; u++) n3_mrc4_update_weights(&mrc, ring, 24, zero, 0);
        double lag = atan2((int16_t)(mrc.wr[0] >> 16), -(int16_t)(mrc.wi[0] >> 16));
        printf("Clean 90 deg turn, residual after 12 updates: %.2f deg\n", lag * 57.295779513);
        if (mrc.ref != 0 || (int16_t)(mrc.wi[0] >> 16) >= 0 || fabs(lag) > 0.1) fail++;

        /* Identical FM and receiver noise, first static and then with
         * opposing phase ramps (~30 Hz at 533 us/update). Compare FM error
         * after the real Q8 combiner, IF filter, discriminator and blanker. */
        const double moving_amps[4] = { 45, 40, 40, 40 };
        const uint32_t seed = g_rng;
        double mse[2] = {0};
        for (int moving = 0; moving <= 1; moving++) {
            g_rng = seed;
            n3_iq_demod_reset(&dem);
            n3_mrc4_reset(&mrc);
            for (int u = 0; u < 160; u++) {
                const double drift = moving * u * 0.1;
                const double ph[4] = {0, 1.27 + drift, -2.48 - drift, 2.81 + drift};
                gen_iq8x4(ring, 2048, moving_amps, ph, no_dc, no_dc, 8, 0.05, 0.14);
                n3_mrc4_update_weights(&mrc, ring, 2048, zero, u == 0);
                n3_mrc4_combine_15m_ref(&mrc, ring, iq, 2048, zero);
                n3_iq_demod_block(&dem, iq, fm_a, 2048);
                if (u < 32) continue;
                /* The synthetic oscillator starts over on each block. */
                for (int k = 16; k < 2048; k++) {
                    double truth = (0.05 + 0.14 * sin(6.283185307179586 * (k - 4) / 192)) * 256;
                    double error = fm_a[k] - truth;
                    mse[moving] += error * error;
                }
            }
            mse[moving] /= (160 - 32) * (2048 - 16);
        }
        printf("Static / rotating FM mean squared error: %.2f / %.2f\n", mse[0], mse[1]);
        if (mse[0] > 17.0 || mse[1] > 1.25 * mse[0]) fail++;

        /* Extreme DC and samples bound the Q8 multiply. */
        const uint32_t max_dc[4] = {0xff00ff00u, 0xff00ff00u, 0xff00ff00u, 0xff00ff00u};
        for (int k = 0; k < 48; k++) ring[k] = 0x80808080u;
        n3_mrc4_update_weights(&mrc, ring, 24, max_dc, 1);
        for (int i = 0; i < 2; i++)
            if (mrc.wr[i] != 0x00400040u || mrc.wi[i]) fail++;
    }

    if (fail) { printf("FAILED (%d)\n", fail); return 1; }
    printf("ALL PASS\n");
    return 0;
}
