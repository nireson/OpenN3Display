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
 * The save check is structural. It walks the MOV index and media extents,
 * checks AVC parameter set IDs and looks for a slice header referencing them
 * in the first nonempty sample of each used description. It accepts ordinary
 * and IDR slices. It does not decode frames, check every bit of the parameter
 * sets, or guarantee playback. Timing repair is a separate, optional step. */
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
#ifndef N3_ST_MTIME_NSEC /* n3_dvr.h has the same; the host tests do without that file */
#if defined(__linux__) || defined(__ANDROID__)
#define N3_ST_MTIME_NSEC(st) ((long)(st)->st_mtim.tv_nsec)
#else
#define N3_ST_MTIME_NSEC(st) 0L
#endif
#endif

#define MOV_FIX_READ (4u << 20) /* enough of the moov for more than 3 h */
#define MOV_FIX_DELTA 1000u     /* length of one picture in timescale units */
#define MOV_FIX_DJI 50000u      /* DJI's timescale: with it that is 50 pictures a second */
#define MOV_FIX_MARK_AT 80      /* 44, where our MP4 has it, is DJI's pointer to its preview picture */
#define MOV_FIX_BOXES 1024      /* more boxes than this in one place and we do not judge the file; DJI writes about 5 */
#define MOV_FIX_MDATS 8         /* the same for places with picture data; DJI writes 1 */
#define MOV_FIX_ITEMS 1000000u  /* the same for pictures and chunks; 4 GB at 60 fps are about 180,000 and 7,000 */
#define MOV_FIX_VIDEO_HEAD 78   /* what every video description begins with, behind the 8 bytes of its box; then boxes */
#define MOV_FIX_DESCS 16        /* the same for descriptions; DJI writes 1, with 154 bytes */
#define MOV_FIX_AVCC 4096       /* the same for bytes in an avcC; DJI's has 42 */
#define MOV_FIX_NALS 4096       /* the same for NAL units in one picture */
#define MOV_FIX_PIECE 4096      /* a table is read in pieces of this size, however long it is */

/* What mov_fix_file says. Only 0 and 1 pass the structural check. */
enum {
    MOV_FIX_UNCHANGED = -5,      /* ownership could not be established, leave the file untouched */
    MOV_FIX_WRITE_ERR = -4,      /* write or sync failed during timing repair (errno): never treat as saved */
    MOV_FIX_INVALID = -3,       /* finished, but no clip: a broken index, no video track, no pictures, no picture data */
    MOV_FIX_INCOMPLETE = -2,     /* no index yet, or a box that goes on after the end of the file */
    MOV_FIX_OPEN_ERR = -1,       /* could not be opened or read (errno): says nothing about the clip */
    MOV_FIX_VALID_UNCHANGED = 0, /* a clip, and nothing to repair or not one we know how to */
    MOV_FIX_REPAIRED = 1,        /* a clip with the right speed, now or by an earlier run */
    MOV_FIX_UNVERIFIED = 2,      /* too much of something to judge it, or a codec we do not know: neither good nor bad */
};

/* A file as it was at some moment. Any write to it, or another file under its name, makes a difference. */
typedef struct {
    uint64_t dev, ino;
    int64_t size, sec;
    long nsec;
} mov_prev;
static inline mov_prev mov_prev_of(const struct stat *st) {
#ifdef _WIN32 /* Windows UCRT stat() sets st_dev to the drive index, while fstat() sets 0 */
    const uint64_t dev = 0;
#else
    const uint64_t dev = (uint64_t)st->st_dev;
#endif
    return (mov_prev){dev, (uint64_t)st->st_ino, (int64_t)st->st_size, (int64_t)st->st_mtime,
                      N3_ST_MTIME_NSEC(st)};
}
static inline int mov_prev_is(const mov_prev *prev, const struct stat *st) {
    const mov_prev now = mov_prev_of(st);
    return now.dev == prev->dev && now.ino == prev->ino && now.size == prev->size && now.sec == prev->sec &&
           now.nsec == prev->nsec;
}

