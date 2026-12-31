/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_head.h: the orientation message, the record for the PC, and when the stream is started and stopped.
 * Built and run by tests/test_analog_native.py (suite head). Times are milliseconds. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_head.h"

/* Always evaluated (side effects inside), also under -DNDEBUG. */
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* Recorded on goggles, 2026-12-27. */
static const uint8_t GOOD[50] = {
    0x21, 0x12, 0xad, 0xde, 0x00, 0x00, 0x03, 0x1e, 0x07, 0x1c, 0x00, 0x00, 0x2e, 0x12, 0x00, 0x00, 0x32,
    0x00, 0x15, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x70, 0xad, 0x00, 0x3f, 0xbe, 0xb1, 0x87, 0xbe, 0x5d, 0xe1,
    0x46, 0xbe, 0xa2, 0xb3, 0x4c, 0xbf, 0x5e, 0xc3, 0x8b, 0x6a, 0x00, 0x00, 0x00, 0x00, 0x64, 0x00};

/* GOOD with one byte or one float changed */
static uint8_t g_msg[50];
static const uint8_t *with(int at, uint8_t v)
{
    memcpy(g_msg, GOOD, sizeof g_msg);
    g_msg[at] = v;
    return g_msg;
}
static const uint8_t *with_float(int at, float v)
{
    memcpy(g_msg, GOOD, sizeof g_msg);
    memcpy(g_msg + at, &v, sizeof v);
    return g_msg;
}
/* GOOD with the quaternion (w, 0, 0, 0) */
static const uint8_t *with_length(float w)
{
    const float q[4] = {w, 0, 0, 0};
    memcpy(g_msg, GOOD, sizeof g_msg);
    memcpy(g_msg + 24, q, sizeof q);
    return g_msg;
}

static void test_parse(void)
{
    struct head_pose p;
    CHECK(head_parse(GOOD, 50, &p) == 1);
    CHECK(p.seq == 4654 && p.us == 0x6a8bc35e);
    CHECK(fabsf(p.q[0] - 0.502646f) < 1e-5f && fabsf(p.q[1] + 0.265028f) < 1e-5f);
    CHECK(fabsf(p.q[2] + 0.194219f) < 1e-5f && fabsf(p.q[3] + 0.799616f) < 1e-5f);

    CHECK(!head_parse(GOOD, 49, &p));
    CHECK(!head_parse(GOOD, 51, &p));
    CHECK(!head_parse(GOOD, 0, &p));
    CHECK(!head_parse(with(0, 0x22), 50, &p));
    CHECK(!head_parse(with(3, 0xdf), 50, &p));
    CHECK(!head_parse(with(16, 0x31), 50, &p)); /* another command */
    CHECK(!head_parse(with(18, 0x14), 50, &p)); /* another command set */
    CHECK(!head_parse(with(20, 27), 50, &p));   /* another payload length */
    CHECK(!head_parse(with(23, 1), 50, &p));

    for (int at = 24; at < 40; at += 4) {
        CHECK(!head_parse(with_float(at, NAN), 50, &p));
        CHECK(!head_parse(with_float(at, INFINITY), 50, &p));
        CHECK(!head_parse(with_float(at, -INFINITY), 50, &p));
    }
    CHECK(!head_parse(with_float(24, 1.0f), 50, &p)); /* not a unit quaternion */
    CHECK(head_parse(with_length(0.991f), 50, &p));   /* squared 0.982 */
    CHECK(!head_parse(with_length(0.989f), 50, &p));  /* 0.978 */
    CHECK(head_parse(with_length(-1.009f), 50, &p));  /* 1.018 */
    CHECK(!head_parse(with_length(1.011f), 50, &p));  /* 1.022 */
}

static void test_record(void)
{
    const float q[4] = {1.0f, -2.0f, 0.5f, 0.0f};
    const uint8_t want[32] = {'N', '3', 'H', 'T', 1, 0, 2, 0, 0x04, 0x03, 0x02, 0x01, 0x0d, 0x0c, 0x0b, 0x0a,
                              0, 0, 0x80, 0x3f, 0, 0, 0, 0xc0, 0, 0, 0, 0x3f, 0, 0, 0, 0};
    uint8_t out[33];
    memset(out, 0xee, sizeof out);
    head_record(out, 2, 0x01020304, 0x0a0b0c0d, q);
    CHECK(memcmp(out, want, sizeof want) == 0);
    CHECK(out[32] == 0xee);
}

