/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_lat_stats.h - capture-to-push latency percentiles for the renderer's shm3: line.
 *
 * The receiver stamps each committed SHM3 slot (slot.ts_us) with the CLOCK_MONOTONIC time the field's
 * last samples arrived from Sparrow2. The renderer feeds push_us - ts_us for every pushed frame and
 * prints p50/p95/p99 once per 2 s report. No malloc, no libc beyond <stdint.h>: one fixed array of
 * N3_LAT_CAP samples (2 s at 60 fps is 120), sorted in place at report time.
 *
 * Our own code (no receiver or radio sources): safe to include in n3_analog_disp.c. */
#ifndef N3_LAT_STATS_H
#define N3_LAT_STATS_H

#include <stdint.h>

#define N3_LAT_CAP 256u
/* A sample above this is not a latency (clock origin mismatch, stale slot): dropped, counted in bad. */
#define N3_LAT_MAX_US 1000000u
/* An arrival stamp older than this at commit time is not this field's (a reused table entry). */
#define N3_LAT_ARRIVAL_MAX_AGE_US 200000ull

typedef struct {
    uint32_t v[N3_LAT_CAP];
    uint32_t n;      /* valid samples in v (<= N3_LAT_CAP) */
    uint32_t total;  /* samples offered this window, valid ones; past N3_LAT_CAP the oldest are replaced */
    uint32_t bad;    /* samples rejected this window (no stamp, stamp in the future, > N3_LAT_MAX_US) */
    uint32_t p99;    /* of the last report */
} n3_lat_stats;

static inline void n3_lat_reset(n3_lat_stats *s)
{
    s->n = 0u;
    s->total = 0u;
    s->bad = 0u;
}

/* One frame: captured at cap_us (0: unknown), pushed at push_us. Returns 1 if the sample was kept. */
static inline int n3_lat_add(n3_lat_stats *s, uint64_t cap_us, uint64_t push_us)
{
    if (cap_us == 0u || push_us < cap_us || push_us - cap_us > (uint64_t)N3_LAT_MAX_US) {
        s->bad++;
        return 0;
    }
    const uint32_t d = (uint32_t)(push_us - cap_us);
    if (s->n < N3_LAT_CAP) s->v[s->n++] = d;
    else s->v[s->total % N3_LAT_CAP] = d;   /* ring past the cap: the window keeps its newest samples */
    s->total++;
    return 1;
}

/* Nearest-rank percentile (pct 0..100) of a sorted array of n > 0 values. */
static inline uint32_t n3_lat_rank(const uint32_t *sorted, uint32_t n, uint32_t pct)
{
    if (pct > 100u) pct = 100u;
    uint32_t r = (uint32_t)(((uint64_t)pct * n + 99u) / 100u);   /* ceil(pct/100 * n) */
    if (r == 0u) r = 1u;
    return sorted[r - 1u];
}

/* p50 and p95 of the window (0/0 if empty), p99 into the struct, then a fresh window. Returns the number of samples used.
 * Insertion sort: n <= 256, once per 2 s on the renderer's thread. */
static inline uint32_t n3_lat_report(n3_lat_stats *s, uint32_t *p50, uint32_t *p95)
{
    const uint32_t n = s->n;
    for (uint32_t i = 1u; i < n; i++) {
        const uint32_t x = s->v[i];
        uint32_t j = i;
        while (j > 0u && s->v[j - 1u] > x) { s->v[j] = s->v[j - 1u]; j--; }
        s->v[j] = x;
    }
    *p50 = n ? n3_lat_rank(s->v, n, 50u) : 0u;
    *p95 = n ? n3_lat_rank(s->v, n, 95u) : 0u;
    s->p99 = n ? n3_lat_rank(s->v, n, 99u) : 0u;
    n3_lat_reset(s);
    return n;
}

/* vsync_wait_us= : the mean time from the end of a field to the VSYNC that shows it, without touching the display. lat_us=
 * ends at the push and does not contain the wait for the LCD after it: about 3 to 17 ms at 60 Hz, where the LCD drifts
 * against the camera. VIDEO0 gives a surface back just after the VSYNC that replaces it, so from push to that is the wait
 * for its own VSYNC, plus the time it stayed on the LCD, plus N3_RECYCLE_LATE_US (an estimate from runs of Ultra).
 *   pushed_sum, pushed_n: push minus end of the field, below 0 for a field sent early (Ultra)
 *   recyc_sum, recyc_n:   push to return; shown_us: from the last return of the window before to the last of this one
 * 0: not known, because other surfaces (a clip, the grey screen) were shown too. */