typedef struct {
    uint64_t at, size; /* the whole box, from the start of the file */
    uint32_t head;     /* 8, or 16 with a 64-bit size */
    char type[4];
} mov_span;
typedef struct {
    uint32_t at, end; /* payload of a box, from the start of the moov */
} mov_box;
typedef struct { /* where the file has picture data: payloads of the mdat boxes that are not empty */
    uint64_t at[MOV_FIX_MDATS], end[MOV_FIX_MDATS];
    int n; /* all of them, also those there was no room for */
} mov_data;
typedef struct { /* one table of the index */
    int fd;
    uint64_t at;    /* in the file: the first entry that is not in b yet */
    uint32_t left;  /* entries that mov_table_next has not given out yet */
    uint32_t width; /* bytes of an entry */
    uint32_t pos, have;
    uint8_t b[MOV_FIX_PIECE];
} mov_table;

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
        if (!got)
            errno = EIO; /* the file is shorter than it just was */
        if (got <= 0)
            return -1;
        p += got;
        n -= (size_t)got;
    }
    return 0;
}
/* DJI finalizes its header and appends the index. Remember a block past the
 * header that should stay put even while the file grows. The checksum helps
 * distinguish different contents on filesystems that reuse inode numbers.
 * It is an accidental-replacement check, not authentication. */