static struct head_ctl g;
static int g_status; /* what the last tick gave */

static void init(int64_t now) { head_ctl_init(&g, now); }
static void pc(int64_t now, int connected) { head_ctl_pc(&g, now, connected); }
static void ping(int64_t now) { head_ctl_ping(&g, now); }
static void msg(int64_t now) { head_ctl_msg(&g, now); }
static void done(int64_t now, enum head_act cmd, int ok) { head_ctl_done(&g, now, cmd, ok); }
static enum head_act tick(int64_t now)
{
    g_status = 99;
    return head_ctl_tick(&g, now, &g_status);
}

/* A PC connected and its start was answered at `now`. */
static void running_at(int64_t now)
{
    init(now - 100);
    pc(now - 100, 1);
    CHECK(tick(now - 100) == HEAD_START);
    done(now, HEAD_START, 1);
}

/* A live PC with a byte every 100 ms: nothing happens after `from` until exactly `at`, then `act` and `status`. */
static void next_is(int64_t from, int64_t at, enum head_act act, int status)
{
    for (int64_t t = from + 1; t < at; t++) {
        if (t % 100 == 0) ping(t);
        if (tick(t) != HEAD_NONE || g_status != -1) {
            fprintf(stderr, "something at %lld, expected at %lld\n", (long long)t, (long long)at);
            exit(1);
        }
    }
    ping(at);
    CHECK(tick(at) == act && g_status == status);
}

static void test_nothing_without_a_pc(void)
{
    init(0);
    CHECK(tick(0) == HEAD_NONE && g_status == -1);
    CHECK(tick(9999) == HEAD_NONE && tick(10000) == HEAD_EXIT);
    init(0);
    ping(9000); /* no PC, so nobody to keep it alive */
    CHECK(tick(10000) == HEAD_EXIT);
    init(0);
    pc(5, 1);
    CHECK(tick(5) == HEAD_START);
}

static void test_one_command_at_a_time(void)
{
    init(0);
    pc(0, 1);
    CHECK(tick(0) == HEAD_START);
    for (int64_t t = 100; t <= 20000; t += 100) {
        ping(t);
        CHECK(tick(t) == HEAD_NONE && g_status == -1);
    }
    done(20000, HEAD_START, 1);
    pc(20000, 0);
    CHECK(tick(20000) == HEAD_STOP);
    CHECK(tick(40000) == HEAD_NONE); /* no exit before the stop is answered */
    done(40000, HEAD_STOP, 1);
    CHECK(tick(40000) == HEAD_EXIT);

    /* an answer to a command that isn't under way changes nothing: the stop is still owed */
    init(0);
    pc(0, 1);
    CHECK(tick(0) == HEAD_START);
    done(50, HEAD_STOP, 1);
    CHECK(tick(50) == HEAD_NONE);
    done(100, HEAD_START, 1);
    done(100, HEAD_STOP, 1);
    pc(200, 0);
    CHECK(tick(200) == HEAD_STOP);
}

static void test_silent_pc(void)
{
    running_at(1000);
    ping(1000);
    msg(3900);
    CHECK(tick(3999) == HEAD_NONE && tick(4000) == HEAD_STOP);
    done(4100, HEAD_STOP, 1);
    pc(9000, 1);
    CHECK(tick(9000) == HEAD_START);

    /* gone stays gone: neither a late byte nor the closed socket changes that */
    running_at(1000);
    ping(1000);
    msg(3900);
    CHECK(tick(4000) == HEAD_STOP);
    done(4100, HEAD_STOP, 1);
    ping(5000);
    CHECK(tick(5000) == HEAD_NONE);
    pc(6000, 0);
    CHECK(tick(13999) == HEAD_NONE && tick(14000) == HEAD_EXIT);

    /* noticed late: the 10 s count from when it was gone, not from the tick */
    running_at(1000);
    ping(1000);
    CHECK(tick(6000) == HEAD_STOP);
    done(6100, HEAD_STOP, 1);
    CHECK(tick(13999) == HEAD_NONE && tick(14000) == HEAD_EXIT);
}

