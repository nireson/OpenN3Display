/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of n3_mov_fix.h on clips built here in memory, in the layout DJI's recorder writes
 * (ftyp, wide, free with the preview pointer, mdat, moov). The file calls go to doubles, so a card
 * can fail at any write and an mdat can be larger than 4 GB without using the disk.
 * "test_n3_mov_fix <file> <ms>" repairs a real file instead. Run by tests/test_n3_mov_fix.py. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#endif

#define CHECK(c)                                                  \
    do {                                                          \
        if (!(c)) {                                               \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c);   \
            exit(1);                                              \
        }                                                         \
    } while (0)

/* ---- the card ---- */
#define CARD_FD 77
static struct {
    int on;
    uint8_t *b;
    uint64_t n;             /* bytes kept in b */
    uint64_t hole_at, hole; /* zeros in the file that are not kept in b */
    uint64_t pos, nread;
    int writes, syncs;
    int64_t room;           /* the card fails after this many written bytes, -1 never */
    int no_seek, no_read;   /* it fails there */
    int no_big_read;        /* only the index as a whole cannot be read; the check before it reads it in pieces */
    int no_sync;            /* this sync fails, 0 none */
    struct stat st;         /* what fstat says besides the kind */
} card;

static int64_t card_seek(int fd, int64_t off, int from) {
    if (!card.on)
#ifdef _WIN32
        return _lseeki64(fd, off, from);
#else
        return lseek(fd, off, from);
#endif
    if (card.no_seek) {
        errno = EIO;
        return -1;
    }
    card.pos = from == SEEK_END ? card.n + card.hole + (uint64_t)off : (uint64_t)off;
    return (int64_t)card.pos;
}
static uint8_t *card_at(uint64_t pos) {
    if (pos >= card.hole_at && pos < card.hole_at + card.hole)
        return NULL;
    pos -= pos >= card.hole_at ? card.hole : 0;
    return pos < card.n ? card.b + pos : NULL;
}
static int card_read(int fd, void *p, size_t n) {
    if (!card.on)
        return (int)read(fd, p, (unsigned)n);
    if (card.no_read) {
        errno = EACCES;
        return -1;
    }
    if (card.no_big_read && n > 4096) { /* MOV_FIX_PIECE */
        errno = EIO;
        return -1;
    }
    static int again;
    if (++again % 5 == 0) { /* a signal, and short reads below */
        errno = EINTR;
        return -1;
    }
    size_t i = 0;
    for (; i < n && i < 100000 && card.pos < card.n + card.hole; ++i, ++card.pos) {
        uint8_t *from = card_at(card.pos);
        ((uint8_t *)p)[i] = from ? *from : 0;
    }
    card.nread += i;
    return (int)i;
}
static int card_write(int fd, const void *p, size_t n) {
    if (!card.on)
        return (int)write(fd, p, (unsigned)n);
    card.writes++;
    if (card.room == 0) {
        errno = EIO;
        return -1;
    }
    size_t i = 0;
    for (; i < n && card.room; ++i, ++card.pos, card.room -= card.room > 0) {
        uint8_t *to = card_at(card.pos);
        CHECK(to); /* never into the pictures of the hole, never past the end */
        *to = ((const uint8_t *)p)[i];
    }
    return (int)i;
}
static int card_open(const char *path, int flags) {
    return card.on ? strcmp(path, "clip.mov") ? -1 : CARD_FD : open(path, flags);
}
static int card_fstat(int fd, struct stat *st) {
    if (!card.on)
        return fstat(fd, st);
    *st = card.st;
    st->st_mode = S_IFREG;
    return 0;
}
static int card_close(int fd) {
    return card.on ? 0 : close(fd);
}
static int card_sync(int fd) {
    if (!card.on)
#ifdef _WIN32
        return _commit(fd);
#else
        return fdatasync(fd);
#endif
    card.syncs++;
    if (card.room && card.syncs != card.no_sync)
        return 0;
    errno = EIO;
    return -1;
}
#define open(path, flags) card_open(path, flags)
#define close(fd) card_close(fd)
#define read(fd, p, n) card_read(fd, p, n)
#define write(fd, p, n) card_write(fd, p, n)
#define fstat(fd, st) card_fstat(fd, st)
#define lseek(fd, off, from) card_seek(fd, off, from)
#define _lseeki64(fd, off, from) card_seek(fd, off, from)
#define fdatasync(fd) card_sync(fd)
#define _commit(fd) card_sync(fd)
#include "n3_mov_fix.h"

/* ---- a clip as DJI writes it ---- */
static struct shape {
    unsigned entries, samples;                          /* of the stts */
    int ctts, traks, front, moovs, big, edits, elst_at; /* front: moov before the mdat */
    const char *handler, *v1;                           /* v1: this box has version 1 */
    uint32_t extra;                                     /* bytes of a box between stts and stsz */
    int co64;                                           /* 64-bit places of the chunks; always with big */
    uint32_t same;                                      /* every picture has this many bytes: the stsz has no table */
    unsigned descs, desc;                               /* sample descriptions, and bytes of each; 0: one, of 154 */
} dji = {.entries = 297, .samples = 3585, .traks = 1, .moovs = 1, .edits = 1, .handler = "vide"};

static uint8_t file[24u << 20], before[sizeof file];
static uint64_t len;
static uint64_t f_moov, f_mdat, f_mvhd, f_tkhd, f_elst, f_mdhd, f_stsd, f_stts, f_stsz, f_stsc, f_extra; /* places in file[] */
static uint64_t f_stco[4]; /* or co64; one for each trak */
static int n_stco;
static uint64_t data_at;    /* where the first picture is, as the file counts */
static uint64_t sizes[128]; /* where every size field is */
static int nsizes;
/* The payload of an avcC as DJI's clips have it: 42 bytes, lengths of 4 bytes, one SPS (High, 1080p) and one PPS. */
enum { C_VERSION = 0, C_PROFILE = 1, C_WIDTH = 4, C_NSPS = 5, C_SPS_LEN = 6, C_SPS = 8, C_NPPS = 35, C_PPS_LEN = 36, C_PPS = 38 };
static const uint8_t avcc[42] = {1, 0x64, 0, 0x2a, 0xff, 0xe1, 0, 27,
                                 0x67, 0x64, 0x00, 0x2a, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5, 0xc0, 0x44, 0x00, 0x00, 0x03,
                                 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xf0, 0x3c, 0x60, 0xc6, 0x58,
                                 1, 0, 4, 0x68, 0xee, 0x3c, 0x80};
static const uint8_t *cfg = avcc; /* what make() writes there */
static unsigned ncfg = sizeof avcc;
static uint64_t f_avcc[64]; /* these payloads, one for each description */
static int n_avcc;

static void u32(uint32_t v) {
    mov_put(file + len, v);
    len += 4;
}
static void fill(unsigned n) {
    memset(file + len, 0, n);
    len += n;
}
static uint64_t box(const char *type) {
    sizes[nsizes++] = len;
    u32(0);
    memcpy(file + len, type, 4);
    len += 4;
    return len - 8;
}
static void end(uint64_t at) {
    mov_put(file + at, (uint32_t)(len - at));
}
static uint64_t full(const struct shape *s, const char *type) {
    uint64_t at = box(type);
    u32(s->v1 && !strcmp(s->v1, type) ? 1u << 24 : 0);
    return at;
}
/* DJI's pattern: runs of single frames, and single pictures it made two frames long. */
static unsigned run_of(const struct shape *s, unsigned i, unsigned left) {
    return i + 1 == s->entries ? left : i % 2 ? 1 : s->samples / ((s->entries + 1) / 2) - 1;
}
/* The pictures are small ones of 5 to 7 bytes, if they do not all have the same size: one NAL unit behind its length. As
 * DJI does it, they lie in chunks without a gap in between. */
