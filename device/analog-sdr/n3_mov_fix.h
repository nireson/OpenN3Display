/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Right speed for a finished clip of DJI's recorder.
 *
 * DJI's muxer calls the 59.94 Hz picture 50 fps and rounds every gap to whole
 * frames, so a 60 s clip plays for 75 s. Here every picture gets the same length
 * and the timescale is set so that all of them together last as long as the
 * recording did. Only numbers change, never the size of a box, so the picture
 * data and all offsets stay as they are. Pictures that DJI lost are therefore
 * spread over the whole clip; there is no sound that could drift against it.
 *
 * Anything that is not exactly the file we know is left alone: it plays too
 * slowly, but it plays. */
#ifndef N3_MOV_FIX_H
#define N3_MOV_FIX_H
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32 /* host tests only */
#include <io.h>
#define mov_fix_seek _lseeki64
#define mov_fix_sync _commit
#define MOV_FIX_FLAGS O_BINARY
#else
#define mov_fix_seek lseek
#define mov_fix_sync fdatasync
#define MOV_FIX_FLAGS (O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
#endif

#define MOV_FIX_READ (4u << 20) /* enough of the moov for more than 3 h */
#define MOV_FIX_DELTA 1000u     /* length of one picture in timescale units */
#define MOV_FIX_DJI 50000u      /* DJI's timescale: with it that is 50 pictures a second */
#define MOV_FIX_MARK_AT 80      /* 44, where our MP4 has it, is DJI's pointer to its preview picture */

typedef struct {
    uint32_t at, end; /* payload of a box, from the start of the moov */
} mov_box;