static void test_connection_closed(void)
{
    running_at(1000);
    pc(1500, 0);
    CHECK(tick(1500) == HEAD_STOP);
    done(1600, HEAD_STOP, 1);
    CHECK(tick(11499) == HEAD_NONE && tick(11500) == HEAD_EXIT);

    /* it leaves while the start is under way: the stop follows the start */
    init(0);
    pc(0, 1);
    CHECK(tick(0) == HEAD_START);
    pc(100, 0);
    CHECK(tick(100) == HEAD_NONE);
    done(300, HEAD_START, 1);
    CHECK(tick(300) == HEAD_STOP);

    /* a start without an answer may have worked, so it gets a stop too */
    init(0);
    pc(0, 1);
    CHECK(tick(0) == HEAD_START);
    done(300, HEAD_START, 0);
    pc(400, 0);
    CHECK(tick(400) == HEAD_STOP);
}

static void test_new_pc_replaces_the_old_one(void)
{
    running_at(1000);
    msg(1400);
    pc(1500, 0);
    pc(1500, 1);
    CHECK(tick(1500) == HEAD_NONE); /* still on, no second start */

    /* during the start */
    init(0);
    pc(0, 1);
    CHECK(tick(0) == HEAD_START);
    pc(100, 0);
    pc(200, 1);
    done(300, HEAD_START, 1);
    CHECK(tick(300) == HEAD_NONE);

    /* during the stop; poses still on their way don't delay the new start */
    running_at(1000);
    pc(1500, 0);
    CHECK(tick(1500) == HEAD_STOP);
    pc(1550, 1);
    CHECK(tick(1550) == HEAD_NONE);
    done(1600, HEAD_STOP, 1);
    msg(1600);
    CHECK(tick(1600) == HEAD_START);
}

static void test_no_data(void)
{
    /* three restarts, 2 s apart, then status 2 once, then a try every 10 s */
    running_at(1000);
    next_is(1000, 3000, HEAD_START, -1);
    done(3100, HEAD_START, 1);
    next_is(3100, 5100, HEAD_START, -1);
    done(5200, HEAD_START, 1);
    next_is(5200, 7200, HEAD_START, -1);
    done(7300, HEAD_START, 1);
    next_is(7300, 9300, HEAD_NONE, 2);
    next_is(9300, 17300, HEAD_START, -1);
    done(17400, HEAD_START, 1);
    next_is(17400, 27400, HEAD_START, -1);
    done(27500, HEAD_START, 1);

    /* a message sets the count back: three restarts again, and status 2 again */
    msg(28000);
    next_is(28000, 30000, HEAD_START, -1);
    done(30000, HEAD_START, 1);
    next_is(30000, 32000, HEAD_START, -1);
    done(32000, HEAD_START, 1);
    msg(32500); /* in between */
    next_is(32500, 34500, HEAD_START, -1);
    done(34500, HEAD_START, 1);
    next_is(34500, 36500, HEAD_START, -1);
    done(36500, HEAD_START, 1);
    next_is(36500, 38500, HEAD_START, -1);
    done(38500, HEAD_START, 1);
    next_is(38500, 40500, HEAD_NONE, 2);

    /* a new PC does too, and hears about it itself */
    pc(41000, 1);
    next_is(40999, 41000, HEAD_START, -1); /* the last start is more than 2 s ago */
    done(41000, HEAD_START, 1);
    next_is(41000, 43000, HEAD_START, -1);
    done(43000, HEAD_START, 1);
    next_is(43000, 45000, HEAD_START, -1);
    done(45000, HEAD_START, 1);
    next_is(45000, 47000, HEAD_NONE, 2);
}

static void test_messages_keep_it_running(void)
{
    running_at(1000);
    for (int64_t t = 1010; t < 60000; t += 10) {
        msg(t);
        if (t % 1000 == 0) ping(t);
        CHECK(tick(t) == HEAD_NONE && g_status == -1);
    }
}

