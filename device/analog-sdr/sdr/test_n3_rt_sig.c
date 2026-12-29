/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_n3_rt_sig.c - the handler for the signals of the kernel's real-time monitor.
 *   cc -O2 -Wall -Wextra -Werror test_n3_rt_sig.c -o t && ./t
 * The layout of the kernel's structure is checked by the _Static_asserts in the header. */
#include <stdio.h>
#include <string.h>
#include "n3_rt_sig.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static n3_k_sigaction seen[65];
static int calls[65], n_calls, refuse;
static long long fake_set(int sig, const n3_k_sigaction *act)
{
    CHECK(sig >= 1 && sig <= 64);
    calls[sig]++;
    n_calls++;
    seen[sig] = *act;
    return sig == refuse ? -22 : 0;
}

static void test_install(void)
{
    CHECK(n3_rt_sig_install(fake_set) == 0);
    CHECK(n_calls == 33);
    for (int s = 1; s <= 64; s++) CHECK(calls[s] == (s >= 32));
    for (int s = 32; s <= 64; s++) {
        CHECK(seen[s].handler == n3_on_rt_sig);      /* a real one: SIG_IGN (1) and SIG_DFL (0) would not help */
        CHECK(seen[s].flags == 0x50000000ull);       /* SA_RESTART | SA_NODEFER, no SA_RESTORER (0x04000000) */
        CHECK(seen[s].restorer == NULL);
        CHECK(seen[s].mask == 0ull);
    }
    /* as the kernel reads it: 32 bytes, at these places */
    unsigned long long raw[4];
    memcpy(raw, &seen[37], sizeof raw);
    CHECK(raw[0] == (unsigned long long)(size_t)n3_on_rt_sig && raw[1] == 0x50000000ull && !raw[2] && raw[3] == 0ull);
    CHECK(N3_SIGSET_SIZE == 8u);
    refuse = 33;
    CHECK(n3_rt_sig_install(fake_set) == 1);
}

static void test_counts(void)
{
    g_rt_sigs = g_sig37 = 0;
    seen[37].handler(37);
    seen[37].handler(37);
    seen[40].handler(40);                            /* another one is not mistaken for the monitor's */
    CHECK(g_rt_sigs == 3 && g_sig37 == 2);
}

/* usbfs: a signal ends the wait without an URB, any number of times. */
static int interrupts, asked, urbs;
static long long fake_reap(void **urb)
{
    asked++;
    if (interrupts > 0) {
        interrupts--;
        n3_on_rt_sig(37);
        return -N3_EINTR;
    }
    if (!urbs) return -19;                           /* -ENODEV: unplugged */
    *urb = &urbs;
    urbs--;
    return 0;
}

static void test_retry(void)
{
    for (int n = 0; n < 4; n++) {
        void *urb = NULL;
        interrupts = n;
        asked = 0;
        urbs = 1;
        CHECK(N3_RETRY_EINTR(fake_reap(&urb)) == 0 && urb == &urbs && asked == n + 1 && urbs == 0);
    }
    void *urb = NULL;                                /* any other error comes back at once */
    interrupts = 1;
    asked = 0;
    CHECK(N3_RETRY_EINTR(fake_reap(&urb)) == -19 && !urb && asked == 2);
}

int main(void)
{
    test_install();
    test_counts();
    test_retry();
    printf(fails ? "n3_rt_sig: %d FAILED\n" : "n3_rt_sig: ALL PASS\n", fails);
    return fails != 0;
}