static uint32_t mov_get(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void mov_put(uint8_t *p, uint32_t v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}
static int mov_read(int fd, uint64_t at, uint8_t *p, size_t n) {
    if (mov_fix_seek(fd, (int64_t)at, SEEK_SET) < 0)
        return -1;
    while (n) {
        int got = (int)read(fd, p, n);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return -1;
        p += got;
        n -= (size_t)got;
    }
    return 0;
}
static int mov_write(int fd, uint64_t at, const uint8_t *p, size_t n) {
    if (mov_fix_seek(fd, (int64_t)at, SEEK_SET) < 0)
        return -1;
    while (n) {
        int put = (int)write(fd, p, n);
        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return -1;
        p += put;
        n -= (size_t)put;
    }
    return 0;
}
/* How many children of this type `in` has, -1 if a child does not fit; *out is the last one. */
static int mov_child(const uint8_t *b, uint32_t have, mov_box in, const char *type, mov_box *out) {
    int found = 0;
    for (uint32_t at = in.at, n; at < in.end; at += n) {
        if (in.end - at < 8 || at > have - 8)
            return -1;
        n = mov_get(b + at);
        if (n < 8 || n > in.end - at)
            return -1;
        if (!memcmp(b + at + 4, type, 4)) {
            *out = (mov_box){at + 8, at + n};
            found++;
        }
    }
    return found;
}
/* The only child of this type, version 0, with its first `need` bytes in memory. */
static int mov_one(const uint8_t *b, uint32_t have, mov_box in, const char *type, uint32_t need, mov_box *out) {
    return mov_child(b, have, in, type, out) == 1 && out->end - out->at >= need && out->at <= have - 8 &&
           need <= have - out->at && (!need || !b[out->at]);
}
/* The PC's clip list knows our clips by this mark. The place is unused in DJI's head. */
static void mov_mark(int fd) {
    static const char mark[] = "OpenN3Display", none[sizeof mark - 1];
    uint8_t h[MOV_FIX_MARK_AT + sizeof none];
    if (mov_read(fd, 0, h, sizeof h) || memcmp(h, "\0\0\0\x14" "ftypqt  ", 12) ||
        memcmp(h + 20, "\0\0\0\x08" "wide" "\0\0\x01\xdc" "free", 16) || memcmp(h + MOV_FIX_MARK_AT, none, sizeof none))
        return;
    if (!mov_write(fd, MOV_FIX_MARK_AT, (const uint8_t *)mark, sizeof none))
        mov_fix_sync(fd);
}
/* The one moov of the file; 0 if there is none (the recording was cut off) or more than one. */
static int mov_find(int fd, uint64_t *pos, uint32_t *size) {
    int64_t len = mov_fix_seek(fd, 0, SEEK_END);
    uint64_t end = len < 0 ? 0 : (uint64_t)len, at = 0, n;
    int found = 0;
    for (int i = 0; i < 64 && end - at >= 16; ++i, at += n) {
        uint8_t h[16];
        if (mov_read(fd, at, h, sizeof h))
            return 0;
        n = mov_get(h);
        if (n == 1) /* 64-bit size: an mdat of 4 GB or more */
            n = (uint64_t)mov_get(h + 8) << 32 | mov_get(h + 12);
        if (n < 8 || n > end - at)
            break;
        if (!memcmp(h + 4, "moov", 4)) {
            if (n > UINT32_MAX || mov_get(h) == 1)
                return 0;
            *pos = at;
            *size = (uint32_t)n;
            found++;
        }
    }
    return found == 1;
}
static int mov_retime(int fd, uint64_t clip_ms) {
    uint64_t moov = 0;
    uint32_t size = 0;
    if (!mov_find(fd, &moov, &size) || size < 16)
        return 0;
    uint32_t have = size < MOV_FIX_READ ? size : MOV_FIX_READ;
    uint8_t *b = malloc(have);
    int done = 0;
    if (!b || mov_read(fd, moov, b, have))
        goto out;
    mov_box all = {8, size}, trak, edts, mdia, minf, stbl, mvhd, tkhd, elst, mdhd, hdlr, stts, stsz, ctts;
    if (!mov_one(b, have, all, "mvhd", 20, &mvhd) || !mov_one(b, have, all, "trak", 0, &trak) ||
        !mov_one(b, have, trak, "tkhd", 24, &tkhd) || !mov_one(b, have, trak, "edts", 0, &edts) ||
        !mov_one(b, have, edts, "elst", 20, &elst) || !mov_one(b, have, trak, "mdia", 0, &mdia) ||
        !mov_one(b, have, mdia, "mdhd", 20, &mdhd) || !mov_one(b, have, mdia, "hdlr", 12, &hdlr) ||
        !mov_one(b, have, mdia, "minf", 0, &minf) || !mov_one(b, have, minf, "stbl", 0, &stbl) ||
        !mov_one(b, have, stbl, "stts", 8, &stts) || !mov_one(b, have, stbl, "stsz", 12, &stsz) ||
        mov_child(b, have, stbl, "ctts", &ctts) || memcmp(b + hdlr.at + 8, "vide", 4) ||
        mov_get(b + elst.at + 4) != 1 || mov_get(b + elst.at + 12)) /* one edit, from the first picture */
        goto out;
    uint32_t entries = mov_get(b + stts.at + 4), samples = mov_get(b + stsz.at + 8), table = stts.end - stts.at;
    if (!samples || samples > UINT32_MAX / MOV_FIX_DELTA || stts.end > have || (uint64_t)entries * 8 + 8 != table)
        goto out;
    uint64_t sum = 0, ticks = 0;
    int even = 1;
    for (uint32_t i = stts.at + 8; i < stts.end; i += 8) {
        sum += mov_get(b + i);
        ticks += (uint64_t)mov_get(b + i) * mov_get(b + i + 4);
        even &= mov_get(b + i + 4) == MOV_FIX_DELTA;
        mov_put(b + i + 4, MOV_FIX_DELTA);
    }
    if (sum != samples)
        goto out;
    /* DJI writes one picture per LCD refresh, so a clip cannot be shorter than its pictures at
     * 59.94 Hz. Longer means lost pictures: a 6 s clip lost 14 % while our menu was open. It cannot
     * be longer than DJI's own times say, they are always too slow. A little shorter only means that
     * the length was read up to a second before the end. Any other length is not the one of this clip. */
    uint32_t span = samples * MOV_FIX_DELTA, scale = mov_get(b + mdhd.at + 12);
    uint64_t least = (uint64_t)samples * 1001 / 60, most = scale ? ticks * 1000 / scale : 0;
    if (even && scale != MOV_FIX_DJI && mov_get(b + mvhd.at + 12) == scale && mov_get(b + mvhd.at + 16) == span &&
        mov_get(b + tkhd.at + 20) == span && mov_get(b + elst.at + 8) == span && mov_get(b + mdhd.at + 16) == span &&
        most + 1 >= least) {
        done = 1; /* repaired before */
        goto out;
    }
    if (!clip_ms || clip_ms > most + 1 || clip_ms + 1000 + least / 100 < least)
        goto out;
    uint64_t ms = clip_ms > least ? clip_ms : least;
    scale = (uint32_t)((samples * 1000000ull + ms / 2) / ms);
    if (!scale)
        goto out;
    mov_put(b + mdhd.at + 12, scale);
    mov_put(b + mdhd.at + 16, span);
    mov_put(b + mvhd.at + 12, scale);
    mov_put(b + mvhd.at + 16, span);
    mov_put(b + tkhd.at + 20, span);
    mov_put(b + elst.at + 8, span);
    /* The card may fail after any of these. In this order the edit list is never shorter than the
     * pictures, so a half repaired clip has the wrong speed but still shows all of them. */
    done = !mov_write(fd, moov + stts.at, b + stts.at, table) && !mov_fix_sync(fd) &&
           !mov_write(fd, moov + mdhd.at + 12, b + mdhd.at + 12, 8) &&
           !mov_write(fd, moov + mvhd.at + 12, b + mvhd.at + 12, 8) &&
           !mov_write(fd, moov + tkhd.at + 20, b + tkhd.at + 20, 4) &&
           !mov_write(fd, moov + elst.at + 8, b + elst.at + 8, 4) && !mov_fix_sync(fd);
out:
    free(b);
    return done;
}
/* Only for a clip that DJI's recorder has closed. clip_ms: its length as the recorder reported it.
 * 1 repaired (now or by an earlier run), 0 left alone, -1 no such file (errno). */
static int mov_fix_file(const char *path, uint64_t clip_ms) {
    struct stat st;
    int fd = open(path, O_RDWR | MOV_FIX_FLAGS);
    if (fd < 0)
        return -1;
    int done = -1, why = EINVAL; /* a folder or a device */
    if (fstat(fd, &st))
        why = errno;
    else if (S_ISREG(st.st_mode)) {
        done = mov_retime(fd, clip_ms);
        mov_mark(fd);
    }
    close(fd);
    if (done < 0)
        errno = why;
    return done;
}
#endif
