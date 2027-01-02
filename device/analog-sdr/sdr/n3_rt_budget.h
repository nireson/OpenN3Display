/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_rt_budget.h - how much real-time CPU one decoder thread may use.
 *
 * The N3 kernel monitor counts the real-time CPU of a whole core: when all real-time threads on it, ours, DJI's and
 * the interrupt threads, have used 950 ms of a second together (sched_rt_runtime_us), it sends signal 37 to the one
 * that is running. So the limits below keep one thread from using a core up alone, and leave time for DJI's services,
 * but they do not hold a core's sum under 950 ms: the USB thread and the USB interrupt thread have no budget and share
 * Core 0 with the I/Q thread and at times the decode thread (issue 81: 688 ms + 262 ms of decoding in one second).
 * The receiver therefore also lives through that signal: n3_rt_sig.h.
 *
 * analog-n3 (d6a7d30) found the monitor and limits its threads per fixed 1 s window; this is a separate design without
 * window edges: every microsecond of CPU fills a bucket that drains at 65 % of real time. A full bucket means normal
 * scheduling until it is empty.
 * Most real-time CPU of one such thread in any one second: 650 + 200 + one check interval, under 900 ms. A normal decode uses
 * about 400 ms/s and never gets near it.
 *
 * The I/Q thread (FM_FLG_IQ_OUT) runs the IF filter and FM detector for QUAD 10 MHz at 30.72 MB/s; its startup
 * load can sit above 65 % for over a second, so it drains at 75 % with a smaller 120 ms bucket instead:
 * 750 + 120 + one check interval is still under 900 ms of real-time CPU in any one second.
 *
 * The decode thread gets the same numbers. It does its share of the rows (a third on Cores 0-2, half on the default
 * Cores 1-2 since ANALOG_RESEARCH §57), everything between the parallel stages and
 * the deinterlacer: about 11 ms a field, or 66 % at 59.94 fields/s (worked out from the time between drops in the
 * [perf] logs of 2026-12-23, not measured directly). At 65 % its bucket filled slowly in every mode, and in normal
 * scheduling it still needed about 63 %, so the bucket took 5 to 10 s to empty: the slow stretches of DUAL. */
#ifndef N3_RT_BUDGET_H
#define N3_RT_BUDGET_H

#define N3_RT_DRAIN_PCT 65
#define N3_RT_FULL_US   200000
#define N3_RT_CHECK_US  20000ull
#define N3_RT_IQ_DRAIN_PCT 75
#define N3_RT_IQ_FULL_US   120000
#define N3_RT_DEC_DRAIN_PCT 75
#define N3_RT_DEC_FULL_US   120000

/* Threads with a budget, in the order of rtd= and cpu%= in [perf]. */
enum { N3_RT_DEC = 0, N3_RT_HELP0, N3_RT_HELP1, N3_RT_IQ, N3_RT_IDS };

typedef struct {
    unsigned long long wall, cpu;     /* at the last check, us */
    long long          fill;          /* us */
    long long          full;          /* bucket size, us */
    unsigned           drain_pct;     /* bucket drain, percent of real time */
    unsigned           drops;         /* times real time was given up */
    int                rt;            /* 1 = real-time class */
    int                id;            /* N3_RT_DEC .. N3_RT_IQ; set after the start */
} n3_rt_budget;

/* drain_pct * 10 + full_us / 1000 + N3_RT_CHECK_US / 1000 must stay under 900 (ms of real-time CPU per second, of
 * this thread alone; the kernel's 950 ms are for its core). */
static inline void n3_rt_budget_start_cap(n3_rt_budget *b, unsigned long long wall, unsigned long long cpu,
                                          unsigned drain_pct, long long full_us)
{
    b->wall = wall;
    b->cpu = cpu;
    b->fill = 0;
    b->full = full_us;
    b->drain_pct = drain_pct;
    b->drops = 0;
    b->rt = 1;
    b->id = N3_RT_DEC;
}

static inline void n3_rt_budget_start(n3_rt_budget *b, unsigned long long wall, unsigned long long cpu)
{
    n3_rt_budget_start_cap(b, wall, cpu, N3_RT_DRAIN_PCT, N3_RT_FULL_US);
}

static inline int n3_rt_budget_due(const n3_rt_budget *b, unsigned long long wall)
{
    return wall - b->wall >= N3_RT_CHECK_US;
}

/* wall / cpu: monotonic time and CPU time of the calling thread, us.
 * Returns -1: go to normal scheduling, 1: back to real time, 0: no change. */
static inline int n3_rt_budget_tick(n3_rt_budget *b, unsigned long long wall, unsigned long long cpu)
{
    const long long dt = (long long)(wall - b->wall), used = (long long)(cpu - b->cpu);
    b->wall = wall;
    b->cpu = cpu;
    if (dt < 0 || used < 0) return 0;
    b->fill += used - dt * (long long)b->drain_pct / 100;
    if (b->fill < 0) b->fill = 0;
    if (b->fill >= b->full) {
        b->fill = b->full;      /* no debt beyond a full bucket: back within ~1 s of a normal load */
        if (b->rt) {
            b->rt = 0;
            b->drops++;
            return -1;
        }
    } else if (!b->rt && b->fill == 0) {
        b->rt = 1;
        return 1;
    }
    return 0;
}

#endif