static void test_start_refused(void)
{
    init(0);
    pc(0, 1);
    CHECK(tick(0) == HEAD_START);
    done(100, HEAD_START, 0);
    next_is(100, 2100, HEAD_START, -1);
    done(2200, HEAD_START, 0);
    next_is(2200, 4200, HEAD_START, -1);
    done(4300, HEAD_START, 0);
    next_is(4300, 4301, HEAD_NONE, 3);
    next_is(4301, 14300, HEAD_START, -1);
    done(14400, HEAD_START, 0);
    next_is(14400, 24400, HEAD_START, -1);
    /* it works again, and later it doesn't */
    done(24500, HEAD_START, 1);
    msg(24600);
    next_is(24600, 26600, HEAD_START, -1);
    done(26600, HEAD_START, 0);
    next_is(26600, 28600, HEAD_START, -1);
    done(28600, HEAD_START, 0);
    next_is(28600, 30600, HEAD_START, -1);
    done(30600, HEAD_START, 0);
    next_is(30600, 30601, HEAD_NONE, 3); /* and no status 2 for the same fault */
    next_is(30601, 40600, HEAD_START, -1);
    done(40600, HEAD_START, 0);

    /* a new PC: the short pause again, as the stream was on once, and it hears about it itself */
    pc(41000, 1);
    next_is(40999, 42600, HEAD_START, -1);
    done(42600, HEAD_START, 0);
    next_is(42600, 44600, HEAD_START, -1);
    done(44600, HEAD_START, 0);
    next_is(44600, 46600, HEAD_START, -1);
    done(46600, HEAD_START, 0);
    next_is(46600, 46601, HEAD_NONE, 3);

    /* no start was ever answered: a new PC gets one at once */
    init(0);
    pc(0, 1);
    CHECK(tick(0) == HEAD_START);
    done(100, HEAD_START, 0);
    pc(200, 1);
    CHECK(tick(200) == HEAD_START);
}

/* The PC left at 1500, then `n` stops failed, each answered at once. Returns the time of the last one. */
static int64_t failed_stops(int n)
{
    int64_t t = 1500;
    running_at(1000);
    pc(t, 0);
    CHECK(tick(t) == HEAD_STOP);
    done(t, HEAD_STOP, 0);
    for (int i = 1; i < n; i++) {
        CHECK(tick(t + 999) == HEAD_NONE);
        t += 1000;
        CHECK(tick(t) == HEAD_STOP);
        done(t, HEAD_STOP, 0);
    }
    return t;
}

static void test_failed_stop(void)
{
    int64_t t = failed_stops(3);
    CHECK(tick(t) == HEAD_EXIT); /* the parent goes on with it */

    t = failed_stops(2);
    CHECK(tick(t + 1000) == HEAD_STOP);
    done(t + 1000, HEAD_STOP, 1);
    CHECK(tick(11499) == HEAD_NONE && tick(11500) == HEAD_EXIT);

    /* a PC comes back in the pause, or after the last try: it is served, and the next stop has three tries again */
    for (int n = 1; n <= 3; n++) {
        t = failed_stops(n) + 10;
        pc(t, 1);
        msg(t); /* the stream never stopped */
        CHECK(tick(t) == HEAD_START);
        done(t, HEAD_START, 1);
        pc(t, 0);
        for (int i = 0; i < 3; i++, t += 1000) {
            CHECK(tick(t) == HEAD_STOP);
            done(t, HEAD_STOP, 0);
        }
        CHECK(tick(t) == HEAD_EXIT);
    }

    /* that start is not a restart: all three are still to come */
    t = failed_stops(1) + 10;
    pc(t, 1);
    CHECK(tick(t) == HEAD_START);
    done(t, HEAD_START, 1);
    for (int i = 0; i < 3; i++, t += 2000) {
        next_is(t, t + 2000, HEAD_START, -1);
        done(t + 2000, HEAD_START, 1);
    }
    next_is(t, t + 2000, HEAD_NONE, 2);

    CHECK(head_stop_wait(1) == 1000 && head_stop_wait(2) == 1000);
    CHECK(head_stop_wait(3) == 10000 && head_stop_wait(8) == 10000);
    CHECK(head_stop_wait(9) == 60000 && head_stop_wait(1000) == 60000);
}

/* ---- the answer in dji_mb_ctrl's output ---- */