enum { PER_CHUNK = 25 };
static uint32_t size_of(const struct shape *s, unsigned i) {
    return s->same ? s->same : 7 + i % 3;
}
static unsigned chunks_of(const struct shape *s) {
    return (s->samples + PER_CHUNK - 1) / PER_CHUNK;
}
static int is_wide(const struct shape *s) {
    return s->co64 || s->big;
}
static void u64(uint64_t v) {
    u32((uint32_t)(v >> 32)), u32((uint32_t)v);
}
/* Where chunk c is, the first one is 0. */
static uint64_t place_at(const struct shape *s, int table, unsigned c) {
    return f_stco[table] + 16 + (uint64_t)c * (is_wide(s) ? 8 : 4);
}
static void put_place(const struct shape *s, unsigned c, uint64_t where) {
    for (int i = 0; i < n_stco; ++i) {
        const uint64_t to = place_at(s, i, c);
        if (is_wide(s))
            mov_put(file + to, (uint32_t)(where >> 32));
        mov_put(file + to + (is_wide(s) ? 4 : 0), (uint32_t)where);
    }
}
/* A sample description. DJI's has 154 bytes: 86 that every video has, the avcC, and a colr. bytes: where it ends instead. */
static void avc1(unsigned bytes) {
    const uint64_t entry = box("avc1");
    fill(bytes < 86 ? bytes - 8 : 78);
    if (bytes >= 86) { /* VisualSampleEntry: data_ref_index=1, 1920x1080 */
        file[entry + 8 + 7] = 1;
        file[entry + 8 + 24] = 1920 >> 8, file[entry + 8 + 25] = 1920 & 0xff;
        file[entry + 8 + 26] = 1080 >> 8, file[entry + 8 + 27] = 1080 & 0xff;
    }
    if (bytes > 86) {
        const uint64_t a = box("avcC");
        CHECK(n_avcc < 64);
        f_avcc[n_avcc++] = len;
        memcpy(file + len, cfg, ncfg), len += ncfg, end(a);
    }
    if (bytes == 154) {
        const uint64_t a = box("colr");
        fill(10), end(a);
    }
    end(entry);
}
static void trak(const struct shape *s, uint32_t duration) {
    uint64_t t = box("trak"), a, m, n, st;
    const unsigned descs = s->descs ? s->descs : 1, desc = s->desc ? s->desc : 154;
    f_tkhd = a = full(s, "tkhd");
    u32(0xe7564b49), u32(0xe7564b49), u32(1), u32(0), u32(duration), fill(60), end(a);
    m = box("edts");
    f_elst = a = full(s, "elst");
    u32((uint32_t)s->edits);
    for (int i = 0; i < s->edits; ++i)
        u32(duration), u32((uint32_t)s->elst_at), u32(0x10000);
    end(a), end(m);
    a = box("tref"), fill(12), end(a);
    m = box("mdia");
    f_mdhd = a = full(s, "mdhd");
    if (s->v1 && !strcmp(s->v1, "mdhd"))
        u32(0), u32(0xe7564b49), u32(0), u32(0xe7564b49), u32(50000), u32(0), u32(duration), u32(0);
    else
        u32(0xe7564b49), u32(0xe7564b49), u32(50000), u32(duration), u32(0);
    end(a);
    a = full(s, "hdlr");
    memcpy(file + len, "mhlr", 4), memcpy(file + len + 4, s->handler, 4), len += 8, fill(25), end(a);
    n = box("minf");
    a = box("vmhd"), fill(12), end(a);
    st = box("stbl");
    f_stsd = a = full(s, "stsd");
    u32(descs);
    for (unsigned i = 0; i < descs; ++i)
        avc1(desc);
    end(a);
    f_stts = a = full(s, "stts");
    u32(s->entries);
    for (unsigned i = 0, left = s->samples; i < s->entries; ++i) {
        unsigned c = run_of(s, i, left);
        u32(c), u32(i % 2 ? 2000 : 1000);
        left -= c;
    }
    end(a);
    if (s->ctts)
        a = full(s, "ctts"), u32(1), u32(s->samples), u32(0), end(a);
    if (s->extra)
        f_extra = a = box("skip"), fill(s->extra), end(a);
    f_stsz = a = full(s, "stsz");
    u32(s->same), u32(s->samples);
    for (unsigned i = 0; !s->same && i < s->samples; ++i)
        u32(size_of(s, i));
    end(a);
    const unsigned chunks = chunks_of(s), last = s->samples % PER_CHUNK;
    f_stsc = a = full(s, "stsc");
    u32(!chunks ? 0 : last && chunks > 1 ? 2 : 1);
    if (chunks)
        u32(1), u32(chunks > 1 ? PER_CHUNK : s->samples), u32(1);
    if (last && chunks > 1)
        u32(chunks), u32(last), u32(1);
    end(a);
    CHECK(n_stco < 4);
    f_stco[n_stco++] = a = full(s, is_wide(s) ? "co64" : "stco");
    u32(chunks);
    for (unsigned i = 0; i < chunks; ++i) /* make() knows them later */
        if (is_wide(s))
            u64(0);
        else
            u32(0);
    end(a), end(st), end(n), end(m), end(t);
}
static void moov(const struct shape *s) {
    uint32_t duration = 0;
    for (unsigned i = 0, left = s->samples; i < s->entries; ++i) {
        unsigned c = run_of(s, i, left);
        duration += c * (i % 2 ? 2000 : 1000), left -= c;
    }
    uint64_t a, m = f_moov = box("moov");
    f_mvhd = a = full(s, "mvhd");
    if (s->v1 && !strcmp(s->v1, "mvhd"))
        u32(0), u32(0xe7564b49), u32(0), u32(0xe7564b49), u32(50000), u32(0), u32(duration), fill(80);
    else
        u32(0xe7564b49), u32(0xe7564b49), u32(50000), u32(duration), fill(80);
    end(a);
    for (int i = 0; i < s->traks; ++i)
        trak(s, duration);
    a = box("udta"), memset(file + len, 0xa5, 5000), len += 5000, end(a); /* the preview picture */
    end(m);
}
static void make(const struct shape *s) {
    len = 0, nsizes = 0, n_stco = 0, n_avcc = 0;
    free(card.b);
    memset(&card, 0, sizeof card);
    uint64_t a = box("ftyp");
    memcpy(file + len, "qt  \0\0\2\0qt  ", 12), len += 12, end(a);
    a = box("wide"), end(a);
    a = box("free");
    memcpy(file + len, "snal\0\0\0\0\x0a\x3d\x82\xa4\0\x08\x0a\x05", 16), len += 16, fill(452), end(a);
    if (s->front)
        moov(s);
    uint32_t bytes = 0; /* exactly the pictures, not one byte more */
    for (unsigned i = 0; i < s->samples; ++i)
        bytes += size_of(s, i);
    if (!bytes)
        bytes = 1000; /* data that no index names */
    f_mdat = box("mdat");
    if (s->big) {
        mov_put(file + f_mdat, 1);
        u32(1), u32(bytes + 16); /* 4 GB of something else, and then the pictures */
        card.hole_at = len, card.hole = 1ull << 32;
    }
    data_at = len + card.hole;
    for (unsigned i = 0; i < s->samples; ++i) {
        const uint32_t n = size_of(s, i);
        CHECK(n >= 5);
        u32(n - 4), file[len++] = 0x65; /* an IDR slice */
        for (uint32_t k = 5; k < n; ++k)
            file[len++] = k == 5 ? 0xb8 : (uint8_t)(k * 7 + i); /* first MB 0, I slice, PPS 0 */
    }
    if (!s->samples)
        fill(bytes);
    if (!s->big)
        end(f_mdat);
    if (!s->front)
        for (int i = 0; i < s->moovs; ++i)
            moov(s);
    uint64_t where = data_at;
    for (unsigned c = 0; c < chunks_of(s); ++c) {
        put_place(s, c, where);
        for (unsigned i = c * PER_CHUNK; i < s->samples && i < (c + 1) * PER_CHUNK; ++i)
            where += size_of(s, i);
    }
    memcpy(before, file, len);
    card.b = malloc(len);
    CHECK(card.b);
}
static int run(uint64_t ms, int64_t room) {
    memcpy(card.b, file, len);
    card.n = len, card.room = room, card.on = 1;
    card.writes = card.syncs = 0, card.nread = 0;
    int r = mov_fix_file("clip.mov", ms);
    memcpy(file, card.b, len);
    return r;
}
static uint32_t at(uint64_t place) {
    return mov_get(file + place);
}
static void mark(uint8_t *f) {
    memcpy(f + 80, "OpenN3Display", 13);
}
/* What the repair must give: before[] with only the times and the mark changed. */
static void expect(const struct shape *s, uint32_t scale) {
    uint32_t span = s->samples * 1000;
    mark(before);
    mov_put(before + f_mvhd + 20, scale), mov_put(before + f_mvhd + 24, span);
    mov_put(before + f_mdhd + 20, scale), mov_put(before + f_mdhd + 24, span);
    mov_put(before + f_tkhd + 28, span), mov_put(before + f_elst + 16, span);
    for (unsigned i = 0; i < s->entries; ++i)
        mov_put(before + f_stts + 20 + 8 * i, 1000);
    CHECK(!memcmp(before, file, len));
}
/* Nothing but the mark, and that only in a clip: DJI may still have any other file open. */
static void alone(int code) {
    if (code == MOV_FIX_VALID_UNCHANGED)
        mark(before);
    else
        CHECK(!card.writes && !card.syncs);
    CHECK(!memcmp(before, file, len));
}