#define N3_RECYCLE_LATE_US 200
static inline int n3_vsync_wait(int64_t pushed_sum, uint32_t pushed_n, uint64_t recyc_sum, uint32_t recyc_n,
                                uint64_t shown_us, int *wait_us)
{
    const uint32_t apart = pushed_n > recyc_n ? pushed_n - recyc_n : recyc_n - pushed_n;
    if (!pushed_n || !recyc_n || !shown_us || apart > 1u + pushed_n / 20u) return 0;
    *wait_us = (int)(pushed_sum / (int64_t)pushed_n + ((int64_t)recyc_sum - (int64_t)shown_us) / (int64_t)recyc_n) -
               N3_RECYCLE_LATE_US;
    return 1;
}

/* missed= : refreshes that repeated the old picture because a push came later than usual. A field is due at the refresh its
 * push reaches with the usual time from the end of the field to the push; every refresh from there on that passes without a
 * new picture counts, once. So neither the picture that repeats every 17 s at 60 Hz counts, nor a field the receiver never
 * sent. With the LCD in step every field has a refresh of its own: there the field after the last one is due at the refresh
 * after its, also when the usual push itself comes at the last moment. A push reaches a refresh until N3_PUSH_LATCH_US before
 * its VSYNC.
 *
 * The VSYNC stamps come up to some ms late while the renderer draws, never early: the grid follows an early one fast and a
 * late one slowly. When N3_MISS_LATE_RUN in a row were late the VSYNCs themselves have moved. */
#define N3_PUSH_LATCH_US 1250
#define N3_MISS_SURE 30u              /* VSYNCs and pushes before anything is counted */
#define N3_MISS_LATE_US 500.0
#define N3_MISS_LATE_RUN 180u
#define N3_MISS_IN_STEP_US 16675.0    /* between the refresh times of 60 Hz, 16667, and of the LCD in step, 16683 */
#define N3_MISS_NEXT_US 25000u        /* one field after the other, none left out between them */
typedef struct {
    double edge, period;              /* a VSYNC of the grid, and the refresh time of the LCD's timing now */
    uint32_t edges, late_run;         /* edges 0: no grid */
    int64_t refresh, shown;           /* the number of `edge`; that of the last push, below 0: not known */
    int usual;                        /* us from the end of a field to its push: the median */
    uint32_t pushes;                  /* that went into `usual` */
    uint32_t fields, missed;          /* judged, this report */
    uint64_t late_us;                 /* how much later than usual all of them were, this report */
    uint64_t ended;                   /* the last field pushed */
    uint32_t stamp_us;                /* the latest VSYNC stamp against the grid, this report */
} n3_miss;

/* The timing of the LCD changed, or its VSYNCs did: a new grid. */
static inline void n3_miss_restart(n3_miss *m, double period)
{
    m->period = period;
    m->edges = 0u;
    m->shown = -1;
}

static inline void n3_miss_vsync(n3_miss *m, uint64_t at)
{
    const double since = (double)at - m->edge;
    if (!m->edges || since > 8.0 * m->period || since < -m->period || m->late_run >= N3_MISS_LATE_RUN) {
        n3_miss_restart(m, m->period);
        m->edge = (double)at;
        m->refresh = 1000;
        m->edges = 1u;
        m->late_run = 0u;
        return;
    }
    const int64_t steps = (int64_t)(since / m->period + 0.5);
    if (steps < 1) return;
    const double off = since - (double)steps * m->period;
    m->edge += (double)steps * m->period + (off < 0.0 ? off / 4.0 : off > 32.0 ? 2.0 : off / 16.0);
    m->refresh += steps;
    m->late_run = off > N3_MISS_LATE_US ? m->late_run + 1u : 0u;
    if (m->edges < N3_MISS_SURE) m->edges++;
    else if (off > (double)m->stamp_us) m->stamp_us = (uint32_t)off;
}

/* The refresh a push at `at` reaches. */
static inline int64_t n3_miss_refresh(const n3_miss *m, double at)
{
    const double n = (at + N3_PUSH_LATCH_US - m->edge) / m->period;
    const int64_t whole = (int64_t)n;
    return m->refresh + whole + ((double)whole < n);
}

/* A complete field that ended at `ended` was pushed at `pushed`. judge 0: only follow the usual time (the menu is open). */
static inline void n3_miss_push(n3_miss *m, uint64_t pushed, uint64_t ended, int judge)
{
    if (!ended || pushed < ended || pushed - ended > 100000u) { m->shown = -1; return; }
    const int lag = (int)(pushed - ended);
    const int next = m->shown >= 0 && m->period > N3_MISS_IN_STEP_US && ended - m->ended < N3_MISS_NEXT_US;
    m->ended = ended;
    if (!m->pushes) m->usual = lag;
    m->usual += lag > m->usual + 10 ? 20 : lag < m->usual - 10 ? -20 : 0;
    if (m->pushes < N3_MISS_SURE) m->pushes++;
    if (!judge || m->edges < N3_MISS_SURE || m->pushes < N3_MISS_SURE) { m->shown = -1; return; }
    const int64_t due = n3_miss_refresh(m, (double)ended + m->usual), is = n3_miss_refresh(m, (double)pushed);
    const int64_t from = next || m->shown >= due ? m->shown + 1 : due;
    if (is > from) m->missed += (uint32_t)(is - from);
    if (is > m->shown) m->shown = is;
    if (lag > m->usual) m->late_us += (uint64_t)(lag - m->usual);
    m->fields++;
}

