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
} card;

static int64_t card_seek(int fd, int64_t off, int from) {
    if (!card.on)
#ifdef _WIN32
        return _lseeki64(fd, off, from);
#else
        return lseek(fd, off, from);
#endif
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
    memset(st, 0, sizeof *st);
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
    return card.room ? 0 : -1;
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
} dji = {.entries = 297, .samples = 3585, .traks = 1, .moovs = 1, .edits = 1, .handler = "vide"};

static uint8_t file[24u << 20], before[sizeof file];
static uint64_t len;
static uint64_t f_moov, f_mdat, f_mvhd, f_tkhd, f_elst, f_mdhd, f_stts, f_stsz; /* places in file[] */
static uint64_t sizes[64]; /* where every size field is */
static int nsizes;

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
static void trak(const struct shape *s, uint32_t duration) {
    uint64_t t = box("trak"), a, m, n, st;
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
    u32(0xe7564b49), u32(0xe7564b49), u32(50000), u32(duration), u32(0), end(a);
    a = full(s, "hdlr");
    memcpy(file + len, "mhlr", 4), memcpy(file + len + 4, s->handler, 4), len += 8, fill(25), end(a);
    n = box("minf");
    a = box("vmhd"), fill(12), end(a);
    st = box("stbl");
    a = box("stsd"), fill(162), end(a);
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
        a = box("skip"), fill(s->extra), end(a);
    f_stsz = a = full(s, "stsz");
    u32(0), u32(s->samples);
    for (unsigned i = 0; i < s->samples; ++i)
        u32(30000 + i);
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
    u32(0xe7564b49), u32(0xe7564b49), u32(50000), u32(duration), fill(80), end(a);
    for (int i = 0; i < s->traks; ++i)
        trak(s, duration);
    a = box("udta"), memset(file + len, 0xa5, 5000), len += 5000, end(a); /* the preview picture */
    end(m);
}
static void make(const struct shape *s) {
    len = 0, nsizes = 0;
    free(card.b);
    memset(&card, 0, sizeof card);
    uint64_t a = box("ftyp");
    memcpy(file + len, "qt  \0\0\2\0qt  ", 12), len += 12, end(a);
    a = box("wide"), end(a);
    a = box("free");
    memcpy(file + len, "snal\0\0\0\0\x0a\x3d\x82\xa4\0\x08\x0a\x05", 16), len += 16, fill(452), end(a);
    if (s->front)
        moov(s);
    f_mdat = box("mdat");
    if (s->big) {
        mov_put(file + f_mdat, 1);
        u32(1), u32(1000 + 16); /* 4 GB and 1000 bytes of pictures */
        card.hole_at = len, card.hole = 1ull << 32;
    }
    for (int i = 0; i < 1000; ++i)
        file[len++] = (uint8_t)(i * 7 + 1);
    if (!s->big)
        end(f_mdat);
    if (!s->front)
        for (int i = 0; i < s->moovs; ++i)
            moov(s);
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
static void alone(void) { /* nothing but the mark */
    mark(before);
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
    CHECK(card.nread < 5u << 20);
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
            alone();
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
    int n = 0;
    s[n++].ctts = 1;
    s[n++].traks = 2;
    s[n++].traks = 0;
    s[n++].moovs = 2;
    s[n++].moovs = 0; /* power cut while recording */
    s[n++].edits = 2;
    s[n++].edits = 0;
    s[n++].elst_at = 2000;
    s[n++].handler = "soun";
    s[n++].v1 = "mvhd";
    s[n++].v1 = "tkhd";
    s[n++].v1 = "elst";
    s[n++].v1 = "mdhd";
    s[n++].extra = MOV_FIX_READ; /* the table of sizes is too far away */
    for (int i = 0; i < n; ++i) {
        make(&s[i]);
        CHECK(run(60284, -1) == 0);
        alone();
        CHECK(card.nread < 5u << 20);
    }
    make(&dji);
    mov_put(file + f_stsz + 16, 3586); /* the tables disagree */
    mov_put(before + f_stsz + 16, 3586);
    CHECK(run(60284, -1) == 0);
    alone();
}
static void test_cut_and_hostile_sizes(void) {
    make(&dji);
    uint64_t whole = len;
    for (uint64_t cut = 0; cut < whole; cut += cut < 700 || cut > f_moov ? 1 + cut / 997 : 97) {
        make(&dji);
        len = cut;
        CHECK(run(60284, -1) == 0);
        if (cut >= 93)
            mark(before);
        CHECK(!memcmp(before, file, len));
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
            CHECK(r == 0 || r == 1); /* some sizes do not matter, like those inside the preview */
            if (!r && !memcmp(file + 80, "OpenN3Display", 13))
                mark(before);
            if (!r)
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
        CHECK(run(60284, -1) >= 0 && len == n0 && !memcmp(file + 93, before + 93, f_moov - 93));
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
        make(&dji);
        CHECK(run(60284, room) == 0);
        if (room <= table || room == table + 8 || room >= table + 16) {
            CHECK(shown(&pictures) >= pictures - 0.001); /* no picture is cut off */
            CHECK(pictures > 59 && pictures < 80);
        }
        CHECK(run(60284, -1) == 1); /* the next try finishes it */
        CHECK(!memcmp(good, file, len));
    }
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
    alone();
    CHECK(mov_fix_file("other.mov", 1) == -1);
}

int main(int argc, char **argv) {
    if (argc == 3) {
        errno = 0;
        const int done = mov_fix_file(argv[1], strtoull(argv[2], NULL, 10));
        const int why = errno; /* only means something with -1 */
        printf("%d\n", done);
        fprintf(stderr, "%s\n", done < 0 && why == ENOENT ? "ENOENT" : done < 0 && why ? "other" : "");
        return 0;
    }
    test_repair();
    test_layouts();
    test_length_must_fit();
    test_short_clip_with_many_lost();
    test_left_alone();
    test_cut_and_hostile_sizes();
    test_card_fails_in_the_middle();
    test_mark();
    puts("n3_mov_fix: ALL PASS");
    return 0;
}
