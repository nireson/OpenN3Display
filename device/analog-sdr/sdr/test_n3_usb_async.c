/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of n3_usb_async.h: gcc -I sdr test_n3_usb_async.c usb_async.c usb_bulk.c */
#include <stdio.h>
#include <string.h>
#include "n3_usb_async.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* The receiver's options: 0 = it starts, 2 = its exit code for a wrong one. c_main itself: test_usb_async_wiring.py */
static int parse(struct usb_async_config *cfg, int argc, ...)
{
    char *argv[8] = { (char *)"s2_sdr_daemon" };
    __builtin_va_list ap;
    __builtin_va_start(ap, argc);
    for (int i = 0; i < argc; i++) argv[i + 1] = __builtin_va_arg(ap, char *);
    __builtin_va_end(ap);
    const char *why = NULL;
    usb_async_config_init(cfg);
    const int n = n3_ua_options(argc + 1, argv, cfg, &why);
    if (n < 0) {
        CHECK(n == -1 && why && !strncmp(why, "ERROR: ", 7) && why[strlen(why) - 1] == '\n');
        return 2;
    }
    int seen = 0;
    for (int i = 1; i < argc + 1; i++) {
        if (n3_ua_skip(argv, &i)) { seen++; CHECK(i < argc + 1); }
        else CHECK(!strncmp(argv[i], "--", 2));        /* never the value of one of them */
    }
    CHECK(seen == n);
    return 0;
}

int main(void)
{
    struct usb_async_config c;
    CHECK(parse(&c, 0) == 0 && !c.enabled);
    CHECK(parse(&c, 1, "--other") == 0 && !c.enabled);
    CHECK(parse(&c, 1, "--usb-async") == 0 && c.enabled && c.chunk == 8192u && c.depth == 8u);
    CHECK(parse(&c, 5, "--usb-async", "--usb-async-chunk", "16384", "--usb-async-depth", "4") == 0 &&
          c.enabled && c.chunk == 16384u && c.depth == 4u);
    CHECK(parse(&c, 3, "--usb-async-depth", "32", "--usb-async") == 0 && c.enabled && c.depth == 32u);
    CHECK(parse(&c, 3, "--usb-async", "--usb-async-chunk", "65536") == 0 && c.chunk == 65536u);
    CHECK(parse(&c, 3, "--usb-async", "--usb-async-chunk", "1024") == 0 && c.chunk == 1024u);
    CHECK(parse(&c, 3, "--usb", "--usb-asyn", "--Usb-async") == 0 && !c.enabled);   /* not ours */
    static const char *const typo[] = { "--usb-asynchron", "--usb-async=1", "--usb-async ", "--usb-async-", "--usb-async_chunk",
                                        "--usb-async-chunk=16384", "--usb-async-depth=4", "--usb-async-chunks", "--usb-async-Chunk",
                                        "--usb-async-chunk ", "--usb-async-dept", "--usb-async\r", "--usb-async--usb-async" };
    for (unsigned i = 0; i < sizeof typo / sizeof *typo; i++) {
        CHECK(parse(&c, 1, typo[i]) == 2);
        CHECK(parse(&c, 2, "--usb-async", typo[i]) == 2);
        CHECK(parse(&c, 2, typo[i], "16384") == 2);
        CHECK(parse(&c, 3, typo[i], "16384", "--usb-async") == 2);
        CHECK(parse(&c, 2, "--other", typo[i]) == 2);
    }

    static const char *const bad[] = { "", "0", "-1", "+8", " 8", "8 ", "8k", "0x2000", "4294967296", "99999999999999999999",
                                       "--usb-async" };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(parse(&c, 3, "--usb-async", "--usb-async-chunk", bad[i]) == 2);
        CHECK(parse(&c, 3, "--usb-async", "--usb-async-depth", bad[i]) == 2);
    }
    static const char *const chunk[] = { "1023", "1025", "8191", "9000", "65535", "66560", "512" };
    for (unsigned i = 0; i < sizeof chunk / sizeof *chunk; i++)
        CHECK(parse(&c, 3, "--usb-async", "--usb-async-chunk", chunk[i]) == 2);
    CHECK(parse(&c, 3, "--usb-async", "--usb-async-depth", "33") == 2);
    CHECK(parse(&c, 2, "--usb-async", "--usb-async-chunk") == 2);
    CHECK(parse(&c, 2, "--usb-async", "--usb-async-depth") == 2);
    CHECK(parse(&c, 2, "--usb-async-chunk", "8192") == 2);
    CHECK(parse(&c, 2, "--usb-async-depth", "8") == 2);

    parse(&c, 0);
    CHECK(!n3_ua_use(&c, 0, 212992u));
    parse(&c, 1, "--usb-async");
    CHECK(n3_ua_use(&c, 0, 212992u) && n3_ua_use(&c, 0, 16384u));
    CHECK(!n3_ua_use(&c, 1, 212992u));
    CHECK(!n3_ua_use(&c, 0, 15360u) && !n3_ua_use(&c, 0, 0u));
    CHECK(!n3_ua_use(&c, 0, 212992u + 32u) && !n3_ua_use(&c, 0, 212992u - 512u) && !n3_ua_use(&c, 0, 0xffffffffu));
    puts(fails ? "FAILED" : "n3_usb_async: ALL PASS");
    return fails != 0;
}