enum { MOV_SAMPLE_AT = 4096, MOV_SAMPLE_BYTES = 512, MOV_SAMPLE_END = MOV_SAMPLE_AT + MOV_SAMPLE_BYTES };
typedef struct {
    mov_prev id;
    uint64_t fingerprint;
} mov_guard;
static inline uint64_t mov_checksum(const void *data, size_t size) {
    const uint8_t *bytes = data;
    uint64_t value = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; ++i)
        value = (value ^ bytes[i]) * UINT64_C(1099511628211);
    return value;
}
static uint64_t mov_fingerprint(int fd) {
    uint8_t b[MOV_SAMPLE_BYTES];
    if (mov_read(fd, MOV_SAMPLE_AT, b, sizeof b))
        return 0;
    for (size_t i = 1; i < sizeof b; i++)
        if (b[i] != b[0])
            return mov_checksum(b, sizeof b);
    return 0; /* padding or preallocation */
}
static inline int mov_continues(const mov_prev *id, const struct stat *st) {
    const mov_prev current = mov_prev_of(st);
    return S_ISREG(st->st_mode) && current.dev == id->dev && current.ino == id->ino && current.size >= id->size;
}
static inline uint64_t mov_observe(const char *path, const mov_prev *id) {
    if (id->size < MOV_SAMPLE_END)
        return 0;
    const int fd = open(path, O_RDONLY | MOV_FIX_FLAGS);
    if (fd < 0)
        return 0;
    struct stat st;
    const uint64_t sum = !fstat(fd, &st) && mov_continues(id, &st) ? mov_fingerprint(fd) : 0;
    close(fd);
    return sum;
}
static int mov_write(int fd, uint64_t at, const uint8_t *p, size_t n) {
    if (mov_fix_seek(fd, (int64_t)at, SEEK_SET) < 0)
        return -1;
    while (n) {
        int put = (int)write(fd, p, n);
        if (put < 0 && errno == EINTR)
            continue;
        if (!put)
            errno = EIO;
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
/* The PC's clip list knows our clips by this mark. The place is unused in DJI's head. Whether it can be written says
 * nothing about the clip. */
static void mov_mark(int fd) {
    static const char mark[] = "OpenN3Display", none[sizeof mark - 1];
    uint8_t h[MOV_FIX_MARK_AT + sizeof none];
    if (mov_read(fd, 0, h, sizeof h) || memcmp(h, "\0\0\0\x14" "ftypqt  ", 12) ||
        memcmp(h + 20, "\0\0\0\x08" "wide" "\0\0\x01\xdc" "free", 16) || memcmp(h + MOV_FIX_MARK_AT, none, sizeof none))
        return;
    if (!mov_write(fd, MOV_FIX_MARK_AT, (const uint8_t *)mark, sizeof none))
        mov_fix_sync(fd);
}
/* The box at `at`, which has to end by `end`. 0 it does, MOV_FIX_INCOMPLETE it does not (a recorder that is not done
 * leaves its size at 0, or writes it before the data), MOV_FIX_OPEN_ERR not readable. */
static int mov_head(int fd, uint64_t at, uint64_t end, mov_span *box) {
    const uint64_t left = end - at;
    uint8_t h[8];
    if (left < 8)
        return MOV_FIX_INCOMPLETE;
    if (mov_read(fd, at, h, 8))
        return MOV_FIX_OPEN_ERR;
    box->at = at;
    box->head = 8;
    box->size = mov_get(h);
    memcpy(box->type, h + 4, 4);
    if (box->size == 1) { /* 64-bit size: an mdat of 4 GB or more */
        if (left < 16)
            return MOV_FIX_INCOMPLETE;
        if (mov_read(fd, at + 8, h, 8))
            return MOV_FIX_OPEN_ERR;
        box->head = 16;
        box->size = (uint64_t)mov_get(h) << 32 | mov_get(h + 4);
    } else if (!box->size && !memcmp(box->type, "mdat", 4))
        box->size = left; /* the format allows it for the last box: up to the end of the file */
    return box->size < box->head || box->size > left ? MOV_FIX_INCOMPLETE : 0;
}
/* The next child of `in`, from *at on (0: the first). 1 there is one, 0 there are no more, else a MOV_FIX_ code. */
static int mov_next(int fd, const mov_span *in, uint64_t *at, int *boxes, mov_span *out) {
    const uint64_t end = in->at + in->size;
    if (!*at)
        *at = in->at + in->head;
    if (*at == end)
        return 0;
    if (++*boxes > MOV_FIX_BOXES)
        return MOV_FIX_UNVERIFIED;
    const int bad = mov_head(fd, *at, end, out);
    if (bad) /* the parent is all there, so a child that does not fit is damage and not a file in the making */
        return bad == MOV_FIX_OPEN_ERR ? bad : MOV_FIX_INVALID;
    *at += out->size;
    return 1;
}
/* The first child of this type: 1 found, 0 none, else a MOV_FIX_ code. All children have to fit. */
static int mov_first(int fd, const mov_span *in, const char *type, int *boxes, mov_span *out) {
    uint64_t at = 0;
    mov_span box = {0};
    int found = 0, rc;
    while ((rc = mov_next(fd, in, &at, boxes, &box)) == 1)
        if (!found && !memcmp(box.type, type, 4)) {
            *out = box;
            found = 1;
        }
    return rc ? rc : found;
}
/* A table with `head` bytes before its entries, the last four of them their number: 0, or a MOV_FIX_ code. The box holds
 * exactly the entries it says. same: only the stsz has it, the size that all pictures share. Unless that is 0 there
 * are no entries, so the box ends after its head; left still is the number of pictures. */
static int mov_table_open(int fd, const mov_span *box, uint32_t head, uint32_t width, mov_table *t, uint32_t *same) {
    const uint64_t from = box->at + box->head, size = box->size - box->head;
    uint8_t h[12];
    if (size < head)
        return MOV_FIX_INVALID;
    if (mov_read(fd, from, h, head))
        return MOV_FIX_OPEN_ERR;
    t->fd = fd;
    t->at = from + head;
    t->left = mov_get(h + head - 4);
    t->width = width;
    t->pos = t->have = 0;
    if (same)
        *same = mov_get(h + 4);
    const uint64_t entries = same && *same ? 0 : (uint64_t)t->left * width;
    if (!t->left || head + entries != size)
        return MOV_FIX_INVALID;
    return t->left > MOV_FIX_ITEMS ? MOV_FIX_UNVERIFIED : 0;
}
/* The next entry, NULL if the card fails. Only while there is one left. */
static const uint8_t *mov_table_next(mov_table *t) {
    if (t->pos == t->have) {
        const uint32_t room = MOV_FIX_PIECE / t->width, n = t->left < room ? t->left : room;
        t->pos = 0;
        t->have = n * t->width;
        if (mov_read(t->fd, t->at, t->b, t->have))
            return NULL;
        t->at += t->have;
    }
    const uint8_t *entry = t->b + t->pos;
    t->pos += t->width;
    t->left--;
    return entry;
}
/* Do these bytes lie in one piece of picture data? */
static int mov_in_data(const mov_data *data, uint64_t at, uint64_t bytes) {
    if (at > UINT64_MAX - bytes)
        return 0;
    for (int i = 0; i < data->n; i++)
        if (at >= data->at[i] && at + bytes <= data->end[i])
            return 1;
    return 0;
}
/* Only the leading fields of H.264 RBSPs are needed. Remove emulation prevention
 * bytes as we read. Unsigned Exp-Golomb codes are bounded before shifting. */
typedef struct {
    const uint8_t *data;
    uint32_t left, zeros, byte, bits;
} mov_bits;
static int mov_bit(mov_bits *b) {
    if (!b->bits) {
        if (!b->left)
            return -1;
        if (b->zeros >= 2 && *b->data == 3) {
            b->data++;
            if (!--b->left || *b->data > 3)
                return -1;
            b->zeros = 0;
        }
        b->byte = *b->data++;
        b->left--;
        b->zeros = b->byte ? 0 : b->zeros + 1;
        b->bits = 8;
    }
    return (int)((b->byte >> --b->bits) & 1u);
}
static int mov_ue(mov_bits *b, uint32_t max, uint32_t *value) {
    uint32_t zeros = 0, v = 1;
    int bit;
    while ((bit = mov_bit(b)) == 0)
        if (++zeros > 31 || (1u << zeros) - 1 > max)
            return 0;
    if (bit < 0)
        return 0;
    for (uint32_t i = 0; i < zeros; i++) {
        if ((bit = mov_bit(b)) < 0)
            return 0;
        v = (v << 1) | (unsigned)bit;
    }
    *value = v - 1;
    return *value <= max;
}
typedef struct {
    uint32_t width, sps, pps[8]; /* one bit per possible ID, local to this description */
} mov_avc;
static int mov_set_id(mov_avc *avc, const uint8_t *nal, uint32_t len, int type) {
    mov_bits b = {.data = nal + 1, .left = len - 1};
    uint32_t id, ref;
    if (type == 7) {
        for (int i = 0; i < 24; i++) /* profile, constraints, level */
            if (mov_bit(&b) < 0)
                return 0;
        if (!mov_ue(&b, 31, &id))
            return 0;
        avc->sps |= 1u << id;
    } else {
        if (!mov_ue(&b, 255, &id) || !mov_ue(&b, 31, &ref) || !(avc->sps & (1u << ref)))
            return 0;
        avc->pps[id / 32] |= 1u << (id % 32);
    }
    return 1;
}
/* `count` parameter sets from *pos on, each behind a length of 2 bytes. type: the NAL unit it has to be, 0 any. 1: all of
 * them are there, and *pos is behind the last one. */
static int mov_param_sets(const uint8_t *b, uint32_t n, uint32_t *pos, uint32_t count, int type, mov_avc *avc) {
    const uint32_t least = type == 7 ? 4 : type == 8 ? 2 : 1; /* SPS needs header+profile+compat+level; PPS header+body */
    for (; count; count--) {
        if (n - *pos < 2)
            return 0;
        const uint32_t len = (uint32_t)b[*pos] << 8 | b[*pos + 1];
        *pos += 2;
        if (len < least || len > n - *pos || (b[*pos] & 0x80) || (type && (b[*pos] & 0x1f) != type))
            return 0;
        if (type && (!(b[*pos] & 0x60) || !mov_set_id(avc, b + *pos, len, type)))
            return 0;
        *pos += len;
    }
    return 1;
}
/* Parse the NAL length width and ID sets in the avcC (ISO 14496-15 AVCDecoderConfigurationRecord). */
static int mov_avc_config(int fd, const mov_span *box, mov_avc *avc) {
    const uint64_t size = box->size - box->head;
    uint8_t b[MOV_FIX_AVCC];
    if (size > sizeof b)
        return MOV_FIX_UNVERIFIED;
    if (size < 7)
        return MOV_FIX_INVALID;
    if (mov_read(fd, box->at + box->head, b, (size_t)size))
        return MOV_FIX_OPEN_ERR;
    const uint32_t n = (uint32_t)size, nsps = b[5] & 0x1f;
    uint32_t pos = 6;
    avc->width = (b[4] & 3) + 1;
    if (b[0] != 1 || (b[4] & 0xfc) != 0xfc || avc->width == 3 || (b[5] & 0xe0) != 0xe0) /* the version, and bits always set */
        return MOV_FIX_INVALID;
    if (!nsps || !mov_param_sets(b, n, &pos, nsps, 7, avc) || pos == n)
        return MOV_FIX_INVALID;
    const uint32_t npps = b[pos++];
    if (!npps || !mov_param_sets(b, n, &pos, npps, 8, avc))
        return MOV_FIX_INVALID;
    if (pos == n)
        return 0;
    /* Only the High profiles have more: chroma format, two bit depths, and SPS extensions. DJI leaves it out. */
    if (b[1] == 66 || b[1] == 77 || b[1] == 88 || n - pos < 4 || (b[pos] & 0xfc) != 0xfc || (b[pos + 1] & 0xf8) != 0xf8 ||
        (b[pos + 2] & 0xf8) != 0xf8)
        return MOV_FIX_INVALID;
    const uint32_t more = b[pos + 3];
    pos += 4;
    return mov_param_sets(b, n, &pos, more, 0, avc) && pos == n ? 0 : MOV_FIX_INVALID;
}
/* One sample description: 0 and its AVC configuration, or a MOV_FIX_ code. Behind the head that every video has come boxes that fill the
 * rest, and exactly one of them is the avcC. */
static int mov_description(int fd, const mov_span *entry, int *boxes, mov_avc *avc) {
    uint64_t at = entry->at + entry->head + MOV_FIX_VIDEO_HEAD;
    mov_span box = {0}, avcc = {0};
    uint8_t dim[4];
    int rc;
    if (entry->size - entry->head < MOV_FIX_VIDEO_HEAD)
        return MOV_FIX_INVALID;
    if (memcmp(entry->type, "avc1", 4) && memcmp(entry->type, "avc3", 4))
        return MOV_FIX_UNVERIFIED; /* it may well play, but we cannot tell */
    if (mov_read(fd, entry->at + entry->head + 24, dim, sizeof dim)) /* width and height, 16-bit each */
        return MOV_FIX_OPEN_ERR;
    if (!(dim[0] | dim[1]) || !(dim[2] | dim[3]))
        return MOV_FIX_INVALID;
    while ((rc = mov_next(fd, entry, &at, boxes, &box)) == 1)
        if (!memcmp(box.type, "avcC", 4)) {
            if (avcc.size) /* two of them: nobody knows which one a player takes */
                return MOV_FIX_INVALID;
            avcc = box;
        }
    return rc ? rc : avcc.size ? mov_avc_config(fd, &avcc, avc) : MOV_FIX_INVALID;
}
/* The sample descriptions, which say how the pictures are coded: 0 and how many there are, or a MOV_FIX_ code. Each is a
 * box, and together they fill the stsd. avc: for each of them, see mov_avc_config. */
static int mov_descriptions(int fd, const mov_span *stsd, int *boxes, uint32_t *count, mov_avc avc[MOV_FIX_DESCS]) {
    uint64_t at = stsd->at + stsd->head;
    uint8_t h[8];
    if (stsd->size - stsd->head < sizeof h)
        return MOV_FIX_INVALID;
    if (mov_read(fd, at, h, sizeof h))
        return MOV_FIX_OPEN_ERR;
    *count = mov_get(h + 4);
    if (!*count)
        return MOV_FIX_INVALID;
    if (*count > MOV_FIX_DESCS)
        return MOV_FIX_UNVERIFIED;
    mov_span entry = {0};
    uint32_t found = 0;
    int rc;
    at += sizeof h; /* the first one is here, and not right behind the head */
    while ((rc = mov_next(fd, stsd, &at, boxes, &entry)) == 1) {
        if (found == *count)
            return MOV_FIX_INVALID;
        if ((rc = mov_description(fd, &entry, boxes, &avc[found++])))
            return rc;
    }
    return rc ? rc : found == *count ? 0 : MOV_FIX_INVALID;
}
/* How long each picture is shown: 0 if the stts names exactly these pictures, in runs that are not empty, and they do not
 * all last 0; else a MOV_FIX_ code. */
static int mov_times_fit(int fd, const mov_span *stts, uint32_t pictures) {
    mov_table times;
    uint64_t ticks = 0;
    const int rc = mov_table_open(fd, stts, 8, 8, &times, NULL);
    if (rc)
        return rc;
    while (times.left) {
        const uint8_t *e = mov_table_next(&times);
        if (!e)
            return MOV_FIX_OPEN_ERR;
        const uint32_t run = mov_get(e);
        if (!run || run > pictures)
            return MOV_FIX_INVALID;
        pictures -= run;
        ticks += (uint64_t)run * mov_get(e + 4); /* all runs have at most 1,000,000 pictures, 32 bits each: no overflow */
    }
    return !pictures && ticks ? 0 : MOV_FIX_INVALID;
}
/* Check framing through the end of this sample. A delimiter, SEI or filler
 * alone cannot be a picture. Check the slice header through pic_parameter_set_id. */
static int mov_sample_nals_fit(int fd, uint64_t at, uint32_t size, const mov_avc *avc) {
    const uint32_t nal_w = avc->width;
    uint32_t pos = 0;
    int picture = 0;
    for (int nals = 0; pos < size; nals++) {
        uint8_t h[5];
        uint32_t len = 0;
        if (nals == MOV_FIX_NALS)
            return MOV_FIX_UNVERIFIED;
        if (size - pos <= nal_w) /* no room for a length and one byte */
            return MOV_FIX_INVALID;
        if (mov_read(fd, at + pos, h, nal_w + 1))
            return MOV_FIX_OPEN_ERR;
        for (uint32_t i = 0; i < nal_w; i++)
            len = len << 8 | h[i];
        pos += nal_w;
        if (!len || len > size - pos || (h[nal_w] & 0x80) || !(h[nal_w] & 0x1f))
            return MOV_FIX_INVALID;
        const unsigned type = h[nal_w] & 31;
        if (type == 1 || type == 5) {
            uint8_t bytes[24];
            const uint32_t take = len - 1 < sizeof bytes ? len - 1 : (uint32_t)sizeof bytes;
            if (len < 3 || (type == 5 && !(h[nal_w] & 0x60)))
                return MOV_FIX_INVALID;
            if (mov_read(fd, at + pos + 1, bytes, take))
                return MOV_FIX_OPEN_ERR;
            mov_bits b = {.data = bytes, .left = take};
            uint32_t first, kind, id;
            if (!mov_ue(&b, UINT32_MAX, &first) || !mov_ue(&b, 9, &kind) || !mov_ue(&b, 255, &id) ||
                !(avc->pps[id / 32] & (1u << (id % 32))))
                return MOV_FIX_INVALID;
            if (!first)
                picture = 1;
        } else if (type == 7 || type == 8) {
            /* In-band replacements could invalidate the avcC references. */
            return MOV_FIX_UNVERIFIED;
        }
        pos += len;
    }
    return picture ? 0 : MOV_FIX_INVALID;
}
/* What a player needs from the stbl. One of the two places, the rest always. */
enum { MOV_STSZ, MOV_STSC, MOV_STTS, MOV_STSD, MOV_STCO, MOV_CO64, MOV_TABLES };
/* Walks the pictures as a player does: the stsc says how many each chunk has and which of the `descriptions` they are coded
 * by (from 1 on), the stsz how long they are, the stco or co64 (wide) where the chunk is. 1: every chunk is in the picture
 * data, and no picture is left over or missing. A chunk may be empty (a picture of 0 bytes repeats the one before it), all
 * of them may not. The first picture of each description that has bytes is also checked against its AVC configuration. */
static int mov_pictures_fit(int fd, const mov_span *table, int wide, uint32_t descriptions, const mov_avc *avc,
                            const mov_data *data) {
    mov_table sizes, runs, places;
    uint32_t same = 0;
    int rc;
    if ((rc = mov_table_open(fd, &table[MOV_STSZ], 12, 4, &sizes, &same)) ||
        (rc = mov_table_open(fd, &table[MOV_STSC], 8, 12, &runs, NULL)) ||
        (rc = mov_table_open(fd, &table[wide ? MOV_CO64 : MOV_STCO], 8, wide ? 8 : 4, &places, NULL)) ||
        (rc = mov_times_fit(fd, &table[MOV_STTS], sizes.left)))
        return rc;
    const uint32_t chunks = places.left;
    uint32_t pictures = sizes.left, each = 0, desc = 0; /* not placed yet; in every chunk of this run, and its description */
    uint32_t checked = 0; /* a bit for each description whose first picture is looked at */
    uint64_t total = 0;
    const uint8_t *e = mov_table_next(&runs);
    if (!e)
        return MOV_FIX_OPEN_ERR;
    uint32_t turn = mov_get(e), then = mov_get(e + 4); /* the next run begins at this chunk, 0: there is none */
    uint32_t which = mov_get(e + 8);                   /* the description it names */
    if (turn != 1 || !then || !which || which > descriptions)
        return MOV_FIX_INVALID;
    for (uint32_t c = 1; c <= chunks; c++) {
        if (c == turn) {
            each = then;
            desc = which - 1;
            turn = 0;
            if (runs.left) {
                if (!(e = mov_table_next(&runs)))
                    return MOV_FIX_OPEN_ERR;
                turn = mov_get(e);
                then = mov_get(e + 4);
                which = mov_get(e + 8);
                if (turn <= c || turn > chunks || !then || !which || which > descriptions)
                    return MOV_FIX_INVALID;
            }
        }
        if (each > pictures)
            return MOV_FIX_INVALID;
        pictures -= each;
        uint64_t bytes = (uint64_t)each * same; /* at most 1,000,000 times 32 bits: no overflow, here and below */
        uint32_t first = same; /* the first picture here with any bytes: it begins the chunk, as those before it have none */
        for (uint32_t i = 0; !same && i < each; i++) {
            if (!(e = mov_table_next(&sizes)))
                return MOV_FIX_OPEN_ERR;
            const uint32_t size = mov_get(e);
            bytes += size;
            if (!first)
                first = size;
        }
        if (!(e = mov_table_next(&places)))
            return MOV_FIX_OPEN_ERR;
        const uint64_t place = wide ? (uint64_t)mov_get(e) << 32 | mov_get(e + 4) : mov_get(e);
        if (!mov_in_data(data, place, bytes))
            return MOV_FIX_INVALID;
        if (first && !(checked >> desc & 1)) {
            if ((rc = mov_sample_nals_fit(fd, place, first, &avc[desc])))
                return rc;
            checked |= 1u << desc;
        }
        total += bytes;
    }
    return !pictures && total ? 1 : MOV_FIX_INVALID;
}
/* mdhd and mvhd share the same layout up to the timescale (version 0: +12, version 1: +20). 0: nonzero timescale. */
static int mov_has_timescale(int fd, const mov_span *box) {
    const uint64_t size = box->size - box->head;
    uint8_t h[24];
    if (size < 20)
        return MOV_FIX_INVALID;
    if (mov_read(fd, box->at + box->head, h, size < 24 ? 16 : 24))
        return MOV_FIX_OPEN_ERR;
    if (h[0] == 0)
        return mov_get(h + 12) ? 0 : MOV_FIX_INVALID;
    if (h[0] == 1)
        return size >= 32 && mov_get(h + 20) ? 0 : MOV_FIX_INVALID;
    return MOV_FIX_UNVERIFIED;
}
/* Is this a video track with pictures: 1 yes, 0 it is no video track, else a MOV_FIX_ code. */
static int mov_has_pictures(int fd, const mov_span *trak, const mov_data *data, int *boxes) {
    static const char *const names[MOV_TABLES] = {"stsz", "stsc", "stts", "stsd", "stco", "co64"};
    mov_span mdia = {0}, minf = {0}, stbl = {0}, box = {0}, table[MOV_TABLES] = {{0}};
    uint32_t descriptions = 0;
    uint8_t v[4];
    mov_avc avc[MOV_FIX_DESCS] = {0};
    int rc = mov_first(fd, trak, "mdia", boxes, &mdia);
    if (rc != 1 || (rc = mov_first(fd, &mdia, "hdlr", boxes, &box)) != 1)
        return rc;
    if (box.size - box.head < 12)
        return MOV_FIX_INVALID;
    if (mov_read(fd, box.at + box.head + 8, v, 4))
        return MOV_FIX_OPEN_ERR;
    if (memcmp(v, "vide", 4))
        return 0;
    if ((rc = mov_first(fd, &mdia, "mdhd", boxes, &box)) != 1)
        return rc ? rc : MOV_FIX_INVALID;
    if ((rc = mov_has_timescale(fd, &box)))
        return rc;
    if ((rc = mov_first(fd, &mdia, "minf", boxes, &minf)) != 1 || (rc = mov_first(fd, &minf, "stbl", boxes, &stbl)) != 1)
        return rc;
    uint64_t at = 0;
    while ((rc = mov_next(fd, &stbl, &at, boxes, &box)) == 1)
        for (int i = 0; i < MOV_TABLES; i++)
            if (!memcmp(box.type, names[i], 4)) {
                if (table[i].size) /* two of them: nobody knows which one a player takes */
                    return MOV_FIX_INVALID;
                table[i] = box;
            }
    if (rc)
        return rc;
    for (int i = 0; i < MOV_STCO; i++)
        if (!table[i].size)
            return MOV_FIX_INVALID;
    const int wide = table[MOV_CO64].size != 0;
    if (wide == (table[MOV_STCO].size != 0)) /* one of the two, never both */
        return MOV_FIX_INVALID;
    if ((rc = mov_descriptions(fd, &table[MOV_STSD], boxes, &descriptions, avc)))
        return rc;
    return mov_pictures_fit(fd, table, wide, descriptions, avc, data);
}
/* 0: the index has a movie header with a timescale and a video track whose pictures are in the picture data. */
static int mov_validate_moov(int fd, const mov_span *moov, const mov_data *data) {
    uint64_t at = 0;
    mov_span box = {0};
    int boxes = 0, video = 0, mvhds = 0, rc;
    while ((rc = mov_next(fd, moov, &at, &boxes, &box)) == 1) {
        if (!memcmp(box.type, "mvhd", 4)) {
            if (++mvhds > 1)
                return MOV_FIX_INVALID;
            if ((rc = mov_has_timescale(fd, &box)))
                return rc;
            continue;
        }
        if (video || memcmp(box.type, "trak", 4))
            continue;
        const int has = mov_has_pictures(fd, &box, data, &boxes);
        if (has != 0 && has != 1)
            return has;
        video = has;
    }
    return rc ? rc : video && mvhds == 1 ? 0 : MOV_FIX_INVALID;
}
/* 0 if the structure passes, with *moov set to its only index. Changes nothing. */
static int mov_check(int fd, mov_span *moov) {
    const int64_t len = mov_fix_seek(fd, 0, SEEK_END);
    if (len < 0)
        return MOV_FIX_OPEN_ERR;
    const uint64_t end = (uint64_t)len;
    mov_data data = {0};
    int moovs = 0, boxes = 0;
    mov_span box = {0};
    for (uint64_t at = 0; at < end; at += box.size) {
        if (++boxes > MOV_FIX_BOXES)
            return MOV_FIX_UNVERIFIED;
        const int bad = mov_head(fd, at, end, &box);
        if (bad)
            return bad;
        if (!memcmp(box.type, "moov", 4)) {
            *moov = box;
            moovs++;
        } else if (!memcmp(box.type, "mdat", 4) && box.size > box.head) {
            if (data.n < MOV_FIX_MDATS) {
                data.at[data.n] = at + box.head;
                data.end[data.n] = at + box.size;
            }
            data.n++;
        }
    }
    if (!moovs)
        return MOV_FIX_INCOMPLETE;
    if (moovs > 1 || !data.n)
        return MOV_FIX_INVALID;
    if (data.n > MOV_FIX_MDATS)
        return MOV_FIX_UNVERIFIED;
    return mov_validate_moov(fd, moov, &data);
}
/* The right speed, in a file that mov_check found good. MOV_FIX_REPAIRED it has it, MOV_FIX_VALID_UNCHANGED left alone;
 * MOV_FIX_OPEN_ERR or MOV_FIX_WRITE_ERR (errno): the card failed, so nobody knows what is in the file now. */
static int mov_retime(int fd, const mov_span *index, uint64_t clip_ms) {
    if (index->head != 8 || index->size < 16) /* so its size is a 32-bit one */
        return MOV_FIX_VALID_UNCHANGED;
    const uint64_t moov = index->at;
    const uint32_t size = (uint32_t)index->size;
    uint32_t have = size < MOV_FIX_READ ? size : MOV_FIX_READ;
    uint8_t *b = malloc(have);
    int done = MOV_FIX_VALID_UNCHANGED, why;
    if (!b)
        goto out;
    if (mov_read(fd, moov, b, have)) {
        done = MOV_FIX_OPEN_ERR;
        goto out;
    }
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
        done = MOV_FIX_REPAIRED; /* by an earlier run */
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
    const int failed = mov_write(fd, moov + stts.at, b + stts.at, table) || mov_fix_sync(fd) ||
                       mov_write(fd, moov + mdhd.at + 12, b + mdhd.at + 12, 8) ||
                       mov_write(fd, moov + mvhd.at + 12, b + mvhd.at + 12, 8) ||
                       mov_write(fd, moov + tkhd.at + 20, b + tkhd.at + 20, 4) ||
                       mov_write(fd, moov + elst.at + 8, b + elst.at + 8, 4) || mov_fix_sync(fd);
    done = failed ? MOV_FIX_WRITE_ERR : MOV_FIX_REPAIRED;
out:
    why = errno;
    free(b);
    errno = why;
    return done;
}
/* Only for a clip that DJI's recorder has closed. clip_ms: its length as the recorder reported it.
 * Check the final observation against the descriptor used for all reads and writes.
 * Only standalone callers without a recording session pass NULL.
 * A MOV_FIX_ code; errno only with MOV_FIX_OPEN_ERR and MOV_FIX_WRITE_ERR. */
static int mov_fix_file_checked(const char *path, uint64_t clip_ms, const mov_guard *expected) {
    struct stat st;
    mov_span moov = {0};
    int fd = open(path, O_RDWR | MOV_FIX_FLAGS);
    if (fd < 0)
        return MOV_FIX_OPEN_ERR;
    int said = MOV_FIX_OPEN_ERR, why = EINVAL; /* a folder or a device */
    if (fstat(fd, &st))
        why = errno;
    else if (expected && (!S_ISREG(st.st_mode) || !mov_prev_is(&expected->id, &st) ||
                          (expected->fingerprint && mov_fingerprint(fd) != expected->fingerprint)))
        said = MOV_FIX_UNCHANGED;
    else if (S_ISREG(st.st_mode)) {
        said = mov_check(fd, &moov);
        if (!said)
            said = mov_retime(fd, &moov, clip_ms);
        why = errno;
        if (said == MOV_FIX_VALID_UNCHANGED || said == MOV_FIX_REPAIRED)
            mov_mark(fd); /* never in any other file: DJI may still have it open */
    }
    close(fd);
    if (said == MOV_FIX_OPEN_ERR || said == MOV_FIX_WRITE_ERR)
        errno = why;
    return said;
}
static inline int mov_fix_file(const char *path, uint64_t clip_ms) {
    return mov_fix_file_checked(path, clip_ms, NULL);
}
#endif