/* The same for a field that went out before it was complete (n3_beam.h). It says nothing about the usual time. */
static inline void n3_miss_early(n3_miss *m, uint64_t pushed, uint64_t ended)
{
    if (!ended || ended - pushed > 100000u) { m->shown = -1; return; }
    const int next = m->shown >= 0 && m->period > N3_MISS_IN_STEP_US && ended - m->ended < N3_MISS_NEXT_US;
    m->ended = ended;
    if (m->edges < N3_MISS_SURE) { m->shown = -1; return; }
    const int64_t is = n3_miss_refresh(m, (double)pushed);
    if (next) {
        if (is > m->shown + 1) m->missed += (uint32_t)(is - m->shown - 1);
        m->fields++;
    }
    if (is > m->shown) m->shown = is;
}

/* Give the LCD's 60 Hz back when the lock does harm. Cautious, since that costs a timing change and holds until the next
 * channel: only after N3_GIVE_UP_REPORTS reports in a row (10 s) with the LCD in step in which
 *   - every one missed 1 refresh in 20, all together 1 in 10, and twice what 60 Hz would miss: with the LCD drifting through
 *     the whole refresh, a push that is `late` us later than usual misses its own with the chance late / refresh time. What
 *     was counted at 60 Hz before must be lower by half too, when enough of it was seen; or
 *   - every one had the decode thread run out of its real-time share (rt_drops), and at 60 Hz it did so half as often at most. */
#define N3_GIVE_UP_REPORTS 5u
#define N3_GIVE_UP_FIELDS 60u         /* a report with fewer judged fields says nothing (menu, clip, no picture) */
typedef struct {
    uint32_t bad, dropping;           /* reports in a row */
    uint32_t fields, missed, drops;   /* in them */
    uint64_t late_us;
    uint32_t free_reports, free_fields, free_missed, free_drops;   /* at 60 Hz, the newest count most */
} n3_give_up;
typedef enum { N3_KEEP, N3_GIVE_UP_MISSED, N3_GIVE_UP_DROPS } n3_verdict;

/* With every report: `in_step` all the time since the last one, drops: rt_drops since then. Starts m's next report. */
static inline n3_verdict n3_give_up_report(n3_give_up *g, n3_miss *m, int in_step, uint32_t drops)
{
    const uint32_t fields = m->fields, missed = m->missed;
    const uint64_t late_us = m->late_us;
    m->fields = m->missed = 0u;
    m->late_us = 0u;
    if (fields < N3_GIVE_UP_FIELDS) { g->bad = g->dropping = 0u; return N3_KEEP; }
    if (!in_step) {
        g->bad = g->dropping = 0u;
        if (g->free_reports >= 60u) { g->free_reports /= 2u; g->free_fields /= 2u; g->free_missed /= 2u; g->free_drops /= 2u; }
        g->free_reports++;
        g->free_fields += fields;
        g->free_missed += missed;
        g->free_drops += drops;
        return N3_KEEP;
    }
    if (!g->bad) { g->fields = g->missed = 0u; g->late_us = 0u; }
    if (!g->dropping) g->drops = 0u;
    g->bad = missed * 20u >= fields ? g->bad + 1u : 0u;
    g->dropping = drops ? g->dropping + 1u : 0u;
    g->fields += fields;
    g->missed += missed;
    g->late_us += late_us;
    g->drops += drops;
    const int seen = g->free_reports >= N3_GIVE_UP_REPORTS;
    if (g->bad >= N3_GIVE_UP_REPORTS && g->missed * 10u >= g->fields &&
        (double)g->missed >= 2.0 * (double)g->late_us / m->period &&
        (!seen || (uint64_t)g->missed * g->free_fields >= 2u * (uint64_t)g->free_missed * g->fields)) return N3_GIVE_UP_MISSED;
    if (g->dropping >= N3_GIVE_UP_REPORTS && seen &&
        (uint64_t)g->drops * g->free_reports >= 2u * (uint64_t)g->free_drops * g->dropping) return N3_GIVE_UP_DROPS;
    return N3_KEEP;
}

/* Receiver side: the slot's capture stamp. arr_us is when the field's last samples arrived (0 if unknown,
 * e.g. a field closed late); falls back to now_us so the stamp is never 0 or in the future. */
static inline uint64_t n3_lat_capture_us(uint64_t arr_us, uint64_t now_us)
{
    if (arr_us == 0u || arr_us > now_us || now_us - arr_us >= N3_LAT_ARRIVAL_MAX_AGE_US) return now_us;
    return arr_us;
}

#endif /* N3_LAT_STATS_H */
