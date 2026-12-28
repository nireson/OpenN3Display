/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_head.h - the rules of the head tracking reader (n3_head_rx): which of DJI's orientation messages count, what the
 * PC gets, when the orientation stream is started and stopped, and what counts as DJI's answer to that.
 *
 * The stream must never be left on: without a listener it writes about 300 error lines a second to /blackbox. So it runs
 * only while a PC is connected, and once a start was sent, a stop is owed until one is answered.
 *
 * No system calls and no globals: the program passes in what happened and the time (monotonic milliseconds). Host-tested
 * by test_n3_head.c (tests/test_analog_native.py, suite head). Our own code: no receiver or radio sources. */
#ifndef N3_HEAD_H
#define N3_HEAD_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HEAD_MSG_LEN 50
#define HEAD_RECORD_LEN 32
#define HEAD_RECORD_VERSION 1

enum { HEAD_KIND_POSE = 1, HEAD_KIND_STATUS = 2 };
/* In the counter field of a status record. The program sends the first two itself, head_ctl_tick gives the others. */
enum { HEAD_READY = 0, HEAD_BUSY = 1, HEAD_NO_DATA = 2, HEAD_REFUSED = 3 };

#define HEAD_PC_SILENT_MS 3000   /* the PC sends a byte every second */
#define HEAD_EXIT_MS 10000       /* after the last PC left */
#define HEAD_RETRY_MS 2000       /* from the last message or finished start to the next start */
#define HEAD_RETRY_SLOW_MS 10000 /* the same after HEAD_TRIES without success */
#define HEAD_TRIES 3             /* restarts without data, refused starts, failed stops */

struct head_pose { uint32_t seq, us; float q[4]; }; /* q = w, x, y, z */

/* 1 and *out filled for a good orientation message, else 0. Goggles and PC are both little-endian. */
static inline int head_parse(const uint8_t *m, size_t n, struct head_pose *out)
{
    static const uint8_t magic[4] = {0x21, 0x12, 0xad, 0xde}, cmd[4] = {0x32, 0x00, 0x15, 0x00};
    uint32_t len;
    float q[4];
    if (n != HEAD_MSG_LEN || memcmp(m, magic, 4) != 0 || memcmp(m + 16, cmd, 4) != 0) return 0;
    memcpy(&len, m + 20, 4);
    if (len != HEAD_MSG_LEN - 24) return 0;
    memcpy(q, m + 24, sizeof q);
    double sq = 0;
    for (int i = 0; i < 4; i++) sq += (double)q[i] * q[i];
    if (!(sq >= 0.98 && sq <= 1.02)) return 0; /* written so that NaN and infinity fail as well */
    memcpy(&out->seq, m + 12, 4);
    memcpy(&out->us, m + 40, 4);
    memcpy(out->q, q, sizeof q);
    return 1;
}

/* One record for the PC, "<4sHHII4f". */
static inline void head_record(uint8_t out[HEAD_RECORD_LEN], uint16_t kind, uint32_t counter, uint32_t us, const float q[4])
{
    const uint16_t version = HEAD_RECORD_VERSION;
    memcpy(out, "N3HT", 4);
    memcpy(out + 4, &version, 2);
    memcpy(out + 6, &kind, 2);
    memcpy(out + 8, &counter, 4);
    memcpy(out + 12, &us, 4);
    memcpy(out + 16, q, 16);
}

enum head_act { HEAD_NONE, HEAD_START, HEAD_STOP, HEAD_EXIT };

struct head_ctl {
    int pc;             /* a PC is connected and not silent */
    int64_t ping_at;    /* its last byte */
    int64_t gone_at;    /* when the last PC left, or the program's start */
    enum head_act cmd;  /* the start or stop under way, else HEAD_NONE */
    int stop_owed;      /* a start was sent and no stop has been answered since */
    int on;             /* a start was answered and no stop sent since */
    int start_now;      /* a PC came and the stream isn't on: don't wait for the retry time */
    int64_t since;      /* last message or finished start: the retry time counts from here */
    int restarts;       /* starts without a message while it was on */
    int refused;        /* starts that failed */
    int told_no_data, told_refused; /* each status goes out once */
    int stop_fails;     /* since the last start */
    int64_t stop_at;    /* when the last stop failed */
};

static inline void head_ctl_init(struct head_ctl *c, int64_t now)
{
    memset(c, 0, sizeof *c);
    c->gone_at = now;
}

static inline void head_ctl_new_count(struct head_ctl *c)
{
    c->restarts = c->refused = 0;
    c->told_no_data = c->told_refused = 0;
}

/* A PC came (also in place of another one) or left. */
static inline void head_ctl_pc(struct head_ctl *c, int64_t now, int connected)
{
    if (connected) {
        c->pc = 1;
        c->ping_at = now;
        c->start_now = !c->on && c->cmd != HEAD_START;
        head_ctl_new_count(c);
    } else if (c->pc) { /* one that went silent has already left */
        c->pc = 0;
        c->gone_at = now;
    }
}

/* A byte from the PC. One that counts as gone must connect again. */
static inline void head_ctl_ping(struct head_ctl *c, int64_t now)
{
    if (c->pc) c->ping_at = now;
}

