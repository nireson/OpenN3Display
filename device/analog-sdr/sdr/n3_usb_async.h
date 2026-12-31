/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_usb_async.h: the options of the depth-N stream reader (usb_async.c) and the rule when the live stream uses it.
 * Off unless --usb-async is given. No system calls and no libc: test_n3_usb_async.c runs it on a PC.
 */
#ifndef N3_USB_ASYNC_H
#define N3_USB_ASYNC_H

#include "usb_async.h"

/* A USB 3 bulk packet. The kernel ends a transfer with -EOVERFLOW when a packet does not fit in what is left of its
 * buffer, so both the chunk and the epoch have to be whole packets. */
#define N3_UA_PACKET    1024u
#define N3_UA_MIN_TOTAL 16384u   /* below that the synchronous path reads it in one go */

#define N3_UA_NAME      "--usb-async"

/* What follows --usb-async in this argument ("" for the option itself), or NULL if it does not start with that. */
static inline const char *n3_ua_rest(const char *arg)
{
    const char *name = N3_UA_NAME;
    while (*name && *arg == *name) { arg++; name++; }
    return *name ? (const char *)0 : arg;
}

static inline int n3_ua_streq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* Reads every argument that starts with --usb-async, before the receiver looks at the others. Returns how many there
 * are, or -1 and *why. Whatever starts like that and is not one of the three options is an error: a mistyped one
 * would silently start the receiver with other reads than asked for. */
static inline int n3_ua_options(int argc, char **argv, struct usb_async_config *cfg, const char **why)
{
    int n = 0, tuned = 0;
    for (int i = 1; i < argc; i++) {
        const char *const rest = n3_ua_rest(argv[i]);
        if (!rest) continue;
        n++;
        if (!*rest) {
            cfg->enabled = 1u;
            continue;
        }
        const int chunk = n3_ua_streq(rest, "-chunk");
        if (!chunk && !n3_ua_streq(rest, "-depth")) {
            *why = "ERROR: unknown option; there are --usb-async, --usb-async-chunk N and --usb-async-depth N\n";
            return -1;
        }
        *why = chunk ? "ERROR: --usb-async-chunk needs a multiple of 1024 from 1024 to 65536\n"
                     : "ERROR: --usb-async-depth needs a number from 1 to 32\n";
        if (++i >= argc || usb_async_parse_u32(argv[i], chunk ? &cfg->chunk : &cfg->depth) != 0 ||
            usb_async_config_validate(cfg) != 0 || cfg->chunk % N3_UA_PACKET != 0u) return -1;
        tuned = 1;
    }
    if (tuned && !cfg->enabled) {
        *why = "ERROR: --usb-async-chunk and --usb-async-depth need --usb-async\n";
        return -1;
    }
    return n;
}

/* For the loop over all arguments: 1 if argv[*i] is one of these, read by n3_ua_options(); steps over its value. */
static inline int n3_ua_skip(char **argv, int *i)
{
    const char *const rest = n3_ua_rest(argv[*i]);
    if (!rest) return 0;
    if (*rest) (*i)++;
    return 1;
}

/* 1: read this epoch with the depth-N reader. `off` is set for good once it has failed. */
static inline int n3_ua_use(const struct usb_async_config *cfg, int off, ub_u32 total)
{
    return cfg->enabled && !off && total >= N3_UA_MIN_TOTAL && total % N3_UA_PACKET == 0u;
}

#endif /* N3_USB_ASYNC_H */