/* Recorded on goggles, 2026-12-28 (both commands gave exit code 0). Only the times of repeated lines are not the real ones. */
#define DUSS "2026-12-28 11:27:40.826  9088  9088 DUSS44 :"
#define NO_VENC DUSS "dlsym duss_hal_attach_dji_venc error: undefined symbol: duss_hal_attach_dji_venc\n" \
                DUSS "dlsym duss_hal_detach_dji_venc error: undefined symbol: duss_hal_detach_dji_venc\n"
#define NO_VDEC DUSS "dlsym duss_hal_attach_vdec error: undefined symbol: duss_hal_attach_vdec\n" \
                DUSS "dlsym duss_hal_detach_vdec error: undefined symbol: duss_hal_detach_vdec\n"
#define BEFORE "2026-12-28 11:27:40.808  9088  9088 DUSS70 :load file: /system/etc/dji.json...\n" \
               DUSS "Updated default_level 2\n" DUSS "Updated default_channel 2\n" DUSS "Updated default_format 0x100\n" \
               DUSS "Can't get default_module, so enable all to default_level\n" DUSS "Can't find self_lib domain!\n" \
               DUSS "Use local lib: libduml_hal.so\n" NO_VENC NO_VENC NO_VENC NO_VENC NO_VDEC NO_VDEC NO_VDEC NO_VDEC
#define SENT_REFUSED BEFORE "Send message, from machine 0x900 host 1e07, to machine 0 host 1c06, msg_id: 00150051, " \
                            "attrib: 00001040, len: 2, seq_id: 0, data:\n  01 0b \n"
#define SENT_STOP BEFORE "[dji_mb_ctrl] read global seq: 1\n" \
                         "Send message, from machine 0x900 host 1e07, to machine 0 host 1902, msg_id: 00150031, " \
                         "attrib: 00001040, len: 5, seq_id: 1, data:\n  00 00 00 00 00 \n"
#define RESP "Resp message, len = 1, data:\n"

/* The answer when the text comes in two reads, cut at `cut`, or in reads of `piece` bytes. */
static int cut_at(const char *text, size_t n, size_t cut)
{
    struct head_answer a;
    head_answer_init(&a);
    head_answer_add(&a, text, cut);
    head_answer_add(&a, text + cut, n - cut);
    return a.byte;
}
static int in_pieces(const char *text, size_t n, size_t piece)
{
    struct head_answer a;
    head_answer_init(&a);
    for (size_t at = 0; at < n; at += piece) head_answer_add(&a, text + at, n - at < piece ? n - at : piece);
    return a.byte;
}
static int answer(const char *text) { return in_pieces(text, strlen(text), 4096); }

static void test_answer_as_recorded(void)
{
    static const struct { const char *text; int byte; } real[] = {
        {SENT_REFUSED RESP "  03 \n", 3},
        {SENT_STOP RESP "  00 \n", 0},
        {SENT_STOP RESP "  03 \n", 3}, /* a refused stop: the zeros it sent are not its answer */
        {SENT_STOP "Resp message, len = 1, data:\r\n  00 \r\n", 0},
    };
    for (size_t i = 0; i < sizeof real / sizeof *real; i++) {
        const char *text = real[i].text;
        const size_t n = strlen(text);
        for (size_t cut = 0; cut <= n; cut++) CHECK(cut_at(text, n, cut) == real[i].byte);
        for (size_t piece = 1; piece <= 100; piece++) CHECK(in_pieces(text, n, piece) == real[i].byte);
        /* output that ends early has no answer, down to the last line's end */
        for (size_t end = 0; end < n; end++) CHECK(cut_at(text, end, end / 2) == -1);
    }
}

static void test_answer_bytes(void)
{
    char text[600];
    for (int b = 0; b < 256; b++) {
        snprintf(text, sizeof text, "Send message, len: 1, data:\n  00 \n" RESP "  %02x \n", (unsigned)b);
        CHECK(answer(text) == b);
        snprintf(text, sizeof text, "Resp message, len = 3, data:\n  %02X 00 00 \n", (unsigned)b);
        CHECK(answer(text) == b);
    }
    CHECK(answer("Resp message, len = 5, data:\n  00 01 02 03 04 \n") == 0);
    CHECK(answer("Resp message, len = 16, data:\n  e0 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 \n") == 0xe0);
    CHECK(answer("Resp message, len = 32, data:\n  00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f \n"
                 "  10 11 12 13 14 15 16 17 18 19 1a 1b 1c 1d 1e 1f \n") == 0);
    CHECK(answer("Resp message, len = 1000, data:\n00\n") == 0);
}