/* A good pose arrived. */
static inline void head_ctl_msg(struct head_ctl *c, int64_t now)
{
    c->since = now;
    head_ctl_new_count(c);
}

/* The start or stop that head_ctl_tick asked for has finished; ok = it was answered with success. Any other command is
 * ignored: a stop that nobody asked for must not clear the one still owed. */
static inline void head_ctl_done(struct head_ctl *c, int64_t now, enum head_act cmd, int ok)
{
    if (cmd == HEAD_NONE || cmd != c->cmd) return;
    c->cmd = HEAD_NONE;
    if (cmd == HEAD_START) {
        c->since = now;
        if (!ok) c->refused++;
        else if (c->on) c->restarts++;
        else c->on = 1;
    } else if (ok) {
        c->stop_owed = 0;
    } else {
        c->stop_fails++;
        c->stop_at = now;
    }
}

/* Pause after failed stop number `attempt` (from 1): two quick repeats, then every 10 s for a minute, then every minute. */
static inline int64_t head_stop_wait(int attempt)
{
    return attempt <= 2 ? 1000 : attempt <= 8 ? 10000 : 60000;
}

/* What to do now. *status is -1 or a code to send to the PC. After HEAD_START or HEAD_STOP nothing else comes until
 * head_ctl_done. HEAD_EXIT with a stop still owed means that this process gave up and its parent goes on. */
static inline enum head_act head_ctl_tick(struct head_ctl *c, int64_t now, int *status)
{
    *status = -1;
    if (c->pc && now - c->ping_at >= HEAD_PC_SILENT_MS) head_ctl_pc(c, c->ping_at + HEAD_PC_SILENT_MS, 0);
    if (c->cmd != HEAD_NONE) return HEAD_NONE;

    if (c->pc) {
        const int slow = c->restarts >= HEAD_TRIES || c->refused >= HEAD_TRIES;
        if (c->start_now || now - c->since >= (slow ? HEAD_RETRY_SLOW_MS : HEAD_RETRY_MS)) {
            c->start_now = 0;
            c->stop_owed = 1;
            c->stop_fails = 0;
            return c->cmd = HEAD_START;
        }
        if (c->refused >= HEAD_TRIES && !c->told_refused) {
            c->told_refused = 1;
            *status = HEAD_REFUSED;
        } else if (c->restarts >= HEAD_TRIES && !c->told_no_data && now - c->since >= HEAD_RETRY_MS) {
            c->told_no_data = 1;
            *status = HEAD_NO_DATA;
        }
        return HEAD_NONE;
    }

    if (c->stop_owed) {
        if (c->stop_fails >= HEAD_TRIES) return HEAD_EXIT;
        if (c->stop_fails && now - c->stop_at < head_stop_wait(c->stop_fails)) return HEAD_NONE;
        c->on = 0;
        return c->cmd = HEAD_STOP;
    }
    return now - c->gone_at >= HEAD_EXIT_MS ? HEAD_EXIT : HEAD_NONE;
}

/* DJI's answer in what dji_mb_ctrl prints. Its exit code is 0 for a refused command too (measured on goggles,
 * 2026-12-28). Only these two lines, after about 35 others, tell: 00 is done, anything else is refused.
 *   Resp message, len = 1, data:
 *     00
 * The output comes in pieces of any size, and there may be far more of it than today. */
struct head_answer {
    char line[48]; /* the line so far, of a longer one only the beginning */
    size_t len;
    int data_next; /* the next line holds the answer's data */
    int byte;      /* the first byte of the data, -1: no answer */
};

static inline void head_answer_init(struct head_answer *a)
{
    memset(a, 0, sizeof *a);
    a->byte = -1;
}

static inline int head_hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* A whole line. Only text of exactly this form is an answer: a stop wrongly taken for answered leaves the stream on. */
static inline void head_answer_line(struct head_answer *a)
{
    static const char begin[] = "Resp message, len = ", end[] = ", data:";
    const char *p = a->line;
    a->line[a->len] = 0;
    if (a->data_next) {
        p += strspn(p, " ");
        const int hi = head_hex(p[0]), lo = hi < 0 ? -1 : head_hex(p[1]);
        /* Should there be several answers, one that isn't 00 stays. */
        if (lo >= 0 && (p[2] == 0 || p[2] == ' ' || p[2] == '\r') && a->byte <= 0) a->byte = hi * 16 + lo;
        p = a->line;
    }
    a->data_next = 0;
    if (strncmp(p, begin, sizeof begin - 1) != 0) return;
    p += sizeof begin - 1;
    if (p[0] < '1' || p[0] > '9') return; /* no data */
    p += strspn(p, "0123456789");
    if (strncmp(p, end, sizeof end - 1) != 0) return;
    p += sizeof end - 1;
    a->data_next = p[strspn(p, " \r")] == 0;
}

/* The next piece of the output. */
static inline void head_answer_add(struct head_answer *a, const char *text, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (text[i] == '\n') {
            head_answer_line(a);
            a->len = 0;
        } else if (a->len < sizeof a->line - 1) {
            a->line[a->len++] = text[i] ? text[i] : '?';
        }
    }
}

/* 1 when DJI did what the finished command asked for. */
static inline int head_answered(int exit_code, const struct head_answer *a)
{
    return exit_code == 0 && a->byte == 0;
}

#endif /* N3_HEAD_H */
