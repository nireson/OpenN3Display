/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_parfor_plan.h — how s2_sdr_daemon splits one CVBS parfor (cvbs_cfg_t.parfor) across its decode threads:
 * the decode thread itself (slice 0) and up to two helpers (slices 1 and 2), all SCHED_FIFO 30 on the cores of
 * the decode CPU mask. Pure integer functions, so tests/test_parfor_plan.py can run them on the host.
 *
 * - Thread count follows the cores: three FIFO threads on two cores run as two slices and then one (the third
 *   waits for a whole slice), which is slower than splitting in two (ANALOG_RESEARCH §11.5: dec_us 7.5 -> 45.5 ms
 *   with three threads on mask 6u).
 * - Rows: below N3_PARFOR_MIN_ROWS the caller runs alone (the futex wake costs more than it saves); from there on
 *   every core of the mask participates. With coherent QUAD and three cores, the workers claim small batches
 *   as they finish, the caller at most a third of the rows. Otherwise each gets a fixed slice. Until v0.6.3 two
 *   helpers needed >= 45 rows, so the 30-row strips of an 8-strip NTSC field ran on two threads (ANALOG_RESEARCH §40.2).
 * - The decoder gives the same bytes for any split (sdr/cvbs/test_cvbs_quality.c, parfor_reversed / parfor_tiny),
 *   so none of this changes a pixel.
 */
#ifndef N3_PARFOR_PLAN_H
#define N3_PARFOR_PLAN_H

#include <stdint.h>

/* Cores 1-2: the decode thread and one helper, off Core 0 (USB3 FIFO 45, I/Q FIFO 38, the xhci interrupt). On Cores
 * 0-2 the decode threads also ran on Core 0, and its real-time load reached 903 of the kernel's 950 ms a second with a
 * strong picture; in flight it reached 950 and DJI's kernel sent the receiver signal 37 (issue 81). On Cores 1-2:
 * Core 0 at most 751 ms, Cores 1-2 685, dec_us 9.9 ms against 10.0 (QUAD4R, 10 MHz, bench, ANALOG_RESEARCH §57). */
#define N3_DEC_CPUS_DEFAULT  0x6u
#define N3_DEC_CPUS_CORES012 0x7u   /* Cores 0-2 and three threads, as until v0.7.1: the file dec_cores012, for comparisons */
#define N3_PARFOR_MIN_ROWS  24     /* fewer rows: the caller alone; 24 rows = 8 a slice on three threads */
#define N3_PARFOR_BATCH      4     /* at least six batches per shared job, no extra wakeups */

/* Cores of the decode CPU mask that the decode threads can use (Cores 0-2; Core 3 belongs to the renderer). */
static inline uint32_t n3_parfor_cores(uint32_t cpu_mask)
{
    const uint32_t m = cpu_mask & 7u;
    return (m & 1u) + ((m >> 1) & 1u) + ((m >> 2) & 1u);
}

/* Helpers (0, 1 or 2) to wake for a parfor over `rows` rows. */
static inline uint32_t n3_parfor_helpers(int rows, uint32_t cpu_mask)
{
    if (rows < N3_PARFOR_MIN_ROWS) return 0u;
    const uint32_t c = n3_parfor_cores(cpu_mask);
    return c >= 3u ? 2u : c == 2u ? 1u : 0u;
}

/* Rows [*y0, *y1) of slice t (0 = the caller, 1 .. nhelp = helper t - 1) when nhelp helpers run. */
static inline void n3_parfor_slice(int rows, uint32_t nhelp, uint32_t t, int *y0, int *y1)
{
    const int n = (int)nhelp + 1;
    *y0 = (rows * (int)t) / n;
    *y1 = (rows * ((int)t + 1)) / n;
}

/* Shared rows: the most the caller takes. It also runs the serial parts and the deinterlacer, so a larger share puts it
 * over its real-time budget (n3_rt_budget.h) and it drops to normal scheduling. The helpers have the room. */
static inline int n3_parfor_caller_max(int rows)
{
    return rows / 3;
}

#endif /* N3_PARFOR_PLAN_H */
