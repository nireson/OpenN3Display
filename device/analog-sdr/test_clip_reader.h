/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reads the MP4 clips that n3_mp4.h writes. For the tests only. */
#include "n3_mp4.h"
#define REPLAY_MAX_DELAY 3000000u
/* Offset of the moov box (0 if there is none) and its size. Reads both
 * layouts: moov at 28 (single-moov builds) or behind the free selector. */
static long mp4_locate(FILE *f, uint32_t *size) {
    uint8_t h[8];
    long at = 28;
    for (int hop = 0; hop < 2; hop++) {
        if (fseek(f, at, SEEK_SET) || fread(h, 1, 8, f) != 8)
            return 0;
        uint32_t n = mp4_be(h);
        if (!memcmp(h + 4, "moov", 4)) {
            if (n < 8 || n > MP4_FRONT)
                return 0;
            *size = n;
            return at;
        }
        if (hop || memcmp(h + 4, "free", 4) || n < 8 || at + n >= (long)MP4_FRONT)
            return 0;
        at += n;
    }
    return 0;
}
typedef struct {
    FILE *f;
    unsigned frames, index, timescale;
    uint8_t *meta, *sizes, *timing;
    uint8_t *sync; /* MP4: key picture numbers */
    unsigned keys;
    uint8_t config[528];
    unsigned config_size;
} replay;
static unsigned read_be(const uint8_t *p) {
    return ((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}
static int replay_open(replay *r, FILE *f) {
    uint8_t h[240];
    *r = (replay){.f = f};
    if (fread(h, 1, sizeof h, f) != sizeof h)
        return 0;
    /* moov at 28 (older builds) or behind the checkpoint selector (n3_mp4.h). A clip
     * cut by a power loss plays up to its last checkpoint. */
    uint32_t bytes = 0;
    long at = memcmp(h + 4, "ftypisom", 8) ? 0 : mp4_locate(f, &bytes);
    if (!at || bytes < 256 || bytes > MP4_FRONT)
        return 0;
    r->meta = malloc(bytes);
    if (!r->meta || fseek(f, at, SEEK_SET) || fread(r->meta, 1, bytes, f) != bytes)
        return 0;
    uint8_t *p = r->meta, *end = p + bytes;
    /* Descend the single video track. Reject foreign sample layouts. */
    const char *path[] = {"moov", "trak", "mdia", "minf", "stbl"};
    r->timescale = 1000; /* builds before n3_mp4.h's 90 kHz clips */
    for (unsigned i = 0; i < 5; i++) {
        while (end - p >= 8 && memcmp(p + 4, path[i], 4)) {
            unsigned n = read_be(p);
            if (n < 8 || n > end - p)
                return 0;
            if (i == 3 && !memcmp(p + 4, "mdhd", 4) && n >= 24 && !p[8])
                r->timescale = read_be(p + 20);
            p += n;
        }
        if (end - p < 8 || read_be(p) < 8 || read_be(p) > end - p)
            return 0;
        end = p + read_be(p);
        p += 8;
    }
    unsigned times = 0, data = 0;
    if (!r->timescale || r->timescale > 1000000)
        return 0;
    while (end - p >= 8) {
        unsigned n = read_be(p);
        if (n < 8 || n > end - p)
            return 0;
        if (!memcmp(p + 4, "stsz", 4)) {
            if (n < 20 || read_be(p + 12))
                return 0;
            r->frames = read_be(p + 16);
            if (!r->frames || r->frames > MP4_MAX || n != 20 + 4 * r->frames)
                return 0;
            r->sizes = p + 20;
        } else if (!memcmp(p + 4, "stts", 4)) {
            if (n < 16)
                return 0;
            times = read_be(p + 12);
            if (!times || times > MP4_MAX || n != 16 + times * 8)
                return 0;
            r->timing = p + 16;
        } else if (!memcmp(p + 4, "stco", 4)) {
            if (n != 20 || read_be(p + 12) != 1)
                return 0;
            data = read_be(p + 16);
        } else if (!memcmp(p + 4, "stss", 4)) {
            if (n < 16 || (r->keys = read_be(p + 12)) > MP4_MAX || n != 16 + 4 * r->keys)
                return 0;
            r->sync = p + 16;
        } else if (!memcmp(p + 4, "stsd", 4)) {
            if (n < 120 || memcmp(p + 20, "avc1", 4) || memcmp(p + 106, "avcC", 4))
                return 0;
            unsigned a = 116;
            r->config_size = 0;
            for (int j = 0; j < 2; j++) {
                if (a + 2 > n)
                    return 0;
                unsigned len = (p[a] << 8) | p[a + 1];
                a += 2;
                if (!len || len > 255 || a + len > n || (p[a] & 31) != 7 + j)
                    return 0;
                memcpy(r->config + r->config_size, "\0\0\0\1", 4);
                r->config_size += 4;
                memcpy(r->config + r->config_size, p + a, len);
                r->config_size += len;
                a += len + 1;
            }
        }
        p += n;
    }
    return r->frames && times == r->frames && r->config_size && data >= 36 &&
           !fseek(f, (long)data, SEEK_SET);
}
/* How long MP4 picture i is shown, 0 if its entry is bad. A long capture gap (scan, retune, radio
 * recovery) is real time in the clip; the player waits at most 3 s on it. */
static unsigned replay_us(const replay *r, unsigned i) {
    uint64_t ticks = read_be(r->timing + i * 8 + 4), us = ticks * 1000000u / r->timescale;
    return !ticks ? 0 : us > REPLAY_MAX_DELAY ? REPLAY_MAX_DELAY : us ? (unsigned)us : 1;
}
static int replay_next(replay *r, uint8_t *dst, unsigned cap, unsigned *delay) {
    if (r->index >= r->frames)
        return 0;
    unsigned i = r->index++;
    unsigned n = read_be(r->sizes + i * 4), skip = i ? 0 : r->config_size;
    *delay = replay_us(r, i);
    if (!*delay || n < 5 || skip > cap || n > cap - skip)
        return -1;
    memcpy(dst, r->config, skip);
    dst += skip;
    if (fread(dst, 1, n, r->f) != n)
        return -1;
    for (unsigned a = 0; a < n;) {
        if (n - a < 5)
            return -1;
        unsigned len = read_be(dst + a);
        if (!len || len > n - a - 4)
            return -1;
        memcpy(dst + a, "\0\0\0\1", 4);
        a += 4 + len;
    }
    return n + skip;
}
static void replay_free(replay *r) {
    free(r->meta);
    r->meta = NULL;
}
