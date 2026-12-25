/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_lat_stats.h: the capture-to-push percentiles on the renderer's shm3: line (lat_us=p50/p95) and the
 * receiver's slot stamp (n3_lat_capture_us). n3_disp_policy.h: the exp_disp_latest queue rule, alone and
 * against a FIFO VOP model. Built and run by tests/test_analog_native.py (suite lat_stats). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_lat_stats.h"
#include "n3_disp_policy.h"

/* Always evaluated (side effects inside), also under -DNDEBUG. */
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static int cmp_u32(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* Reference nearest-rank percentile with qsort and floating point. */
static uint32_t ref_pct(const uint32_t *v, uint32_t n, double pct)
{
    uint32_t *t = malloc(n * sizeof *t);
    memcpy(t, v, n * sizeof *t);
    qsort(t, n, sizeof *t, cmp_u32);
    uint32_t r = 0;
    while ((double)r < pct / 100.0 * (double)n - 1e-9) r++;   /* ceil without libm */
    if (r == 0) r = 1;
    const uint32_t out = t[r - 1];
    free(t);
    return out;
}

static void test_empty_window(void)
{
    n3_lat_stats s;
    memset(&s, 0xa5, sizeof s);
    n3_lat_reset(&s);
    uint32_t p50 = 1, p95 = 1;
    CHECK(n3_lat_report(&s, &p50, &p95) == 0u);
    CHECK(p50 == 0u && p95 == 0u && s.p99 == 0u);
}

static void test_known_percentiles(void)
{
    n3_lat_stats s;
    n3_lat_reset(&s);
    /* 1..100 ms in reverse order: p50 = 50 ms, p95 = 95 ms (nearest rank) */
    for (uint32_t i = 100; i >= 1; i--) CHECK(n3_lat_add(&s, 1000000u, 1000000u + i * 1000u));
    uint32_t p50, p95;
    CHECK(n3_lat_report(&s, &p50, &p95) == 100u);
    CHECK(p50 == 50000u && p95 == 95000u && s.p99 == 99000u);
    /* the report starts a fresh window */
    CHECK(s.n == 0u && s.total == 0u && s.bad == 0u);
    /* one sample: both percentiles are it */
    CHECK(n3_lat_add(&s, 5u, 12345u));
    CHECK(n3_lat_report(&s, &p50, &p95) == 1u && p50 == 12340u && p95 == 12340u);
}

static void test_rejects_bad_samples(void)
{
    n3_lat_stats s;
    n3_lat_reset(&s);
    CHECK(!n3_lat_add(&s, 0u, 100u));                          /* no stamp */
    CHECK(!n3_lat_add(&s, 200u, 100u));                        /* stamp after the push */
    CHECK(!n3_lat_add(&s, 1u, 2u + N3_LAT_MAX_US));            /* over a second: not a latency */
    CHECK(n3_lat_add(&s, 1u, 1u + N3_LAT_MAX_US));             /* exactly the limit is kept */
    CHECK(n3_lat_add(&s, 7u, 7u));                             /* zero latency is a sample */
    CHECK(s.bad == 3u && s.n == 2u && s.total == 2u);
    uint32_t p50, p95;
    CHECK(n3_lat_report(&s, &p50, &p95) == 2u);
    CHECK(p50 == 0u && p95 == N3_LAT_MAX_US);
}

static void test_ring_keeps_newest(void)
{
    n3_lat_stats s;
    n3_lat_reset(&s);
    /* 256 samples of 1 ms, then 256 of 30 ms: the window holds only the newest */
    for (uint32_t i = 0; i < N3_LAT_CAP; i++) n3_lat_add(&s, 10u, 10u + 1000u);
    for (uint32_t i = 0; i < N3_LAT_CAP; i++) n3_lat_add(&s, 10u, 10u + 30000u);
    CHECK(s.n == N3_LAT_CAP && s.total == 2u * N3_LAT_CAP);
    uint32_t p50, p95;
    CHECK(n3_lat_report(&s, &p50, &p95) == N3_LAT_CAP);
    CHECK(p50 == 30000u && p95 == 30000u);
}

static void test_random_against_reference(void)
{
    uint32_t seed = 12345u;
    for (int run = 0; run < 400; run++) {
        n3_lat_stats s;
        n3_lat_reset(&s);
        seed = seed * 1664525u + 1013904223u;
        const uint32_t n = 1u + (seed >> 8) % N3_LAT_CAP;
        uint32_t v[N3_LAT_CAP];
        for (uint32_t i = 0; i < n; i++) {
            seed = seed * 1664525u + 1013904223u;
            v[i] = (seed >> 4) % 60000u;   /* 0..60 ms, ties likely */
            CHECK(n3_lat_add(&s, 1000000u, 1000000u + v[i]));
        }
        uint32_t p50, p95;
        CHECK(n3_lat_report(&s, &p50, &p95) == n);
        CHECK(p50 == ref_pct(v, n, 50.0));
        CHECK(p95 == ref_pct(v, n, 95.0));
        CHECK(s.p99 == ref_pct(v, n, 99.0));
    }
}

/* A 2 s window at 59.94 fields/s, capture-to-push latency 18 ms +- 3 ms plus 38% of frames 16.7 ms later. */
static void test_typical_window(void)
{
    n3_lat_stats s;
    n3_lat_reset(&s);
    uint32_t seed = 7u;
    uint64_t cap = 5000000u;
    for (int i = 0; i < 120; i++) {
        seed = seed * 1664525u + 1013904223u;
        uint64_t d = 15000u + (seed >> 8) % 6000u + (((seed >> 20) % 100u) < 38u ? 16683u : 0u);
        CHECK(n3_lat_add(&s, cap, cap + d));
        cap += 16683u;
    }
    uint32_t p50, p95;
    CHECK(n3_lat_report(&s, &p50, &p95) == 120u);
    CHECK(p50 >= 15000u && p50 < 21000u + 16683u && p95 > 31683u && p95 < 21000u + 16683u + 1u);
    printf("typical window: lat_us=%u/%u\n", p50, p95);
}

static void test_capture_stamp(void)
{
    const uint64_t now = 10000000u;
    CHECK(n3_lat_capture_us(0u, now) == now);                                  /* unknown: commit time */
    CHECK(n3_lat_capture_us(now - 8000u, now) == now - 8000u);                 /* the arrival */
    CHECK(n3_lat_capture_us(now, now) == now);
    CHECK(n3_lat_capture_us(now + 1u, now) == now);                            /* never in the future */
    CHECK(n3_lat_capture_us(now - N3_LAT_ARRIVAL_MAX_AGE_US, now) == now);     /* too old: another field's */
    CHECK(n3_lat_capture_us(now - N3_LAT_ARRIVAL_MAX_AGE_US + 1u, now) == now - N3_LAT_ARRIVAL_MAX_AGE_US + 1u);
}

/* ---- n3_disp_policy.h ---- */

static n3_dp_cfg parse_str(int present, const char *t)
{
    return n3_dp_parse(present, t, t ? strlen(t) : 0u);
}

static void test_policy_parse(void)
{
    n3_dp_cfg c = parse_str(0, "2 2000");
    CHECK(c.cap == 0u && c.wait_us == 0u);                                   /* no file: off */
    c = parse_str(1, "");
    CHECK(c.cap == N3_DP_CAP_DEFAULT && c.wait_us == N3_DP_WAIT_DEFAULT_US);  /* touch: defaults */
    c = n3_dp_parse(1, NULL, 0u);
    CHECK(c.cap == 2u && c.wait_us == 2000u);
    c = parse_str(1, "3\n");
    CHECK(c.cap == 3u && c.wait_us == N3_DP_WAIT_DEFAULT_US);
    c = parse_str(1, "1 0");
    CHECK(c.cap == 2u && c.wait_us == 0u);                                   /* cap 1 cannot work: 2 */
    c = parse_str(1, "0");
    CHECK(c.cap == 2u);                                                      /* the file means on */
    c = parse_str(1, "9 99999999999");
    CHECK(c.cap == 3u && c.wait_us == N3_DP_WAIT_MAX_US);
    c = parse_str(1, "cap=2 wait_us=500\n");
    CHECK(c.cap == 2u && c.wait_us == 500u);
    c = parse_str(1, "# 3 100\n");
    CHECK(c.cap == 2u && c.wait_us == 2000u);                                /* comment only: defaults */
    c = n3_dp_parse(1, "3 750 junk", 4u);                                    /* length honoured */
    CHECK(c.cap == 3u && c.wait_us == 75u);
}

static void test_policy_decide(void)
{
    const n3_dp_cfg off = { 0u, 0u }, on = { 2u, 2000u }, three = { 3u, 2000u };
    /* off: always today's behaviour */
    for (int32_t d = -1; d <= 4; d++) CHECK(n3_dp_decide(off, d, 1, 99999u, 0u) == N3_DP_PUSH);
    /* room in VOP: push */
    CHECK(n3_dp_decide(on, -3, 0, 0u, 0u) == N3_DP_PUSH);
    CHECK(n3_dp_decide(on, 0, 0, 0u, 0u) == N3_DP_PUSH);
    CHECK(n3_dp_decide(on, 1, 1, 0u, 0u) == N3_DP_PUSH);
    CHECK(n3_dp_decide(three, 2, 0, 0u, 0u) == N3_DP_PUSH);
    /* one already queued behind the scan-out: a newer field replaces this one at once */
    CHECK(n3_dp_decide(on, 2, 1, 0u, 0u) == N3_DP_DROP);
    CHECK(n3_dp_decide(three, 3, 1, 0u, 0u) == N3_DP_DROP);
    /* no newer field: wait for a late recycle callback, then drop */
    CHECK(n3_dp_decide(on, 2, 0, 0u, 0u) == N3_DP_WAIT);
    CHECK(n3_dp_decide(on, 2, 0, 1999u, 0u) == N3_DP_WAIT);
    CHECK(n3_dp_decide(on, 2, 0, 2000u, 0u) == N3_DP_DROP);
    CHECK(n3_dp_decide((n3_dp_cfg){ 2u, 0u }, 2, 0, 0u, 0u) == N3_DP_DROP);
    /* never two drops in a row: worst case 30 fps */
    CHECK(n3_dp_decide(on, 2, 1, 0u, 1u) == N3_DP_PUSH);
    CHECK(n3_dp_decide(on, 3, 0, 5000u, 1u) == N3_DP_PUSH);
    CHECK(n3_dp_decide(on, 2, 0, 0u, 1u) == N3_DP_PUSH);
}

/* FIFO VOP model: one frame scans out per 60.00 Hz refresh, the next queued one replaces it at the refresh.
 * Fields commit at 59.94 Hz, pushed after a render time that jumps between 2 and 13 ms. Returns the mean
 * commit-to-scan-out start (us) and counts drops and frames shown. */
typedef struct { double mean_us; uint32_t shown, dropped, max_depth; } fifo_result;

static fifo_result fifo_run(n3_dp_cfg cfg, uint32_t seed)
{
    enum { NF = 3600 };
    const double field = 1e6 / 59.94, vsync = 1e6 / 60.0;
    double q_commit[8];       /* commit times of the frames queued in VOP (index 0 is scanning) */
    uint32_t nq = 0, consec = 0;
    fifo_result r = { 0.0, 0u, 0u, 0u };
    double sum = 0.0, next_v = 3000.0;
    for (int i = 0; i < NF; i++) {
        const double commit = 1000.0 + i * field;
        seed = seed * 1664525u + 1013904223u;
        const double render = ((seed >> 16) % 100u) < 30u ? 13000.0 : 2000.0 + (double)((seed >> 8) % 2000u);
        const double ready = commit + render;
        /* refreshes up to the push: the queue advances, the frame scanned out shows its latency */
        while (next_v <= ready) {
            if (nq > 1u) {
                for (uint32_t k = 1; k < nq; k++) q_commit[k - 1] = q_commit[k];
                nq--;
                sum += next_v - q_commit[0];
                r.shown++;
            }
            next_v += vsync;
        }
        /* the policy, as the renderer runs it: a WAIT ends at the next refresh or after wait_us */
        const double next_commit = commit + field;
        double t = ready;
        n3_dp_action act;
        for (;;) {
            const int newer = t >= next_commit;
            act = n3_dp_decide(cfg, (int32_t)nq, newer, (uint64_t)(t - ready), consec);
            if (act != N3_DP_WAIT) break;
            const double step = (next_v < ready + cfg.wait_us) ? next_v : ready + cfg.wait_us;
            if (step <= t) { t += 1.0; continue; }
            if (step == next_v) {   /* refresh during the wait: the queue advances */
                if (nq > 1u) {
                    for (uint32_t k = 1; k < nq; k++) q_commit[k - 1] = q_commit[k];
                    nq--;
                    sum += next_v - q_commit[0];
                    r.shown++;
                }
                next_v += vsync;
            }
            t = step;
        }
        if (act == N3_DP_DROP) { r.dropped++; consec++; continue; }
        consec = 0;
        CHECK(nq < 8u);
        q_commit[nq++] = commit;
        if (nq > r.max_depth) r.max_depth = nq;
    }
    r.mean_us = r.shown ? sum / r.shown : 0.0;
    return r;
}

static void test_policy_against_fifo_model(void)
{
    const fifo_result base = fifo_run((n3_dp_cfg){ 0u, 0u }, 99u);
    const fifo_result dl = fifo_run((n3_dp_cfg){ 2u, 2000u }, 99u);
    printf("fifo model: today mean=%.0f us max_depth=%u shown=%u | exp_disp_latest mean=%.0f us max_depth=%u "
           "shown=%u dropped=%u\n", base.mean_us, base.max_depth, base.shown, dl.mean_us, dl.max_depth, dl.shown,
           dl.dropped);
    CHECK(base.max_depth == 3u);                 /* today: render-time jumps stack a frame behind the queue */
    CHECK(dl.max_depth <= 3u);                   /* only a forced push after a drop may reach 3 */
    CHECK(dl.mean_us + 1000.0 < base.mean_us);   /* the bounded queue is faster on average */
    CHECK(dl.dropped > 0u && dl.dropped < 3600u / 6u);   /* this render profile is harsh: 30 % slow frames */
    CHECK(dl.shown + dl.dropped >= 3500u);
}

/* vsync_wait_us=: fields of a camera, pushed `push` us after their end (below 0: Ultra), onto an LCD of its own pace that
 * takes a surface for a VSYNC until 1.1 ms before it and gives the one it replaces back 0.2 ms after it. The figure must
 * be the mean time from the end of each field to the VSYNC that showed it. */
static void check_vsync_wait(double field_us, double refresh_us, double first_vsync, int push, double lo, double hi)
{
    enum { NF = 1200 };
    double back_before = 0, pushed_before = 0, seen_lo = 1e9, seen_hi = -1e9;
    int64_t pushed_sum = 0;
    uint64_t recyc_sum = 0, last_back = 0, window_back = 0;
    uint32_t pushed_n = 0, recyc_n = 0;
    double truth = 0, err_max = 0;
    for (int i = 1; i <= NF; i++) {
        const double end = 50000.0 + i * field_us, pushed = end + push;
        double vs = first_vsync;
        vs += (double)(int64_t)((pushed + 1100.0 - vs) / refresh_us + 1.0) * refresh_us;   /* the VSYNC that shows it */
        if (i > 1) {                                                   /* and gives the one before back */
            back_before = vs + 200.0;
            recyc_sum += (uint64_t)(back_before - pushed_before);
            recyc_n++;
            last_back = (uint64_t)back_before;
        }
        pushed_before = pushed;
        pushed_sum += push;
        pushed_n++;
        truth += vs - end;
        if (i % 120 == 0) {
            int us = -99999;
            const int ok = n3_vsync_wait(pushed_sum, pushed_n, recyc_sum, recyc_n, window_back ? last_back - window_back : 0u, &us);
            CHECK(ok == (i > 120));                                    /* the first window has no return before it */
            if (ok) {
                const double e = us - truth / 120.0;
                if (e > err_max || -e > err_max) err_max = e < 0 ? -e : e;
                if (us < seen_lo) seen_lo = us;
                if (us > seen_hi) seen_hi = us;
            }
            window_back = last_back;
            pushed_sum = 0; recyc_sum = 0; pushed_n = recyc_n = 0; truth = 0;
        }
    }
    CHECK(err_max < 160.0);                                            /* the return of a frame falls into the next window */
    CHECK(seen_lo >= lo && seen_hi <= hi);
}

static void test_vsync_wait(void)
{
    check_vsync_wait(16683.333, 16666.667, 0, 4400, 5500, 22200);     /* Off: drifts through the whole refresh */
    check_vsync_wait(16683.333, 16683.333, 50000 + 3900 - 3 * 16683.333, 1100, 3700, 4100);    /* Standard, locked */
    check_vsync_wait(16683.333, 16683.333, 50000 + 900 - 3 * 16683.333, -3900, 700, 1100);     /* Ultra */
    check_vsync_wait(16683.333, 16683.333, 50000 - 400 - 3 * 16683.333, -4900, -600, -200);    /* the VSYNC before the end */
    check_vsync_wait(20000.0, 16666.667, 0, 4400, 5500, 22200);       /* PAL at 60 Hz: every fifth refresh repeats a field */
    int us = 7;
    CHECK(!n3_vsync_wait(0, 0u, 0u, 0u, 0u, &us) && us == 7);
    CHECK(!n3_vsync_wait(4400 * 40, 40u, 3000000u, 120u, 2000000u, &us) && us == 7);   /* a clip was shown as well */
    CHECK(!n3_vsync_wait(4400 * 120, 120u, 0u, 0u, 2000000u, &us) && us == 7);          /* nothing came back */
}

/* missed= and the rule that gives 60 Hz back (n3_miss, n3_give_up), fed as the renderer does: a camera of 59.94 Hz, an LCD
 * at 60 Hz or in step with it, VSYNC stamps that come late while the renderer draws, and a report every 2 s. */
typedef struct {
    int in_step, menu;
    double phase;                 /* in step: from the usual push to its VSYNC */
    double usual, jitter;         /* us from the end of a field to its push, and what is added evenly */
    double late_share, late_us;   /* so many fields come so much later: a weak signal */
    double stamps_late_us;        /* every third VSYNC stamp is late by up to this */
    int stall_at;                 /* this field comes 60 ms late, and those behind it wait for it */
    double creep;                 /* us the phase shrinks every second: the camera drifts */
    uint32_t drops;               /* rt_drops in every report */
} miss_case;
typedef struct { uint32_t missed, fields; int reports, gave_up; n3_verdict why; } miss_out;
static uint32_t miss_seed = 77u;
static double miss_rand(void) { miss_seed = miss_seed * 1664525u + 1013904223u; return (double)(miss_seed >> 8) / 16777216.0; }

/* One stretch of `seconds`; m and g go on from the stretch before. gave_up: the report that did, 0: none. */
static miss_out miss_run(n3_miss *m, n3_give_up *g, miss_case c, double seconds)
{
    static double clock = 1e6;
    const double field = 16683.333, refresh = c.in_step ? 16683.333 : 16666.667, start = clock;
    double vs = start + c.usual + c.phase + (c.in_step ? 0.0 : 5000.0), free_at = 0, report = start + 2e6;
    miss_out o = { 0, 0, 0, 0, N3_KEEP };
    if (m->period != refresh) n3_miss_restart(m, refresh);
    const int n = (int)(seconds * 1e6 / field);
    for (int i = 0; i < n; i++) {
        const double end = start + i * field;
        double push = end + c.usual + c.jitter * miss_rand();
        if (miss_rand() < c.late_share) push += c.late_us;
        if (i == c.stall_at && i) push = end + 60000.0;
        if (push < free_at + 500.0) push = free_at + 500.0;
        free_at = push;
        for (; vs - c.creep * i * field * 1e-6 <= push; vs += refresh) {
            const double seen = vs - c.creep * i * field * 1e-6 + (miss_rand() < 0.33 ? c.stamps_late_us * miss_rand() : 20.0 * miss_rand());
            n3_miss_vsync(m, (uint64_t)(seen < push ? seen : push));
        }
        n3_miss_push(m, (uint64_t)push, (uint64_t)end, !c.menu);
        if (push >= report) {
            report += 2e6;
            o.reports++;
            o.missed += m->missed;
            o.fields += m->fields;
            const n3_verdict v = n3_give_up_report(g, m, c.in_step, c.drops);
            if (v != N3_KEEP && !o.gave_up) { o.gave_up = o.reports; o.why = v; }
        }
    }
    clock = start + n * field;
    return o;
}

static void test_missed_refreshes(void)
{
    const miss_case steady = { .usual = 3300, .jitter = 100, .phase = 3300, .stamps_late_us = 0 };
    const miss_case locked = { .in_step = 1, .usual = 3300, .jitter = 900, .phase = 3300, .stamps_late_us = 3000 };
    const miss_case weak = { .usual = 3300, .jitter = 900, .phase = 3300, .late_share = 0.10, .late_us = 3600, .stamps_late_us = 3000 };
    n3_miss m = { 0 };
    n3_give_up g = { 0 };

    /* 60 Hz, 2 min: a picture stays twice as long seven times, and only the 0.1 ms of spread around that moment counts */
    miss_out o = miss_run(&m, &g, steady, 120);
    printf("missed: 60 Hz, good signal %u of %u", o.missed, o.fields);
    CHECK(o.fields > 6900u && o.missed <= 60u && !o.gave_up);

    /* the same LCD and a weak signal: a push that is late by a fifth of a refresh misses in a fifth of the cases */
    o = miss_run(&m, &g, weak, 240);
    /* 112: the even spread above its median. Of two late ones in a row the second repeats nothing, so it is somewhat less. */
    const double expect = (0.10 * 3600 + 112) / 16667.0, got = (double)o.missed / o.fields;
    printf(", weak %u of %u (%.4f, expected %.4f)", o.missed, o.fields, got, expect);
    CHECK(got > 0.7 * expect && got < 1.1 * expect && !o.gave_up);

    /* in step: the spread of a good signal never reaches the end of the phase, whatever the stamps do */
    memset(&m, 0, sizeof m); memset(&g, 0, sizeof g);
    o = miss_run(&m, &g, locked, 120);
    printf(", in step %u of %u", o.missed, o.fields);
    CHECK(o.fields > 6900u && o.missed == 0u && !o.gave_up);

    /* a stall of 60 ms: the refreshes that passed, once, not for every field that waited */
    miss_case stall = locked;
    stall.stall_at = 600;
    o = miss_run(&m, &g, stall, 20);
    printf(", stall %u\n", o.missed);
    CHECK(o.missed >= 3u && o.missed <= 4u && !o.gave_up);

    /* the usual push itself comes at the last moment: every repeated picture counts, although no push is later than usual */
    miss_case edge_of_lock = { .in_step = 1, .usual = 3300, .jitter = 1200, .phase = 1600, .stamps_late_us = 0 };
    memset(&m, 0, sizeof m); memset(&g, 0, sizeof g);
    o = miss_run(&m, &g, edge_of_lock, 60);
    printf("missed: at the end of a lock %u of %u\n", o.missed, o.fields);
    CHECK(o.missed > o.fields / 5u && o.missed < o.fields * 3u / 10u && o.why == N3_GIVE_UP_MISSED);

    /* a push needs 1.25 ms before its VSYNC, and one in ten here has 1.0 */
    miss_case latch = { .in_step = 1, .usual = 3300, .jitter = 100, .phase = 3300, .late_share = 0.1, .late_us = 2250 };
    memset(&m, 0, sizeof m); memset(&g, 0, sizeof g);
    o = miss_run(&m, &g, latch, 60);
    CHECK(o.missed > o.fields / 20u && o.missed < o.fields / 8u);
    latch.late_us = 1750;
    m.fields = m.missed = 0u;
    CHECK(miss_run(&m, &g, latch, 60).missed == 0u);

    /* the latest stamp of a report is known */
    memset(&m, 0, sizeof m);
    (void)miss_run(&m, &g, locked, 20);
    CHECK(m.stamp_us > 2500u && m.stamp_us < 3100u);

    /* the menu is open: nothing is judged */
    miss_case menu = weak;
    menu.menu = 1;
    m.fields = m.missed = 0u;
    o = miss_run(&m, &g, menu, 20);
    CHECK(o.fields == 0u && o.missed == 0u);

    /* the VSYNCs move by 3 ms and nobody says so: the grid finds them again */
    memset(&m, 0, sizeof m);
    (void)miss_run(&m, &g, locked, 10);
    miss_case moved = locked;
    moved.phase = 6300;
    (void)miss_run(&m, &g, moved, 6);
    miss_case edge = moved;
    edge.late_share = 0.05; edge.late_us = 3800;                  /* they reach a VSYNC 6.3 ms after the push, not one 3.3 ms after */
    m.fields = m.missed = 0u;
    CHECK(miss_run(&m, &g, edge, 20).missed == 0u);

    /* no VSYNC stamps at all, or a field without an end */
    n3_miss none = { .period = 16683.333 };
    for (int i = 1; i < 200; i++) n3_miss_push(&none, 1000000u + (uint64_t)i * 16683u, 996000u + (uint64_t)i * 16683u, 1);
    CHECK(none.fields == 0u && none.missed == 0u);
    n3_miss_push(&m, 5u, 0u, 1);
    CHECK(m.shown == -1);
}

static void test_give_up(void)
{
    miss_case locked = { .in_step = 1, .usual = 3300, .jitter = 900, .phase = 3300, .stamps_late_us = 3000 };
    miss_case at60 = locked;
    at60.in_step = 0;
    n3_miss m = { 0 };
    n3_give_up g = { 0 };

    /* The weak signal of the logs: one window in five has 6 % of its pushes 2.5 ms late or more. Kept. */
    (void)miss_run(&m, &g, at60, 20);
    int gave = 0;
    for (int i = 0; i < 60; i++) {
        miss_case c = locked;
        if (i % 5 == 0) { c.late_share = 0.08; c.late_us = 3000; }
        gave += miss_run(&m, &g, c, 4).gave_up != 0;
    }
    CHECK(!gave);

    /* 8 s in which every fourth push misses are no reason, 10 s are */
    miss_case bad = locked;
    bad.late_share = 0.25; bad.late_us = 4000;
    miss_out o = miss_run(&m, &g, bad, 8.5);
    CHECK(o.missed > 60u && !o.gave_up);
    (void)miss_run(&m, &g, locked, 6);
    o = miss_run(&m, &g, bad, 30);
    printf("give up: %u of %u missed, in report %d\n", o.missed, o.fields, o.gave_up);
    CHECK(o.gave_up >= 5 && o.gave_up <= 6 && o.why == N3_GIVE_UP_MISSED);

    /* the same signal at 60 Hz: nothing to give back */
    memset(&g, 0, sizeof g);
    bad.in_step = 0;
    CHECK(!miss_run(&m, &g, bad, 60).gave_up);

    /* 7 in 100 are too few to give up, in every report */
    memset(&m, 0, sizeof m); memset(&g, 0, sizeof g);
    miss_case few = locked;
    few.late_share = 0.08; few.late_us = 4000;
    o = miss_run(&m, &g, few, 200);
    CHECK(o.missed * 100u > o.fields * 6u && o.missed * 100u < o.fields * 9u && !o.gave_up);

    /* a signal that missed as much at 60 Hz before, for whatever reason, is no better there */
    memset(&m, 0, sizeof m); memset(&g, 0, sizeof g);
    bad.in_step = 1;
    g.free_reports = 10u; g.free_fields = 1200u; g.free_missed = 200u;
    o = miss_run(&m, &g, bad, 60);
    CHECK(o.missed * 10u > o.fields && !o.gave_up);

    /* so late that 60 Hz would miss them as well: whole refreshes */
    memset(&g, 0, sizeof g);
    bad.in_step = 1; bad.late_us = 16000;
    o = miss_run(&m, &g, bad, 60);
    CHECK(o.missed > 600u && !o.gave_up);

    /* the camera drifts until the pushes come at the last moment */
    memset(&g, 0, sizeof g);
    miss_case creep = locked;
    creep.creep = 40;
    o = miss_run(&m, &g, creep, 120);
    CHECK(o.gave_up >= 15 && o.why == N3_GIVE_UP_MISSED);

    /* the decode thread runs out of its share in every report: only when it did not at 60 Hz */
    miss_case drop = locked;
    drop.drops = 1;
    memset(&g, 0, sizeof g);
    CHECK(!miss_run(&m, &g, drop, 40).gave_up);                     /* nothing seen at 60 Hz: no verdict */
    (void)miss_run(&m, &g, at60, 14);
    o = miss_run(&m, &g, drop, 40);
    CHECK(o.gave_up == 5 && o.why == N3_GIVE_UP_DROPS);
    memset(&g, 0, sizeof g);
    at60.drops = 1;
    (void)miss_run(&m, &g, at60, 14);
    CHECK(!miss_run(&m, &g, drop, 40).gave_up);
}

/* A field pushed before its end: each refresh without a new one counts, and the usual time stays. */
static void test_early_pushes(void)
{
    n3_miss m;
    memset(&m, 0, sizeof m);
    n3_miss_restart(&m, 16683.0);
    m.usual = 4000;
    uint64_t v = 1000000;
    for (int i = 0; i < 60; i++, v += 16683) {
        n3_miss_vsync(&m, v);
        n3_miss_early(&m, v + 12000, v + 16683 + 7400);
    }
    CHECK(m.missed == 0 && m.fields >= 28 && m.usual == 4000 && !m.pushes);
    /* one comes a whole refresh later: complete, with the next one early again and taking its place */
    n3_miss_vsync(&m, v);
    n3_miss_early(&m, v + 16000, v + 16683 + 7400);
    CHECK(m.missed == 1);
    v += 16683;
    n3_miss_vsync(&m, v);
    n3_miss_early(&m, v + 12000, v + 16683 + 7400);
    CHECK(m.missed == 1 && m.usual == 4000);
}

int main(void)
{
    test_early_pushes();
    test_missed_refreshes();
    test_give_up();
    test_vsync_wait();
    test_empty_window();
    test_known_percentiles();
    test_rejects_bad_samples();
    test_ring_keeps_newest();
    test_random_against_reference();
    test_typical_window();
    test_capture_stamp();
    test_policy_parse();
    test_policy_decide();
    test_policy_against_fifo_model();
    printf("test_n3_lat_stats: all passed\n");
    return 0;
}