static void test_repair(void) {
    make(&dji);
    CHECK(run(60284, -1) == 1);
    expect(&dji, 59469); /* 3585 pictures in 60.28 s */
    CHECK(card.nread < 200000);
    for (int i = 0; i < 3; ++i) { /* a second run writes nothing, whatever length it is told */
        CHECK(run((uint64_t[]){60284, 0, 62000}[i], -1) == 1);
        CHECK(card.writes == 0 && !memcmp(before, file, len));
    }
}
static void test_layouts(void) {
    struct shape s = dji;
    s.front = 1; /* moov before the pictures */
    make(&s);
    CHECK(run(60284, -1) == 1);
    expect(&s, 59469);
    s = dji, s.big = 1; /* 64-bit mdat */
    make(&s);
    CHECK(run(60284, -1) == 1);
    expect(&s, 59469);
    s = dji, s.entries = 1, s.samples = 1;
    make(&s);
    CHECK(run(16, -1) == 1);
    expect(&s, 62500);
    CHECK(run(16, -1) == 1 && card.writes == 0);
    s = dji, s.entries = 100000, s.samples = 660000; /* 3 h with many jumps */
    make(&s);
    CHECK(run(11100000, -1) == 1);
    expect(&s, 59459);
    CHECK(card.nread < 7u << 20); /* the index twice at most, and none of the pictures */
}
static void test_length_must_fit(void) {
    /* 3585 pictures at 59.94 Hz are 59809 ms, and DJI's own times say 74660 ms */
    static const struct {
        uint64_t ms;
        uint32_t scale;
    } t[] = {{0, 0}, {1, 0}, {58000, 0}, {59000, 59941}, {59809, 59941}, {65790, 54492}, {74660, 48018}, {74662, 0}, {120568, 0}, {UINT64_MAX, 0}, {UINT64_MAX - 900, 0}};
    for (unsigned i = 0; i < sizeof t / sizeof *t; ++i) {
        make(&dji);
        CHECK(run(t[i].ms, -1) == !!t[i].scale);
        if (t[i].scale)
            expect(&dji, t[i].scale);
        else
            alone(0);
    }
}
/* DJI_0068.MOV of 2026-12-27: 6 s, most of it with our menu open, 50 pictures lost. */
static void test_short_clip_with_many_lost(void) {
    struct shape s = dji;
    s.entries = 82, s.samples = 315;
    make(&s);
    CHECK(run(6092, -1) == 1);
    expect(&s, 51707);
    CHECK(run(6092, -1) == 1 && card.writes == 0);
    /* nothing lost at all: DJI's table is as even as ours, only its speed gives it away */
    s.entries = 1;
    make(&s);
    CHECK(run(5255, -1) == 1);
    expect(&s, 59943);
}
static void test_left_alone(void) {
    struct shape s[] = {dji, dji, dji, dji, dji, dji, dji, dji, dji, dji, dji, dji, dji, dji};
    int says[sizeof s / sizeof *s] = {0}; /* a clip that plays, only not one we know how to repair */
    int n = 0;
    s[n++].ctts = 1;
    s[n++].traks = 2;
    says[n] = MOV_FIX_INVALID, s[n++].traks = 0;
    says[n] = MOV_FIX_INVALID, s[n++].moovs = 2;
    says[n] = MOV_FIX_INCOMPLETE, s[n++].moovs = 0; /* power cut while recording */
    s[n++].edits = 2;
    s[n++].edits = 0;
    s[n++].elst_at = 2000;
    says[n] = MOV_FIX_INVALID, s[n++].handler = "soun";
    s[n++].v1 = "mvhd";
    s[n++].v1 = "tkhd";
    s[n++].v1 = "elst";
    s[n++].v1 = "mdhd";
    s[n++].extra = MOV_FIX_READ; /* the table of sizes is too far away */
    for (int i = 0; i < n; ++i) {
        make(&s[i]);
        CHECK(run(60284, -1) == says[i]);
        alone(says[i]);
        CHECK(card.nread < 5u << 20);
    }
}
/* file[] was changed or grew after make(). */
static void changed(void) {
    memcpy(before, file, len);
    card.b = realloc(card.b, len);
    CHECK(card.b);
}
static void says(int code) {
    changed();
    CHECK(run(60284, -1) == code);
    alone(code);
}
static void test_what_is_no_clip(void) {
    struct shape s = dji;
    make(&s); /* only the head, as a recorder leaves it that got nothing */
    len = f_mdat;
    says(MOV_FIX_INCOMPLETE);
    s.entries = s.samples = 0; /* an index and no picture in it */
    make(&s);
    says(MOV_FIX_INVALID);
    make(&dji); /* no picture data */
    memcpy(file + f_mdat + 4, "skip", 4);
    says(MOV_FIX_INVALID);
    s = dji, s.front = 1;
    make(&s);
    len = f_mdat + 8, end(f_mdat);
    says(MOV_FIX_INVALID);
    make(&s); /* the pictures are cut off, the index is whole */
    len -= 500;
    says(MOV_FIX_INCOMPLETE);
    make(&dji); /* a finished index that is damaged will not get better */
    mov_put(file + f_mvhd, 0x7fffffff);
    says(MOV_FIX_INVALID);
    make(&dji);
    mov_put(file + f_mvhd, 0);
    says(MOV_FIX_INVALID);
    /* zero or missing timescale in mdhd or mvhd */
    make(&dji);
    mov_put(file + f_mdhd + 20, 0);
    says(MOV_FIX_INVALID);
    make(&dji);
    memcpy(file + f_mdhd + 4, "free", 4);
    says(MOV_FIX_INVALID);
    make(&dji);
    mov_put(file + f_mvhd + 20, 0);
    says(MOV_FIX_INVALID);
    make(&dji);
    memcpy(file + f_mvhd + 4, "free", 4);
    says(MOV_FIX_INVALID);
}
/* file[] was changed after make(), and is still a clip we can repair. */
static void repaired(const struct shape *s) {
    changed();
    CHECK(run(60284, -1) == MOV_FIX_REPAIRED);
    expect(s, 59469);
}
/* The four ways a good clip of this kind can look: moov behind or in front, 32-bit and 64-bit places. */
static struct shape kind(int i) {
    struct shape s = dji;
    s.front = i & 1, s.co64 = i >> 1;
    return s;
}
enum { KINDS = 4 };
static void name_it(uint64_t place, const char *type) {
    memcpy(file + place + 4, type, 4);
}
/* The box ends after `keep` bytes, and another one has the rest. */
static void cut_box(uint64_t place, uint32_t keep) {
    const uint32_t all = at(place);
    CHECK(keep >= 8 && all - keep >= 8);
    mov_put(file + place, keep);
    mov_put(file + place + keep, all - keep);
    name_it(place + keep, "skip");
}
static void test_the_picture_data_holds_every_picture(void) {
    for (int k = 0; k < KINDS; ++k) {
        struct shape s = kind(k);
        make(&s); /* the mdat ends with the last picture */
        repaired(&s);
    }
    for (int wide = 0; wide < 2; ++wide) {
        struct shape s = kind(1 + 2 * wide);
        make(&s); /* one byte of data and an index with 3585 pictures */
        len = f_mdat + 8 + 1, end(f_mdat);
        says(MOV_FIX_INVALID);
        make(&s); /* the last picture lacks one byte */
        --len, end(f_mdat);
        says(MOV_FIX_INVALID);
    }
    make(&dji); /* the same with the index behind it: the last byte belongs to another box now */
    const uint32_t all = at(f_mdat);
    mov_put(file + f_mdat, all - 8);
    mov_put(file + f_mdat + all - 8, 8), name_it(f_mdat + all - 8, "free");
    says(MOV_FIX_INVALID);
}
static void test_every_chunk_is_in_the_picture_data(void) {
    for (int k = 0; k < KINDS; ++k) {
        struct shape s = kind(k);
        const unsigned chunks = chunks_of(&s), ends[] = {0, chunks / 2, chunks - 1};
        make(&s);
        const uint64_t whole = len, from = data_at, last = s.co64 ? UINT64_MAX : UINT32_MAX;
        const uint64_t wrong[] = {0, from - 1, whole - 1, whole, whole + 1000, last - 1, last};
        for (unsigned c = 0; c < 3; ++c)
            for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; ++i) {
                make(&s);
                put_place(&s, ends[c], wrong[i]);
                says(MOV_FIX_INVALID);
            }
        if (s.co64) { /* past 4 GB, where 32 bits would point into the data again */
            make(&s);
            put_place(&s, 0, from + (1ull << 32));
            says(MOV_FIX_INVALID);
        }
        make(&s); /* the last chunk begins one byte late */
        const uint64_t place = place_at(&s, 0, chunks - 1) + (s.co64 ? 4 : 0);
        put_place(&s, chunks - 1, (uint64_t)at(place) + 1);
        says(MOV_FIX_INVALID);
    }
    struct shape s = dji; /* real 64-bit places, behind 4 GB */
    s.big = 1;
    make(&s);
    CHECK(data_at > UINT32_MAX);
    repaired(&s);
    make(&s);
    put_place(&s, 0, len + card.hole); /* the end of the file */
    says(MOV_FIX_INVALID);
}
enum { T_STSZ, T_STSC, T_STCO, T_STTS, T_STSD, TABLES }; /* the boxes a player needs; T_STCO may be a co64 */
static uint64_t table_place(int t) {
    return (const uint64_t[]){f_stsz, f_stsc, f_stco[0], f_stts, f_stsd}[t];
}
/* The clip with a copy of one of these boxes in it, the same to the last byte, but under this name. */
static void make_with_copy(struct shape s, int t, const char *name) {
    make(&s);
    const uint32_t all = at(table_place(t));
    s.extra = all - 8;
    make(&s);
    CHECK(at(f_extra) == all && at(table_place(t)) == all);
    memcpy(file + f_extra, file + table_place(t), all);
    name_it(f_extra, name);
}
static void test_a_table_holds_what_it_says(void) {
    for (int k = 0; k < KINDS; ++k) {
        const struct shape s = kind(k);
        for (int t = 0; t < T_STSD; ++t) { /* that one is no table: test_every_chunk_has_a_description */
            make(&s);
            const uint64_t place = table_place(t), count = place + (t == T_STSZ ? 16 : 12);
            const uint32_t is = at(count), head = t == T_STSZ ? 20 : 16;
            const uint32_t entry = t == T_STSC ? 12 : t == T_STTS || (t == T_STCO && s.co64) ? 8 : 4;
            const uint32_t counts[] = {0, is - 1, is + 1, 0x7fffffff, UINT32_MAX};
            for (unsigned i = 0; i < sizeof counts / sizeof *counts; ++i) {
                make(&s);
                mov_put(file + count, counts[i]);
                says(MOV_FIX_INVALID);
            }
            /* the box is too short: for its head, for any entry, for the last ones */
            const uint32_t all = at(place), keeps[] = {8, 12, head, all - (8 + entry - 1) / entry * entry};
            for (unsigned i = 0; i < sizeof keeps / sizeof *keeps; ++i) {
                make(&s);
                cut_box(place, keeps[i]);
                says(MOV_FIX_INVALID);
            }
        }
        const char *const names[TABLES] = {"stsz", "stsc", s.co64 ? "co64" : "stco", "stts", "stsd"};
        for (int t = 0; t < TABLES; ++t) {
            make(&s); /* there is none */
            name_it(table_place(t), "free");
            says(MOV_FIX_INVALID);
            make_with_copy(s, t, "free"); /* a box that nobody reads */
            repaired(&s);
            make_with_copy(s, t, names[t]); /* the same one twice */
            says(MOV_FIX_INVALID);
        }
        make_with_copy(s, T_STCO, s.co64 ? "stco" : "co64"); /* 32-bit and 64-bit places at the same time */
        says(MOV_FIX_INVALID);
    }
}
/* One size for all pictures: then the stsz ends after its head. With a size and a table nobody knows which one holds. */
static void test_one_size_for_all_pictures(void) {
    static const uint32_t wrong[] = {0, 9, UINT32_MAX}; /* no size and no table; more bytes than there are */
    for (int k = 0; k < KINDS; ++k) {
        struct shape s = kind(k);
        s.same = 8;
        make(&s);
        CHECK(at(f_stsz) == 20);
        repaired(&s);
        make(&s);
        CHECK(run(0, -1) == MOV_FIX_VALID_UNCHANGED);
        alone(MOV_FIX_VALID_UNCHANGED);
        for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; ++i) {
            make(&s);
            mov_put(file + f_stsz + 12, wrong[i]);
            says(MOV_FIX_INVALID);
        }
        s.same = 0; /* one flipped bit in a box with a table */
        make(&s);
        mov_put(file + f_stsz + 12, 1);
        says(MOV_FIX_INVALID);
    }
    struct shape s = kind(1); /* the last picture lacks one byte */
    s.same = 8;
    make(&s);
    --len, end(f_mdat);
    says(MOV_FIX_INVALID);
}
/* How the pictures are coded. Every chunk names one of the descriptions; the first one is 1. */
static void test_every_chunk_has_a_description(void) {
    static const uint32_t counts[] = {0, 2, MOV_FIX_DESCS}, many[] = {MOV_FIX_DESCS + 1, MOV_FIX_BOXES + 1, UINT32_MAX};
    static const uint32_t sizes_of_one[] = {0, 1, 7, 8, 85, 153, 155, 0x7fffffff, UINT32_MAX};
    static const uint32_t keeps[] = {8, 12, 16, 20}; /* the box ends in its head, or in the one of the description */
    for (unsigned i = 0; i < sizeof counts / sizeof *counts; ++i) {
        make(&dji);
        CHECK(at(f_stsd + 12) == 1 && at(f_stsd + 16) == 154);
        mov_put(file + f_stsd + 12, counts[i]);
        says(MOV_FIX_INVALID);
    }
    for (unsigned i = 0; i < sizeof many / sizeof *many; ++i) {
        make(&dji);
        mov_put(file + f_stsd + 12, many[i]);
        says(MOV_FIX_UNVERIFIED);
    }
    for (unsigned descs = MOV_FIX_DESCS; descs <= MOV_FIX_DESCS + 1; ++descs) { /* the same, and they are all there */
        struct shape s = dji;
        s.descs = descs;
        make(&s);
        mov_put(file + f_stsc + 16 + 20, MOV_FIX_DESCS); /* the last chunk uses the last one there is room for */
        if (descs == MOV_FIX_DESCS)
            repaired(&s);
        else
            says(MOV_FIX_UNVERIFIED);
    }
    for (unsigned i = 0; i < sizeof sizes_of_one / sizeof *sizes_of_one; ++i) {
        make(&dji);
        mov_put(file + f_stsd + 16, sizes_of_one[i]);
        says(MOV_FIX_INVALID);
    }
    for (unsigned i = 0; i < sizeof keeps / sizeof *keeps; ++i) {
        make(&dji);
        cut_box(f_stsd, keeps[i]);
        says(MOV_FIX_INVALID);
    }
    for (unsigned descs = 1; descs <= 2; ++descs) { /* all boxes fit */
        struct shape s = dji;
        s.descs = descs, s.desc = 136; /* the avcC is the last box in it */
        make(&s);
        CHECK(at(f_stsd + 16) == 136);
        repaired(&s);
        for (s.desc = 85; s.desc <= 86; ++s.desc) { /* what every video has and no avcC, and one byte less */
            make(&s);
            says(MOV_FIX_INVALID);
        }
    }
    struct shape two = dji;
    two.descs = 2;
    make(&two); /* one more than the box says */
    mov_put(file + f_stsd + 12, 1);
    says(MOV_FIX_INVALID);
    const uint32_t first = 16 + 8, later = 16 + 12 + 8; /* the description in the two entries of the stsc */
    for (int second = 0; second < 2; ++second)
        for (uint32_t which = 0; which < 4; ++which)
            for (unsigned descs = 1; descs <= 2; ++descs) {
                struct shape s = dji;
                s.descs = descs;
                make(&s);
                CHECK(at(f_stsc + 12) == 2 && at(f_stsc + first) == 1 && at(f_stsc + later) == 1);
                mov_put(file + f_stsc + (second ? later : first), which);
                if (which && which <= descs)
                    repaired(&s);
                else
                    says(MOV_FIX_INVALID);
            }
}
/* The avcC: without a right one no player can decode a single picture. */
static void test_the_decoder_configuration(void) {
    static const struct { const char *codec; int code; } codecs[] = {
        {"avcX", MOV_FIX_UNVERIFIED}, {"hvc1", MOV_FIX_UNVERIFIED}, {"\0\0\0\0", MOV_FIX_UNVERIFIED}, {"avc3", MOV_FIX_REPAIRED},
    };
    for (unsigned i = 0; i < sizeof codecs / sizeof *codecs; ++i) {
        make(&dji);
        CHECK(!memcmp(file + f_stsd + 20, "avc1", 4));
        memcpy(file + f_stsd + 20, codecs[i].codec, 4);
        if (codecs[i].code == MOV_FIX_REPAIRED)
            repaired(&dji);
        else
            says(codecs[i].code);
    }
    /* zero picture width or height in VisualSampleEntry */
    for (unsigned off = 24; off <= 26; off += 2) {
        make(&dji);
        file[f_stsd + 16 + 8 + off] = file[f_stsd + 16 + 8 + off + 1] = 0;
        says(MOV_FIX_INVALID);
    }
    /* 1-byte stub SPS or PPS (only NAL header, no payload) */
    static const uint8_t stub_sps[] = {1, 0x64, 0, 0x2a, 0xff, 0xe1, 0, 1, 0x67, 1, 0, 4, 0x68, 0xee, 0x3c, 0x80};
    static const uint8_t stub_pps[] = {1, 0x64, 0, 0x2a, 0xff, 0xe1, 0, 4, 0x67, 0x64, 0, 0x2a, 1, 0, 1, 0x68};
    cfg = stub_sps, ncfg = sizeof stub_sps, make(&dji), says(MOV_FIX_INVALID);
    cfg = stub_pps, ncfg = sizeof stub_pps, make(&dji), says(MOV_FIX_INVALID);
    cfg = avcc, ncfg = sizeof avcc;
    static const struct { int at; uint8_t is; } bad[] = {
        {-4, 'x'}, {-1, 'X'},                                       /* no avcC */
        {C_VERSION, 0}, {C_VERSION, 2},
        {C_WIDTH, 0x03}, {C_WIDTH, 0x7f}, {C_WIDTH, 0xfb},          /* the bits that are always set */
        {C_WIDTH, 0xfe},                                            /* lengths of 3 bytes: the format has none */
        {C_WIDTH, 0xfd}, {C_WIDTH, 0xfc},                           /* of 2 and 1: the pictures say something else */
        {C_NSPS, 0x01}, {C_NSPS, 0xc1}, {C_NSPS, 0xe0}, {C_NSPS, 0xe2}, {C_NSPS, 0xff},
        {C_SPS_LEN, 0xff}, {C_SPS_LEN + 1, 0}, {C_SPS_LEN + 1, 26}, {C_SPS_LEN + 1, 28}, {C_SPS_LEN + 1, 0xff},
        {C_SPS + 4, 0}, {C_PPS + 1, 0}, {C_PPS + 1, 0xae}, /* invalid IDs or missing references */
        {C_SPS, 0x68}, {C_SPS, 0x65}, {C_SPS, 0}, {C_SPS, 0xe7},    /* no SPS */
        {C_NPPS, 0}, {C_NPPS, 2}, {C_NPPS, 0xff},
        {C_PPS_LEN, 0xff}, {C_PPS_LEN + 1, 0}, {C_PPS_LEN + 1, 3}, {C_PPS_LEN + 1, 5},
        {C_PPS, 0x67}, {C_PPS, 0}, {C_PPS, 0xe8},                   /* no PPS */
    };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
        make(&dji);
        CHECK(n_avcc == 1 && at(f_avcc[0] - 8) == 50 && !memcmp(file + f_avcc[0] - 4, "avcC", 4));
        CHECK(file[f_avcc[0] + (uint64_t)(int64_t)bad[i].at] != bad[i].is);
        file[f_avcc[0] + (uint64_t)(int64_t)bad[i].at] = bad[i].is;
        says(MOV_FIX_INVALID);
    }
    make(&dji); /* two of them: nobody knows which one a player takes */
    memcpy(file + f_avcc[0] + sizeof avcc + 4, "avcC", 4);
    says(MOV_FIX_INVALID);
    for (unsigned n = 0; n < sizeof avcc; ++n) { /* it ends anywhere before its last byte */
        ncfg = n;
        make(&dji);
        says(MOV_FIX_INVALID);
    }
    /* more behind the PPS: only a High profile has that, and it has to be whole */
    static const struct { uint8_t profile, n, more[9]; int good; } tails[] = {
        {100, 4, {0xfd, 0xf8, 0xf8, 0}, 1}, {110, 4, {0xfd, 0xfa, 0xfa, 0}, 1},
        {100, 8, {0xfd, 0xf8, 0xf8, 1, 0, 2, 0x6d, 0}, 1}, {77, 0, {0}, 1}, {66, 0, {0}, 1}, {88, 0, {0}, 1},
        {77, 4, {0xfd, 0xf8, 0xf8, 0}, 0}, {66, 4, {0xfd, 0xf8, 0xf8, 0}, 0}, {88, 4, {0xfd, 0xf8, 0xf8, 0}, 0},
        {100, 1, {0}, 0}, {100, 3, {0xfd, 0xf8, 0xf8}, 0}, {100, 5, {0xfd, 0xf8, 0xf8, 0, 0}, 0},
        {100, 4, {0x01, 0xf8, 0xf8, 0}, 0}, {100, 4, {0xfd, 0x00, 0xf8, 0}, 0}, {100, 4, {0xfd, 0xf8, 0x00, 0}, 0},
        {100, 4, {0xfd, 0xf8, 0xf8, 1}, 0}, {100, 6, {0xfd, 0xf8, 0xf8, 1, 0, 0}, 0}, {100, 7, {0xfd, 0xf8, 0xf8, 1, 0, 2, 0x6d}, 0},
        {100, 9, {0xfd, 0xf8, 0xf8, 1, 0, 2, 0x6d, 0, 0}, 0},
    };
    static uint8_t own[MOV_FIX_AVCC + 1];
    cfg = own;
    for (unsigned i = 0; i < sizeof tails / sizeof *tails; ++i) {
        memcpy(own, avcc, sizeof avcc);
        memcpy(own + sizeof avcc, tails[i].more, tails[i].n);
        own[C_PROFILE] = tails[i].profile;
        ncfg = (unsigned)sizeof avcc + tails[i].n;
        make(&dji);
        if (tails[i].good)
            repaired(&dji);
        else
            says(MOV_FIX_INVALID);
    }
    memset(own, 0, sizeof own); /* longer than any we read */
    memcpy(own, avcc, sizeof avcc);
    ncfg = MOV_FIX_AVCC;
    make(&dji);
    says(MOV_FIX_INVALID);
    ncfg = MOV_FIX_AVCC + 1;
    make(&dji);
    says(MOV_FIX_UNVERIFIED);
    cfg = avcc, ncfg = sizeof avcc;
}
/* A player finds the NAL units in a picture by their lengths, so the first picture of every description has to be made of
 * them, to its last byte. */
