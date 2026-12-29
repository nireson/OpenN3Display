/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_rt_sig.h - lives through the real-time signals of the N3 kernel's monitor.
 *
 * DJI's kernel (5.4.123-rt59) sends signal 37 to the thread that is running when the real-time threads of one core
 * have used 950 ms of a second together (sched_rt_runtime_us; issue 81). Without a handler that ends the process: the
 * picture is gone in the middle of a flight. The kernel sends it with force_sig(), which puts an ignored signal back
 * to its default action first, so SIG_IGN does not help; only a real handler does.
 *
 * The handler counts and nothing else. It runs on the stack of whichever thread was hit, so it never logs, waits or
 * takes a lock; aux_worker_main prints the numbers.
 *
 * A system call that the signal interrupts:
 *  - SA_RESTART lets the kernel repeat read, write, accept4, wait4 and a futex wait without a time limit.
 *  - usbfs answers a blocking REAPURB with a plain -EINTR, which the kernel never repeats (reap_as in
 *    drivers/usb/core/devio.c). No URB has been handed over then, so asking again loses nothing: N3_RETRY_EINTR.
 *  - ppoll, nanosleep and a futex wait with a time limit always return -EINTR. Their callers ask again.
 *  - USBDEVFS_BULK is not repeated anywhere: it waits uninterruptibly, and sending a command twice would put the
 *    protocol one reply out of step. */
#ifndef N3_RT_SIG_H
#define N3_RT_SIG_H
#include <stddef.h>

#define N3_RT_SIG_FIRST 32
#define N3_RT_SIG_LAST  64
#define N3_RT_SIG_LIMIT 37            /* the one of the kernel's monitor */
#define N3_EINTR        4
#define N3_SA_RESTART   0x10000000ull
#define N3_SA_NODEFER   0x40000000ull /* keep the signal unblocked inside the handler so back-to-back force_sig() cannot kill */
#define N3_SIGSET_SIZE  8u            /* the fourth argument of rt_sigaction */

/* struct sigaction as the arm64 kernel reads it. No SA_RESTORER: arm64 returns from a handler through the vDSO. */
typedef struct {
    void (*handler)(int);
    unsigned long long flags;
    void *restorer;
    unsigned long long mask;
} n3_k_sigaction;
_Static_assert(sizeof(void *) == 8, "64-bit only");
_Static_assert(offsetof(n3_k_sigaction, handler) == 0, "k_sigaction: handler");
_Static_assert(offsetof(n3_k_sigaction, flags) == 8, "k_sigaction: flags");
_Static_assert(offsetof(n3_k_sigaction, restorer) == 16, "k_sigaction: restorer");
_Static_assert(offsetof(n3_k_sigaction, mask) == 24, "k_sigaction: mask");
_Static_assert(sizeof(n3_k_sigaction) == 32, "k_sigaction: size");

static unsigned g_rt_sigs;            /* all of 32..64 since the start */
static unsigned g_sig37;              /* of them the monitor's */

static void n3_on_rt_sig(int s)
{
    __atomic_add_fetch(&g_rt_sigs, 1u, __ATOMIC_RELAXED);
    if (s == N3_RT_SIG_LIMIT) __atomic_add_fetch(&g_sig37, 1u, __ATOMIC_RELAXED);
}

/* set: rt_sigaction(sig, act, NULL, N3_SIGSET_SIZE). Returns how many of the 33 signals it refused. The handler is one
 * of the whole process, so this comes before the first thread; a program started later gets the defaults back. */
static inline int n3_rt_sig_install(long long (*set)(int sig, const n3_k_sigaction *act))
{
    int refused = 0;
    const n3_k_sigaction act = { n3_on_rt_sig, N3_SA_RESTART | N3_SA_NODEFER, NULL, 0ull };
    for (int s = N3_RT_SIG_FIRST; s <= N3_RT_SIG_LAST; s++)
        if (set(s, &act) < 0) refused++;
    return refused;
}

/* The call again for as long as a signal interrupts it. */
#define N3_RETRY_EINTR(call) __extension__ ({           \
        long long n3_r_;                                \
        do n3_r_ = (long long)(call);                   \
        while (n3_r_ == -N3_EINTR);                     \
        n3_r_; })

#endif