static void test_no_answer(void)
{
    static const char *const none[] = {
        "", "\n", SENT_STOP, SENT_STOP RESP, SENT_STOP RESP "\n", SENT_STOP RESP "  \n",
        SENT_STOP RESP "  00 ",                            /* the line did not end */
        SENT_STOP RESP "\n  00 \n",                        /* not the next line */
        SENT_STOP RESP DUSS "something else\n  00 \n",
        RESP "  0 \n", RESP "  000 \n", RESP "  0x00 \n", RESP "  0g \n", RESP "  g0 \n", RESP "  00: \n", RESP "  -0 \n",
        "Resp message, len = 0, data:\n  00 \n",
        "Resp message, len = , data:\n  00 \n",
        "Resp message, len = x, data:\n  00 \n",
        "Resp message, len = -1, data:\n  00 \n",
        "Resp message, len = 1\n  00 \n",
        "Resp message, len = 1, data: none\n  00 \n",
        "Resp message, len = 1, data\n  00 \n",
        "Send message, len = 1, data:\n  00 \n",
        "No Resp message, len = 1, data:\n  00 \n",        /* the line must begin with it */
        "  00 \n" RESP,
    };
    for (size_t i = 0; i < sizeof none / sizeof *none; i++) CHECK(answer(none[i]) == -1);
    CHECK(in_pieces(RESP "  00\0 \n", sizeof RESP "  00\0 \n" - 1, 7) == -1);
}

static void test_answer_among_other_output(void)
{
    enum { MANY = 200 * 1024 };
    static char big[2 * MANY + 200];
    CHECK(answer(BEFORE RESP "  00 \n" BEFORE "  03 \n") == 0);
    CHECK(answer(BEFORE RESP "  05 \n" BEFORE "  00 \n") == 5);
    CHECK(answer(RESP RESP "  00 \n") == 0);
    /* of several answers the one that is not 00 counts */
    CHECK(answer(RESP "  00 \n" RESP "  03 \n") == 3);
    CHECK(answer(RESP "  03 \n" RESP "  00 \n") == 3);
    CHECK(answer(RESP "  00 \n" RESP "  00 \n") == 0);

    for (int lines = 0; lines <= 1; lines++) { /* one endless line, then lines of 80 */
        memset(big, 'x', sizeof big);
        for (size_t i = 79; lines && i < sizeof big; i += 80) big[i] = '\n';
        memcpy(big + MANY, "\n" RESP "  00 \n", sizeof RESP "  00 \n");
        CHECK(in_pieces(big, sizeof big, 4096) == 0);
        CHECK(in_pieces(big, sizeof big, 1) == 0);
        CHECK(in_pieces(big, MANY, 4096) == -1);
        if (lines) break;
        big[MANY] = 'x'; /* the same words at the end of the endless line */
        CHECK(in_pieces(big, sizeof big, 4096) == -1);
    }
}

static void test_answered(void)
{
    struct head_answer a;
    head_answer_init(&a);
    CHECK(!head_answered(0, &a)); /* exit code 0 alone says nothing */
    head_answer_add(&a, RESP "  00 \n", strlen(RESP "  00 \n"));
    CHECK(head_answered(0, &a));
    CHECK(!head_answered(1, &a) && !head_answered(-1, &a) && !head_answered(128 + 9, &a));
    head_answer_init(&a); /* nothing stays from the command before */
    CHECK(!head_answered(0, &a));
    for (int b = 1; b < 256; b++) {
        a.byte = b;
        CHECK(!head_answered(0, &a));
    }
}

int main(void)
{
    test_parse();
    test_record();
    test_nothing_without_a_pc();
    test_one_command_at_a_time();
    test_silent_pc();
    test_connection_closed();
    test_new_pc_replaces_the_old_one();
    test_no_data();
    test_messages_keep_it_running();
    test_start_refused();
    test_failed_stop();
    test_answer_as_recorded();
    test_answer_bytes();
    test_no_answer();
    test_answer_among_other_output();
    test_answered();
    puts("n3_head: ok");
    return 0;
}