static void test_a_picture_is_made_of_nal_units(void) {
    static const struct { int at; uint8_t is; int code; } first[] = { /* 12 bytes: a length of 8, and as many */
        {3, 0, MOV_FIX_INVALID}, {3, 7, MOV_FIX_INVALID}, {3, 9, MOV_FIX_INVALID}, {0, 0xff, MOV_FIX_INVALID},
        {3, 4, MOV_FIX_INVALID}, /* 4 bytes are left: a length, and nothing behind it */
        {4, 0xe5, MOV_FIX_INVALID}, {4, 0x60, MOV_FIX_INVALID}, {4, 0, MOV_FIX_INVALID}, /* no NAL unit */
        {4, 0x41, MOV_FIX_REPAIRED}, {4, 0x09, MOV_FIX_INVALID}, {4, 0x1f, MOV_FIX_INVALID},
        {4, 0x0c, MOV_FIX_INVALID}, {4, 0x06, MOV_FIX_INVALID}, /* filler or SEI alone */
        {5, 0xb4, MOV_FIX_INVALID}, /* slice refers to missing PPS 1 */
        {5, 0xff, MOV_FIX_REPAIRED},
    };
    /* Highest valid SPS/PPS IDs (31/255), then one beyond each range.
     * Only the prefixes through the IDs are parsed by mov_set_id. */
    mov_avc ids = {0};
    uint8_t sps[] = {0x67, 100, 0, 42, 0x04, 0x00}, pps[] = {0x68, 0x00, 0x80, 0x02, 0x00};
    CHECK(!mov_set_id(&ids, pps, sizeof pps, 8)); /* no SPS yet */
    CHECK(mov_set_id(&ids, sps, sizeof sps, 7) && ids.sps == (1u << 31));
    CHECK(mov_set_id(&ids, pps, sizeof pps, 8) && ids.pps[7] == (1u << 31));
    sps[5] = 0x20;
    pps[3] |= 0x80;
    CHECK(!mov_set_id(&ids, sps, sizeof sps, 7) && !mov_set_id(&ids, pps, sizeof pps, 8));
    CHECK(!mov_set_id(&ids, sps, sizeof sps - 1, 7) && !mov_set_id(&ids, pps, 3, 8));
    struct shape s = dji;
    s.same = 12;
    for (unsigned i = 0; i < sizeof first / sizeof *first; ++i) {
        make(&s);
        CHECK(at(data_at) == 8 && file[data_at + 4] == 0x65);
        file[data_at + (unsigned)first[i].at] = first[i].is;
        if (first[i].code == MOV_FIX_REPAIRED)
            repaired(&s);
        else
            says(first[i].code);
    }
    make(&s); /* two in one picture, and the second one is wrong */
    mov_put(file + data_at, 1), file[data_at + 4] = 0x09;
    mov_put(file + data_at + 5, 3), file[data_at + 9] = 0x41, file[data_at + 10] = 0xb8;
    repaired(&s);
    make(&s);
    mov_put(file + data_at, 2), mov_put(file + data_at + 6, 3), file[data_at + 10] = 0x41;
    says(MOV_FIX_INVALID);
    /* lengths of 1 and 2 bytes, as the avcC says */
    static uint8_t own[sizeof avcc];
    memcpy(own, avcc, sizeof avcc);
    cfg = own;
    for (unsigned width = 1; width <= 2; ++width)
        for (int right = 0; right < 2; ++right) {
            own[C_WIDTH] = (uint8_t)(0xfc | (width - 1));
            make(&s);
            memset(file + data_at, 0, width);
            file[data_at + width - 1] = (uint8_t)(12 - width - !right);
            file[data_at + width] = 0x65, file[data_at + width + 1] = 0xb8;
            if (right)
                repaired(&s);
            else
                says(MOV_FIX_INVALID);
        }
    cfg = avcc;
    /* the first one has no bytes: the next one is looked at */
    for (int right = 0; right < 2; ++right) {
        make(&dji);
        mov_put(file + f_stsz + 20, 0);
        put_place(&dji, 0, data_at + size_of(&dji, 0));
        file[data_at + size_of(&dji, 0) + 3] += !right;
        if (right)
            repaired(&dji);
        else
            says(MOV_FIX_INVALID);
    }
    /* the second description, which only the last chunk uses, or none */
    for (int used = 0; used < 2; ++used)
        for (int wrong = 0; wrong < 3; ++wrong) { /* 1: its lengths have another size; 2: its first picture is damaged */
            struct shape two = dji;
            two.descs = 2;
            make(&two);
            CHECK(n_avcc == 2 && chunks_of(&two) == 144);
            if (used)
                mov_put(file + f_stsc + 16 + 20, 2);
            if (wrong == 1)
                file[f_avcc[1] + C_WIDTH] = 0xfc;
            if (wrong == 2)
                file[at(place_at(&two, 0, 143)) + 3] = 0;
            if (used && wrong)
                says(MOV_FIX_INVALID);
            else
                repaired(&two);
        }
    /* endless small ones: no verdict */
    for (uint32_t more = 0; more < 2; ++more) {
        struct shape one = dji;
        one.entries = one.samples = 1, one.same = 5 * (MOV_FIX_NALS + more) + 2;
        make(&one);
        for (uint32_t i = 0; i < MOV_FIX_NALS + more; ++i)
            mov_put(file + data_at + 5 * i, 1), file[data_at + 5 * i + 4] = 0x09;
        uint64_t last = data_at + one.same - 7;
        mov_put(file + last, 3), file[last + 4] = 0x65, file[last + 5] = 0xb8;
        changed();
        const int code = more ? MOV_FIX_UNVERIFIED : MOV_FIX_VALID_UNCHANGED;
        CHECK(run(0, -1) == code);
        alone(code);
    }
}
/* The times name every picture once, and all of them together last a while. */
static void test_every_picture_has_a_time(void) {
    make(&dji);
    const uint32_t n = at(f_stts + 16), wrong[] = {0, n - 1, n + 1, 0x7fffffff, UINT32_MAX};
    for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; ++i) {
        make(&dji);
        mov_put(file + f_stts + 16, wrong[i]);
        says(MOV_FIX_INVALID);
    }
    make(&dji); /* the sum is right, but one run is empty */
    mov_put(file + f_stts + 16, 0);
    mov_put(file + f_stts + 24, at(f_stts + 24) + n);
    says(MOV_FIX_INVALID);
    make(&dji); /* no picture lasts */
    for (unsigned i = 0; i < dji.entries; ++i)
        mov_put(file + f_stts + 20 + 8 * i, 0);
    says(MOV_FIX_INVALID);
    mov_put(file + f_stts + 20, 1); /* some do: not a clip we know how to repair, but no contradiction */
    says(MOV_FIX_VALID_UNCHANGED);
    make(&dji); /* the longest times there are do not wrap around to none */
    for (unsigned i = 0; i < dji.entries; ++i)
        mov_put(file + f_stts + 20 + 8 * i, UINT32_MAX);
    repaired(&dji);
}
static void test_chunks_and_pictures_add_up(void) {
    static const struct { int at; uint32_t is; } bad[] = {
        {0, 0}, {0, 2},                       /* the first run does not begin at chunk 1 */
        {4, 0}, {4, 24}, {4, 26}, {4, UINT32_MAX}, /* pictures left over, or missing */
        {12, 0}, {12, 1}, {12, 145}, {12, UINT32_MAX}, /* runs out of order, or of a chunk that is not there */
        {16, 0}, {16, 9}, {16, 11}, {16, UINT32_MAX},
        {8, 0}, {8, 2}, {20, 0}, {20, 2}, {20, UINT32_MAX}, /* a description that is not there */
    };
    make(&dji);
    CHECK(chunks_of(&dji) == 144 && at(f_stsc + 12) == 2 && at(f_stsc + 28) == 144 && at(f_stsc + 32) == 10);
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
        make(&dji);
        mov_put(file + f_stsc + 16 + bad[i].at, bad[i].is);
        says(MOV_FIX_INVALID);
    }
    make(&dji); /* one empty picture is a repeated one, only empty ones are no clip */
    mov_put(file + f_stsz + 20 + 4 * 100, 0);
    repaired(&dji);
    make(&dji);
    memset(file + f_stsz + 20, 0, 4 * dji.samples);
    says(MOV_FIX_INVALID);
}
/* More than anything DJI writes: no verdict, and no endless work either. */
static void test_too_much_to_judge(void) {
    struct shape s = dji; /* a whole box: one size for all, so there is no table to be missing */
    s.same = 5;
    make(&s);
    mov_put(file + f_stsz + 16, MOV_FIX_ITEMS + 1);
    says(MOV_FIX_UNVERIFIED);
    CHECK(card.nread < 1000);
    for (int more = MOV_FIX_MDATS - 1; more <= MOV_FIX_MDATS; ++more) {
        make(&dji);
        uint64_t extra = 0;
        for (int i = 0; i < more; ++i) {
            nsizes = 0;
            end(box("mdat")); /* an empty one does not count */
            extra = box("mdat"), fill(256), end(extra);
        }
        put_place(&dji, 5, extra + 8); /* and the last one that counts is looked at */
        if (more < MOV_FIX_MDATS)
            repaired(&dji);
        else
            says(MOV_FIX_UNVERIFIED);
    }
}
/* The open file must be the one observed by the recording worker. */
static void test_the_clip_from_before_stays_as_it_is(void) {
    make(&dji);
    card.st.st_dev = 3, card.st.st_ino = 77, card.st.st_size = 5000, card.st.st_mtime = 1700000000;
    const mov_prev was = mov_prev_of(&card.st);
    for (int i = 0; i < 6; ++i) {
        mov_prev prev = was;
        prev.dev += i == 1, prev.ino += i == 2, prev.size += i == 3, prev.sec += i == 4, prev.nsec += i == 5;
        memcpy(card.b, before, len);
        card.n = len, card.room = -1, card.on = 1, card.nread = 0, card.writes = card.syncs = 0;
        const mov_guard expected = {.id = prev};
        const int r = mov_fix_file_checked("clip.mov", 60284, &expected);
        CHECK(r == (i ? MOV_FIX_UNCHANGED : MOV_FIX_REPAIRED));
        CHECK(!card.writes == !!i && !card.nread == !!i && !memcmp(card.b, before, len) == !!i);
    }
    memcpy(card.b, before, len);
    mov_guard proof = {.id = was, .fingerprint = mov_observe("clip.mov", &was)};
    CHECK(proof.fingerprint);
    card.b[4100] ^= 1; /* replaced in place with the very same metadata */
    CHECK(mov_fix_file_checked("clip.mov", 60284, &proof) == MOV_FIX_UNCHANGED && !card.writes);
    card.b[4100] ^= 1;
    card.no_read = 1;
    CHECK(mov_fix_file_checked("clip.mov", 60284, &proof) == MOV_FIX_UNCHANGED && !card.writes);
    card.no_read = 0;
    CHECK(mov_fix_file_checked("clip.mov", 60284, &proof) == MOV_FIX_REPAIRED);
}
static void test_unusual_but_whole(void) {
    make(&dji); /* a last box of only 8 bytes */
    end(box("free"));
    changed();
    CHECK(run(60284, -1) == MOV_FIX_REPAIRED);
    expect(&dji, 59469);
    make(&dji); /* fewer than 8 bytes, or a box without a length, are not one */
    fill(4);
    says(MOV_FIX_INCOMPLETE);
    make(&dji);
    (void)box("free");
    says(MOV_FIX_INCOMPLETE);
    struct shape s = dji;
    s.front = 1;
    make(&s); /* an mdat up to the end of the file */
    mov_put(file + f_mdat, 0);
    changed();
    CHECK(run(60284, -1) == MOV_FIX_REPAIRED);
    expect(&s, 59469);
    s = dji, s.big = 1; /* more than 4 GB, and a length we do not believe */
    make(&s);
    CHECK(run(1, -1) == MOV_FIX_VALID_UNCHANGED);
    alone(0);
    mov_put(file + f_mdat + 8, 2); /* 8 GB, but the file ends before */
    says(MOV_FIX_INCOMPLETE);
    make(&dji); /* endless small boxes: no verdict, and never "bad" */
    for (int i = 0; i < MOV_FIX_BOXES; ++i)
        nsizes = 0, end(box("free"));
    says(MOV_FIX_UNVERIFIED);
}
/* The card gives no answer: that is no verdict about the clip, and errno says why. */
static void test_card_does_not_answer(void) {
    make(&dji);
    card.no_seek = 1;
    CHECK(run(60284, -1) == MOV_FIX_OPEN_ERR && errno == EIO && !card.writes);
    make(&dji);
    card.no_read = 1;
    CHECK(run(60284, -1) == MOV_FIX_OPEN_ERR && errno == EACCES && !card.writes);
    make(&dji); /* it answers the check, and fails the read for the repair: no "nothing to repair" */
    card.no_big_read = 1;
    CHECK(run(60284, -1) == MOV_FIX_OPEN_ERR && errno == EIO);
    alone(MOV_FIX_OPEN_ERR);
}
static void test_cut_and_hostile_sizes(void) {
    make(&dji);
    uint64_t whole = len;
    for (uint64_t cut = 0; cut < whole; cut += cut < 700 || cut > f_moov ? 1 + cut / 997 : 97) {
        make(&dji);
        len = cut;
        CHECK(run(60284, -1) == MOV_FIX_INCOMPLETE);
        alone(MOV_FIX_INCOMPLETE);
    }
    make(&dji);
    int n = nsizes;
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < 12; ++k) {
            make(&dji);
            uint32_t was = at(sizes[i]);
            const uint32_t bad[] = {0, 1, 7, 8, 9, was - 1, was + 1, was + 8, was - 8, 0x7fffffff, 0xfffffff8u, 0xffffffffu};
            mov_put(file + sizes[i], bad[k]);
            memcpy(before, file, len);
            int r = run(60284, -1);
            CHECK(r >= MOV_FIX_INVALID && r <= MOV_FIX_REPAIRED && r != MOV_FIX_OPEN_ERR);
            if (r == 0 && !memcmp(file + 80, "OpenN3Display", 13))
                mark(before);
            if (r != 1)
                CHECK(!memcmp(before, file, len));
        }
    /* Random damage: must end, stay inside the file, and change nothing but times and mark. */
    uint32_t x = 1;
    for (int i = 0; i < 20000; ++i) {
        if (i % 50 == 0)
            make(&dji);
        memcpy(file, before, len);
        for (int k = 0; k < 3; ++k) {
            x = x * 1664525u + 1013904223u;
            file[f_moov + (x >> 8) % 700] = (uint8_t)(x >> 3);
        }
        uint64_t n0 = len;
        const int r = run(60284, -1);
        CHECK(r != MOV_FIX_OPEN_ERR && r != MOV_FIX_WRITE_ERR && len == n0 && !memcmp(file + 93, before + 93, f_moov - 93));
        CHECK(r >= 0 || !card.writes);
    }
}
static double shown(double *pictures) {
    double sum = 0;
    for (uint32_t i = 0; i < at(f_stts + 12); ++i)
        sum += (double)at(f_stts + 16 + 8 * i) * at(f_stts + 20 + 8 * i);
    *pictures = sum / at(f_mdhd + 20);
    return (double)at(f_elst + 16) / at(f_mvhd + 20);
}
static void test_card_fails_in_the_middle(void) {
    make(&dji);
    CHECK(run(60284, -1) == 1);
    static uint8_t good[1u << 20];
    CHECK(len <= sizeof good);
    memcpy(good, file, len);
    const int64_t table = 8 + 297 * 8, all = table + 8 + 8 + 4 + 4;
    for (int64_t room = 0; room < all; room += room < table ? 1 : 4) {
        double pictures;
        mov_span index = {0};
        make(&dji);
        CHECK(run(60284, room) == MOV_FIX_WRITE_ERR && errno == EIO); /* never "a clip that needs no repair" */
        CHECK(!memcmp(before, file, 93));      /* and no mark */
        CHECK(!mov_check(CARD_FD, &index));    /* but still a clip: only its times are wrong */
        if (room <= table || room == table + 8 || room >= table + 16) {
            CHECK(shown(&pictures) >= pictures - 0.001); /* no picture is cut off */
            CHECK(pictures > 59 && pictures < 80);
        }
        CHECK(run(60284, -1) == 1); /* the next try finishes it */
        CHECK(!memcmp(good, file, len));
    }
    for (int sync = 1; sync <= 3; ++sync) { /* every write was taken, and then the card does not keep them */
        make(&dji);
        card.no_sync = sync;
        const int r = run(60284, -1);
        CHECK(card.syncs == sync);
        if (sync < 3) {
            CHECK(r == MOV_FIX_WRITE_ERR && errno == EIO && !memcmp(before, file, 93));
        } else
            CHECK(r == MOV_FIX_REPAIRED); /* only the mark: says nothing about the clip */
    }
}
/* A file without an index may be one that DJI still writes, whatever its head looks like. */
static void test_only_a_clip_gets_the_mark(void) {
    struct shape s = dji;
    s.moovs = 0;
    make(&s);
    CHECK(run(60284, -1) == MOV_FIX_INCOMPLETE && !card.writes && !card.syncs && !memcmp(before, file, len));
    make(&dji); /* the same file once DJI has finished it */
    CHECK(run(60284, -1) == MOV_FIX_REPAIRED && !memcmp(file + 80, "OpenN3Display", 13));
}
static void test_mark(void) {
    static const int places[] = {3, 11, 27, 31, 35, 80, 92};
    for (unsigned i = 0; i < sizeof places / sizeof *places; ++i) { /* not DJI's head: no mark */
        make(&dji);
        file[places[i]] ^= 0x40;
        memcpy(before, file, len);
        run(0, -1);
        CHECK(card.writes == 0 && !memcmp(before, file, len));
    }
    make(&dji);
    CHECK(run(0, -1) == 0 && card.writes == 1 && card.syncs == 1);
    alone(0);
    CHECK(mov_fix_file("other.mov", 1) == -1);
}

int main(int argc, char **argv) {
    if (argc == 3) {
        errno = 0;
        const int done = mov_fix_file(argv[1], strtoull(argv[2], NULL, 10));
        const int why = errno; /* only means something with -1 and -4 */
        printf("%d\n", done);
        fprintf(stderr, "%s\n", done < 0 && why == ENOENT ? "ENOENT" : done < 0 && why ? "other" : "");
        return 0;
    }
    test_repair();
    test_layouts();
    test_length_must_fit();
    test_short_clip_with_many_lost();
    test_left_alone();
    test_what_is_no_clip();
    test_the_picture_data_holds_every_picture();
    test_every_chunk_is_in_the_picture_data();
    test_a_table_holds_what_it_says();
    test_one_size_for_all_pictures();
    test_every_chunk_has_a_description();
    test_the_decoder_configuration();
    test_a_picture_is_made_of_nal_units();
    test_every_picture_has_a_time();
    test_chunks_and_pictures_add_up();
    test_too_much_to_judge();
    test_the_clip_from_before_stays_as_it_is();
    test_unusual_but_whole();
    test_card_does_not_answer();
    test_cut_and_hostile_sizes();
    test_card_fails_in_the_middle();
    test_only_a_clip_gets_the_mark();
    test_mark();
    puts("n3_mov_fix: ALL PASS");
    return 0;
}
