/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Read only the two layouts produced by this project. */
#include "n3_mjdec.h"
#include "n3_mp4.h"
#if !defined(N3_REPLAY_TEST) || defined(N3_VDEC_TEST)
#define REPLAY_HW
#include "n3_vdec.h"
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#define REPLAY_AVI_MAX 54000u /* 15 min on the 60 fps AVI grid */
#define REPLAY_AVI_PICTURE 2097152u /* largest one replay_frame has room for */
#define REPLAY_HOLD (-2)       /* AVI placeholder: keep the previous picture for *delay */
#define REPLAY_MAX_DELAY 3000000u
#define REPLAY_HELD 8u         /* pictures inside the decoder: 2 with 3 frame threads */
#define REPLAY_TIMES 400u      /* decode times in steps of 0.25 ms, the last step holds all longer ones */
typedef struct {
    unsigned decoded, drawn, skipped, jumps, restarts;
    uint64_t clip_us, wall_from, draw_us, stall_us, lag_max;
    uint16_t decode[REPLAY_TIMES];
} replay_stats;
typedef struct {
    FILE *f;
    unsigned frames, index, fps, timescale;
    uint8_t *meta, *sizes, *timing;
    uint8_t *sync, *kind; /* MP4: key picture numbers, or without that table what each picture is (0: not looked yet) */
    unsigned keys;
    uint8_t config[528];
    unsigned config_size;
    /* The clip's clock (replay_pace) */
    uint64_t due;    /* when the next picture is to be shown */
    unsigned period; /* how long the last picture is shown */
    unsigned held[REPLAY_HELD], nheld; /* MP4: the same for the pictures inside the decoder, oldest first */
    int dropped;               /* the last picture was not drawn */
    unsigned cost, draw, mean; /* running means: decoding a picture, drawing one, showing one (us) */
    replay_stats all, part; /* the whole replay; since the last log line */
    /* Hardware decoder (replay_hw) */
    int hw;             /* it decodes this clip */
    unsigned sps_size;  /* of config */
    int again;          /* a decoder starts in the middle: config goes in front of the next picture, too */
    long data;          /* place of picture 0 in the file */
    unsigned next;      /* number of the next picture to be shown */
    unsigned hw_us;     /* this thread's work for the pictures inside, without drawing */
    unsigned hw_shown;
    const char *hw_why; /* why the clip is decoded in software although hw_replay is there */
} replay;
#ifndef REPLAY_HW
static void replay_hw_open(replay *r) { (void)r; }
#endif
static unsigned read_be(const uint8_t *p) {
    return ((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}
static int replay_open(replay *r, FILE *f) {
    uint8_t h[240];
    *r = (replay){.f = f};
    if (fread(h, 1, sizeof h, f) != sizeof h)
        return 0;
    if (!memcmp(h, "RIFF", 4) && !memcmp(h + 8, "AVI ", 4) && !memcmp(h + 188, "MJPG", 4) &&
        !memcmp(h + 236, "movi", 4) && mp4_le(h + 176) == 640 && mp4_le(h + 180) == 360) {
        r->fps = mp4_le(h + 132);
        r->frames = mp4_le(h + 140);
        return r->frames && r->frames <= REPLAY_AVI_MAX && r->fps && r->fps <= 120;
    }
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
                if (!j)
                    r->sps_size = len;
                a += len + 1;
            }
        }
        p += n;
    }
    if (!r->sync)
        r->kind = calloc(r->frames ? r->frames : 1, 1);
    r->data = (long)data;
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
    if (r->fps) {
        uint8_t header[8];
        if (fread(header, 1, 8, r->f) != 8 || memcmp(header, "00dc", 4))
            return -1;
        unsigned n = mp4_le(header + 4);
        *delay = 1000000 / r->fps;
        if (!n) /* placeholder for a frame the recorder dropped: hold the picture */
            return REPLAY_HOLD;
        if (n < 4 || n > cap || fread(dst, 1, n, r->f) != n || dst[0] != 255 || dst[1] != 216 ||
            dst[n - 2] != 255 || dst[n - 1] != 217)
            return -1;
        if (n & 1)
            fgetc(r->f);
        return n;
    }
    unsigned n = read_be(r->sizes + i * 4), skip = i && !r->again ? 0 : r->config_size;
    r->again = 0;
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
/* ---- Real-time pacing (issue #46) ----
 * The clip's clock never waits for the decoder. Being late does not matter by itself, so a replay
 * that falls behind loses as few pictures as it can:
 *  1. If it is enough to draw every second picture, a late one is decoded but not drawn.
 *  2. If it is not, every decoded picture is drawn, and once the replay is REPLAY_BEHIND_US late it
 *     goes on at the newest key picture that is due. What lies between is not decoded. The decoder
 *     is not flushed: to it this is a stream cut at a key picture, and the pictures it still holds
 *     come out as usual. The last one before the cut stays for the time that was left out.
 *  3. The clock restarts only for the time the SD card kept a read waiting (replay_frame), and in a
 *     clip more than REPLAY_RESYNC_US late that has no key picture to go to.
 * The hardware decoder does not wait for the drawing, so with it every picture is drawn (no rule 1).
 * In an AVI every picture stands alone: one that is late is left out for the newest that is due, not decoded.
 * The caller only asks once now >= due. */
#define REPLAY_BEHIND_US 250000u
#define REPLAY_RESYNC_US 1000000u
#define REPLAY_STALL_US 500000u /* a read that takes longer is a stall of the card */

/* Clip time of the next packet: behind the pictures the decoder still holds. */
static uint64_t replay_read_at(const replay *r) {
    uint64_t t = r->due;
    for (unsigned i = 0; i < r->nheld; i++)
        t += r->held[i];
    return t;
}
static void replay_hold(replay *r, unsigned us) {
    if (r->nheld == REPLAY_HELD) { /* the decoder swallowed a picture: keep the time */
        r->held[0] += r->held[1];
        memmove(r->held + 1, r->held + 2, (REPLAY_HELD - 2) * sizeof *r->held);
        r->nheld--;
    }
    r->held[r->nheld++] = us;
}
/* Capped, so that a gap in the clip does not count as slow pictures. */
static void replay_mean(unsigned *mean, uint64_t us) {
    if (us > 50000)
        us = 50000;
    *mean = *mean ? (*mean * 15u + (unsigned)us) / 16u : (unsigned)us;
}
static unsigned replay_release(replay *r) {
    if (!r->nheld)
        return r->period ? r->period : 16667;
    unsigned us = r->held[0];
    memmove(r->held, r->held + 1, --r->nheld * sizeof *r->held);
    return us;
}
static void replay_advance(replay *r, uint64_t us) {
    r->due += us;
    r->all.clip_us += us;
    r->part.clip_us += us;
}
/* Is picture i a key picture? at: its place in the file, read only without a sync table. */
static int replay_is_key(replay *r, unsigned i, long at) {
    if (r->sync) {
        unsigned lo = 0, hi = r->keys;
        while (lo < hi) {
            unsigned mid = (lo + hi) / 2;
            if (read_be(r->sync + mid * 4) < i + 1)
                lo = mid + 1;
            else
                hi = mid;
        }
        return lo < r->keys && read_be(r->sync + lo * 4) == i + 1;
    }
    if (!r->kind)
        return 0;
    if (!r->kind[i]) {
        uint8_t h[5];
        long left = (long)read_be(r->sizes + i * 4);
        r->kind[i] = 1;
        while (left >= 5 && !fseek(r->f, at, SEEK_SET) && fread(h, 1, 5, r->f) == 5) {
            const unsigned len = read_be(h), type = h[4] & 31;
            if (type == 5)
                r->kind[i] = 2;
            if (type == 5 || type == 1 || !len || (long)len > left - 4)
                break;
            at += 4 + (long)len;
            left -= 4 + (long)len;
        }
    }
    return r->kind[i] == 2;
}
/* Rule 2 above: move to the newest key picture that is due. */
static void replay_catch_up(replay *r, uint64_t now) {
    if (!r->sizes || now < r->due + REPLAY_BEHIND_US)
        return;
    const uint64_t from = replay_read_at(r);
    const long here = ftell(r->f);
    uint64_t t = from, key_t = from;
    long at = here, key_at = here;
    unsigned key = r->index;
    for (unsigned i = r->index; here >= 0 && i < r->frames && t <= now; i++) {
        if (i > r->index && replay_is_key(r, i, at)) {
            key = i;
            key_t = t;
            key_at = at;
        }
        at += (long)read_be(r->sizes + i * 4);
        t += replay_us(r, i);
    }
    if (here >= 0 && !r->sync) /* replay_is_key moved it */
        (void)fseek(r->f, here, SEEK_SET);
    if (key == r->index || fseek(r->f, key_at, SEEK_SET))
        return;
    r->all.jumps++;
    r->part.jumps++;
    r->all.skipped += key - r->index;
    r->part.skipped += key - r->index;
    r->index = key;
    if (r->nheld)
        r->held[r->nheld - 1] += (unsigned)(key_t - from);
    else
        replay_advance(r, key_t - from);
}
/* The same for an AVI. Placeholders keep the picture before them, so they count only if nothing else is due. */
static void replay_catch_up_avi(replay *r, uint64_t now) {
    if (now <= r->due + r->period)
        return;
    const long here = ftell(r->f);
    uint64_t t = r->due, to_t = t;
    long at = here, to_at = here;
    unsigned to = r->index;
    int real = 0;
    for (unsigned i = r->index; here >= 0 && i < r->frames && t <= now; i++, t += 1000000u / r->fps) {
        uint8_t h[8];
        if (fseek(r->f, at, SEEK_SET) || fread(h, 1, 8, r->f) != 8 || memcmp(h, "00dc", 4))
            break; /* replay_next ends the replay there */
        const unsigned n = mp4_le(h + 4);
        if (n > REPLAY_AVI_PICTURE)
            break;
        if (n || !real) {
            to = i;
            to_t = t;
            to_at = at;
        }
        real |= n != 0;
        at += 8 + (long)(n + (n & 1u));
    }
    if (here < 0 || fseek(r->f, to_at, SEEK_SET) || to == r->index)
        return;
    r->all.jumps++;
    r->part.jumps++;
    r->all.skipped += to - r->index;
    r->part.skipped += to - r->index;
    r->index = to;
    replay_advance(r, to_t - r->due);
}
static void replay_restart(replay *r, uint64_t due) {
    r->due = due;
    r->all.restarts++;
    r->part.restarts++;
}
/* Before each picture. 1: draw it. */
static int replay_pace(replay *r, uint64_t now) {
    if (!r->all.decoded)
        return 1;
    if (r->fps)
        replay_catch_up_avi(r, now);
    else
        replay_catch_up(r, now);
    const uint64_t lag = now > r->due ? now - r->due : 0;
    if (lag > r->all.lag_max)
        r->all.lag_max = lag;
    if (lag > r->part.lag_max)
        r->part.lag_max = lag;
    if (r->fps)
        return 1;
    if (now > replay_read_at(r) + REPLAY_RESYNC_US)
        replay_restart(r, now);
    else if (!r->hw && r->period && lag > r->period && !r->dropped && r->cost + r->draw / 2 < r->mean) {
        r->dropped = 1;
        return 0;
    }
    r->dropped = 0;
    return 1;
}
/* After each picture: decoding took decode_us, and it is shown for delay from r->due. */
static void replay_count(replay *r, unsigned decode_us, unsigned delay) {
    replay_stats *s[2] = {&r->all, &r->part};
    const unsigned step = decode_us / 250u < REPLAY_TIMES ? decode_us / 250u : REPLAY_TIMES - 1;
    for (int i = 0; i < 2; i++) {
        s[i]->decoded++;
        if (s[i]->decode[step] < UINT16_MAX)
            s[i]->decode[step]++;
    }
    replay_mean(&r->cost, decode_us);
    r->period = delay;
    replay_advance(r, delay);
}
static unsigned replay_decode_us(const replay_stats *s, unsigned percent) {
    unsigned n = 0, k = 0, i = 0;
    for (unsigned j = 0; j < REPLAY_TIMES; j++)
        n += s->decode[j];
    for (; i < REPLAY_TIMES && n; i++)
        if ((k += s->decode[i]) * 100u >= n * percent)
            break;
    return n ? i * 250u + 125u : 0;
}
#define REPLAY_LOG_US 2000000u
/* Every 2 s, and for the whole replay at its end. speed: clip time over wall time. */
static void replay_log(replay *r, uint64_t now, int end) {
    const replay_stats *s = end ? &r->all : &r->part;
    const uint64_t wall = now - s->wall_from;
    if (!s->wall_from || !s->decoded || !wall || (!end && wall < REPLAY_LOG_US))
        return;
    char hw[96] = "";
    if (r->hw_why)
        snprintf(hw, sizeof hw, " hw_pictures=%u hw_error=\"%s\"", r->hw_shown, r->hw_why);
    fprintf(stderr,
            "Replay%s: clip_ms=%llu wall_ms=%llu speed=%.3f decode_us=%u/%u draw_us=%u decoded=%u drawn=%u "
            "undrawn=%u skipped=%u jumps=%u restarts=%u stall_ms=%u lag_max_ms=%u frame=%u/%u decoder=%s%s\n",
            end ? " total" : "", (unsigned long long)(s->clip_us / 1000u), (unsigned long long)(wall / 1000u),
            (double)s->clip_us / (double)wall, replay_decode_us(s, 50), replay_decode_us(s, 95),
            s->drawn ? (unsigned)(s->draw_us / s->drawn) : 0u, s->decoded, s->drawn, s->decoded - s->drawn, s->skipped,
            s->jumps, s->restarts, (unsigned)(s->stall_us / 1000u), (unsigned)(s->lag_max / 1000u), r->index, r->frames,
            r->hw ? "hw" : "sw", hw);
    r->part = (replay_stats){.wall_from = now};
}

/* ---- Decoded 4:2:0 planes straight into an NV12 surface of the same size ----
 * What goes on top (the banner) is composed per row in ordinary memory and then copied:
 * the display surface is never read back (it is not cached). Same row convention as
 * render_rows: chroma row c is composed as display row 2c with chroma = 1. */
#define PLAY_NV12_MAX_W 1920u
typedef struct {
    int (*on_row)(const void *ctx, int y, int chroma);
    void (*compose)(uint8_t *row, int y, int chroma, const void *ctx);
    const void *ctx;
} play_overlay;
static void play_uv_row(uint8_t *dst, const uint8_t *u, const uint8_t *v, unsigned n) {
    unsigned x = 0;
#if defined(__aarch64__)
    for (; x + 16 <= n; x += 16) {
        uint8x16x2_t uv = {{vld1q_u8(u + x), vld1q_u8(v + x)}};
        vst2q_u8(dst + 2 * x, uv);
    }
#endif
    for (; x < n; x++) {
        dst[2 * x] = u[x];
        dst[2 * x + 1] = v[x];
    }
}
static int play_to_nv12(uint8_t *const plane[3], const int stride[3], unsigned w, unsigned h,
                        uint8_t *dst, unsigned dst_stride, const play_overlay *ov) {
    uint8_t row[PLAY_NV12_MAX_W];
    if (!w || w > PLAY_NV12_MAX_W || w > dst_stride || (w | h) & 1)
        return 0;
    uint8_t *uv = dst + (size_t)dst_stride * h;
    for (unsigned y = 0; y < h; y++) {
        const uint8_t *luma = plane[0] + (size_t)y * stride[0];
        if (ov && ov->on_row(ov->ctx, (int)y, 0)) {
            memcpy(row, luma, w);
            ov->compose(row, (int)y, 0, ov->ctx);
            luma = row;
        }
        memcpy(dst + (size_t)y * dst_stride, luma, w);
        if (!(y & 1))
            continue;
        unsigned c = y / 2;
        uint8_t *to = uv + (size_t)c * dst_stride;
        int top = ov && ov->on_row(ov->ctx, (int)y - 1, 1);
        play_uv_row(top ? row : to, plane[1] + (size_t)c * stride[1], plane[2] + (size_t)c * stride[2], w / 2);
        if (top) {
            ov->compose(row, (int)y - 1, 1, ov->ctx);
            memcpy(to, row, w);
        }
    }
    return 1;
}
#if !defined(N3_REPLAY_TEST) || defined(N3_REPLAY_FAKE_DECODER) /* the test brings its own h264_open */
/* ABI used by the N3 system libavcodec. AVPacket +0x18 is data, +0x2c is size. */
typedef struct {
    uint8_t *data[8];
    int stride[8];
    void *ext;
    int w, h, samples, format;
} frame_prefix;
static struct {
    void *lib, *ctx;
    frame_prefix *frame;
    void (*free_ctx)(void **);
    void (*free_frame)(frame_prefix **);
    void (*packet_init)(void *);
    int (*decode)(void *, frame_prefix *, int *, void *);
} av;
static void replay_close(replay *r) {
#ifdef REPLAY_HW
    vdec_stop();
#endif
    if (av.frame)
        av.free_frame(&av.frame);
    if (av.ctx)
        av.free_ctx(&av.ctx);
    if (r->f)
        fclose(r->f);
    free(r->meta);
    free(r->kind);
    *r = (replay){0};
}
static int h264_open(void);
static int h264_start(int cheap);
#ifndef N3_REPLAY_TEST
/* AVDictionary helpers live in libavutil; a dlsym on libavcodec's handle also searches
 * its dependencies. Without them the decoder opens single-threaded as before. */
static void *av_util_sym(const char *name) {
    void *f = dlsym(av.lib, name);
    if (!f)
        f = dlsym(RTLD_DEFAULT, name);
    if (!f) {
        void *util = dlopen("libavutil.so", RTLD_NOW);
        if (util)
            f = dlsym(util, name); /* left open: libavcodec keeps it loaded anyway */
    }
    return f;
}
/* A single A55 decodes 1080p60 H.264 at ~20 fps (issue #46): ask for frame threads.
 * Options go through an AVDictionary by name, so no AVCodecContext offset is needed. */
#define REPLAY_DECODE_THREADS "3"
/* cheap: without the deblocking filter. Our encoder uses it, and leaving it out took 21-24 % off the
 * decoding time on a PC (not yet measured on the goggles). In 20 s of a clip the luma stayed at 39 dB PSNR
 * or better, and the error ends at the next key picture (0.5 s). The N3's libavcodec has the option and
 * the value in the same AVOption table as "threads". */
static int h264_start(int cheap) {
    if (!av.lib)
        av.lib = dlopen("libavcodec.so", RTLD_NOW);
    if (!av.lib)
        return 0;
    void (*reg)(void) = dlsym(av.lib, "avcodec_register_all");
    void *(*find)(const char *) = dlsym(av.lib, "avcodec_find_decoder_by_name");
    void *(*alloc)(void *) = dlsym(av.lib, "avcodec_alloc_context3");
    int (*start)(void *, void *, void **) = dlsym(av.lib, "avcodec_open2");
    frame_prefix *(*frame)(void) = dlsym(av.lib, "av_frame_alloc");
    int (*dict_set)(void **, const char *, const char *, int) = av_util_sym("av_dict_set");
    void (*dict_free)(void **) = av_util_sym("av_dict_free");
    av.free_ctx = dlsym(av.lib, "avcodec_free_context");
    av.free_frame = dlsym(av.lib, "av_frame_free");
    av.decode = dlsym(av.lib, "avcodec_decode_video2");
    av.packet_init = dlsym(av.lib, "av_init_packet");
    if (!reg || !find || !alloc || !start || !frame || !av.free_ctx || !av.free_frame || !av.decode ||
        !av.packet_init)
        return 0;
    reg();
    void *decoder = find("h264");
    if (!decoder || !(av.ctx = alloc(decoder)) || !(av.frame = frame()))
        return 0;
    void *opts = NULL;
    int threaded = dict_set && dict_free && dict_set(&opts, "threads", REPLAY_DECODE_THREADS, 0) >= 0 &&
                   dict_set(&opts, "thread_type", "frame", 0) >= 0;
    cheap = cheap && threaded && dict_set(&opts, "skip_loop_filter", "all", 0) >= 0;
    if (!threaded && dict_free)
        dict_free(&opts);
    /* The display thread is pinned to core 3 and the decoder's threads, started in
     * avcodec_open2, inherit that: let them use cores 1-3 (never the USB core 0), then
     * put the display thread back. */
    cpu_set_t pinned, wide;
    int repin = threaded && !sched_getaffinity(0, sizeof pinned, &pinned);
    if (repin) {
        CPU_ZERO(&wide);
        for (int i = 1; i <= 3; i++)
            CPU_SET(i, &wide);
        repin = !sched_setaffinity(0, sizeof wide, &wide);
    }
    int rc = start(av.ctx, decoder, threaded ? &opts : NULL);
    if (repin)
        (void)sched_setaffinity(0, sizeof pinned, &pinned);
    if (dict_free)
        dict_free(&opts); /* avcodec_open2 leaves the options it did not take */
    fprintf(stderr, "Replay H.264 decoder: %s%s (rc=%d)\n",
            threaded ? REPLAY_DECODE_THREADS " frame threads" : "1 thread, no av_dict_set",
            cheap ? ", no deblocking" : "", rc);
    return !rc;
}
static int h264_open(void) {
    if (h264_start(1))
        return 1;
    if (av.frame)
        av.free_frame(&av.frame);
    if (av.ctx)
        av.free_ctx(&av.ctx);
    return h264_start(0);
}
#endif
#define REPLAY_NOT_YET 3
#ifdef REPLAY_HW
/* The decoder's picture is NV12 already. It lies in ordinary cached memory, read only. */
static void play_copy_nv12(const vdec_picture *v, uint8_t *dst, unsigned dst_stride, const play_overlay *ov) {
    uint8_t row[VDEC_W];
    for (unsigned y = 0; y < VDEC_H; y++)
        for (int chroma = 0; chroma <= (int)(y & 1); chroma++) {
            const uint8_t *from = chroma ? v->uv + (size_t)(y / 2) * v->uv_stride : v->y + (size_t)y * v->y_stride;
            const int at = (int)y - chroma; /* as in play_to_nv12 */
            if (ov && ov->on_row(ov->ctx, at, chroma)) {
                memcpy(row, from, VDEC_W);
                ov->compose(row, at, chroma, ov->ctx);
                from = row;
            }
            memcpy(dst + (size_t)(chroma ? VDEC_H + y / 2 : y) * dst_stride, from, VDEC_W);
        }
}
/* After replay_open, on the clip service's thread. Without the bench file it does nothing. */
static void replay_hw_open(replay *r) {
    if (!vdec.wanted || r->fps)
        return;
    r->hw_why = vdec_unfit(r->config + 4, r->sps_size);
    for (unsigned i = 0; i < r->frames && !r->hw_why; i++)
        if (read_be(r->sizes + i * 4) > VDEC_STRM_BYTES - sizeof r->config)
            r->hw_why = "picture too large";
    if (r->hw_why)
        return;
    r->hw = vdec_start();
    if (!r->hw)
        r->hw_why = vdec.why;
}
/* The decoder failed. The software one goes on at the next key picture that was not shown yet: at most half a second
 * later, or at the start if nothing was. The clip's clock keeps running (replay_pace). */
static void replay_to_software(replay *r) {
    long at = r->data;
    uint64_t left_out = 0;
    unsigned i = 0;
    for (; i < r->frames && (i < r->next || !replay_is_key(r, i, at)); i++) {
        if (i >= r->next)
            left_out += replay_us(r, i);
        at += (long)read_be(r->sizes + i * 4);
    }
    const unsigned n = i - r->next;
    r->all.skipped += n;
    r->part.skipped += n;
    replay_advance(r, left_out);
    r->index = fseek(r->f, at, SEEK_SET) ? r->frames : i;
    r->nheld = 0;
    r->again = 1;
    r->hw = 0;
    r->hw_why = vdec.why;
}
/* replay_frame on the hardware decoder. It is kept VDEC_AHEAD pictures ahead, so the next one is ready when it is due.
 * 2: picture shown (or left out, show == 0), REPLAY_NOT_YET: ask again, 0: end, -1: the decoder failed. Never waits for
 * the decoder, only for the card. */
static int replay_hw(replay *r, int show, uint8_t *nv12, unsigned nv12_stride, const play_overlay *ov, uint8_t *data,
                     unsigned cap) {
    if (vdec.fd < 0) /* sending failed in the last call, which has set r->next */
        return -1;
    uint64_t from = now_us();
    vdec_picture v;
    r->next = vdec.n ? vdec.no[0] : r->index;
    const int got = vdec_take(&v, 0);
    if (got < 0)
        return -1;
    if (got) {
        const uint64_t taken = now_us();
        const int first = !r->all.decoded;
        r->hw_us += (unsigned)(taken - from);
        if (first)
            r->due = r->all.wall_from = r->part.wall_from = taken;
        replay_count(r, first ? 0 : r->hw_us, replay_release(r));
        r->hw_us = 0;
        r->hw_shown++;
        if (show)
            play_copy_nv12(&v, nv12, nv12_stride, ov);
        vdec_give_back(v.frame);
        from = now_us();
        if (show) {
            replay_mean(&r->draw, from - taken);
            r->all.drawn++;
            r->part.drawn++;
            r->all.draw_us += from - taken;
            r->part.draw_us += from - taken;
        }
    } else if (r->index >= r->frames &&
               (!vdec.n || (r->all.decoded && vdec_now() - vdec.since > VDEC_LAST_US))) {
        return 0;
    }
    r->next = vdec.n ? vdec.no[0] : r->index;
    while (vdec.n < VDEC_AHEAD && r->index < r->frames) {
        unsigned delay = 0;
        const uint64_t read = now_us();
        const int len = replay_next(r, data, cap, &delay);
        const uint64_t waited = now_us() - read;
        if (len <= 0) { /* a broken end, or the card is gone: what is inside is still shown */
            r->frames = r->index - 1;
            break;
        }
        replay_mean(&r->mean, delay);
        if (waited > REPLAY_STALL_US && r->all.decoded) {
            replay_restart(r, r->due + waited);
            from += waited;
            r->all.stall_us += waited;
            r->part.stall_us += waited;
        }
        vdec_lower_level(data, (unsigned)len);
        if (!vdec_send(data, (unsigned)len, r->index - 1))
            return got ? 2 : -1; /* the next call fails, too, and starts the software */
        replay_hold(r, delay);
    }
    r->hw_us += (unsigned)(now_us() - from);
    return got ? 2 : REPLAY_NOT_YET;
}
#endif
/* Decode the next picture and set r->due to the end of it. AVI (640x360 MJPEG): into canvas, returns 1.
 * MP4 (1920x1080 H.264): straight into the NV12 surface nv12 with the overlay on top, returns 2; with
 * show == 0 the picture is decoded (later ones refer to it) but not drawn. 0: end or error.
 * Frame threads hand pictures back a few packets late (got == 0 at first); at the end of
 * the clip empty packets drain them. Each is shown for its own time (r->held).
 * REPLAY_NOT_YET: only with the hardware decoder, nothing was drawn; ask again. */
static int replay_frame(replay *r, int show, uint32_t *canvas, uint8_t *nv12, unsigned nv12_stride,
                        const play_overlay *ov) {
    static uint8_t data[REPLAY_AVI_PICTURE + 64];
    unsigned delay = 0;
    const int first = !r->all.decoded;
#ifdef REPLAY_HW
    if (r->hw) {
        const int got = replay_hw(r, show, nv12, nv12_stride, ov, data, sizeof data - 64);
        if (got >= 0)
            return got;
        replay_to_software(r);
        return r->index < r->frames ? REPLAY_NOT_YET : 0;
    }
#endif
    if (!r->fps && !av.ctx && !h264_open())
        return 0;
    uint64_t start = now_us();
    for (int got = 0; !got;) {
        const uint64_t read = now_us();
        int len = replay_next(r, data, sizeof data - 64, &delay);
        const uint64_t waited = now_us() - read;
        if (len)
            replay_mean(&r->mean, delay);
        if (waited > REPLAY_STALL_US && !first) {
            replay_restart(r, r->due + waited);
            start += waited;
            r->all.stall_us += waited;
            r->part.stall_us += waited;
        }
        if (r->fps) {
            if (len != REPLAY_HOLD && (len <= 0 || mjd_decode(data, len, canvas, 640, 360)))
                return 0;
            break;
        }
        if (len < 0)
            return 0;
        struct {
            uint64_t prefix[3];
            uint8_t *data;
            int pad[3];
            int size;
            uint64_t rest[24];
        } pkt = {0};
        av.packet_init(&pkt);
        if (len) {
            memset(data + len, 0, 64);
            pkt.data = data;
            pkt.size = len;
            replay_hold(r, delay);
        }
        if (av.decode(av.ctx, av.frame, &got, &pkt) < 0 || (!len && !got))
            return 0;
        if (got)
            delay = replay_release(r);
    }
    const uint64_t decoded = now_us();
    if (first) /* the clock starts with the first picture, not with the opening of the decoder */
        r->due = r->all.wall_from = r->part.wall_from = decoded;
    replay_count(r, first ? 0 : (unsigned)(decoded - start), delay);
    if (!r->fps) {
        const frame_prefix *v = av.frame;
        if (v->w != 1920 || v->h != 1080 || (v->format != 0 && v->format != 12))
            return 0;
        for (int j = 0; j < 3; j++)
            if (!v->data[j] || v->stride[j] < (j ? 960 : 1920) || v->stride[j] > 8192)
                return 0;
        if (show && !play_to_nv12(v->data, v->stride, 1920, 1080, nv12, nv12_stride, ov))
            return 0;
    }
    if (show) {
        const uint64_t took = now_us() - decoded;
        replay_mean(&r->draw, took);
        r->all.drawn++;
        r->part.drawn++;
        r->all.draw_us += took;
        r->part.draw_us += took;
    }
    return r->fps ? 1 : 2;
}
#ifdef REPLAY_HW
/* ---- n3_analog_disp --vdec-check CLIP ----
 * Decodes a clip (its first 30 s) with the hardware as fast as it goes and shows nothing. Then the software decoder, here
 * with its deblocking filter, takes the first pictures again: H.264 is exact, so every one must be the same byte for byte.
 * That proves the layout of the frames, their cache handling and their order. 0: all well. */
#define VDEC_CHECK_ALL 1800u
#define VDEC_CHECK_SAME 120u
static uint64_t vdec_sum(const uint8_t *nv12) {
    uint64_t sum = 1469598103934665603ull, eight;
    for (unsigned y = 0; y < VDEC_H * 3 / 2; y++)
        for (unsigned x = 0; x < VDEC_W; x += 8) {
            memcpy(&eight, nv12 + (size_t)y * VDEC_STRIDE + x, 8);
            sum = (sum ^ eight) * 1099511628211ull;
        }
    return sum;
}
static int vdec_check(const char *path) {
    static uint64_t sums[VDEC_CHECK_SAME];
    const char *busy = vdec_session();
    if (busy) {
        printf("vdec-check: %s is running, stop it first\n", busy);
        return 1;
    }
    uint8_t *nv12 = malloc((size_t)VDEC_STRIDE * VDEC_H * 3 / 2);
    unsigned n = 0, same = 0, soft = 0, differs = 0, left = 0;
    int ok = nv12 != NULL;
    const unsigned free_before = vdec_mem_free();
    vdec.wanted = 1;
    for (int hw = 1; hw >= 0 && ok; hw--) {
        replay r = {0};
        FILE *f = fopen(path, "rb");
        if (!f || !replay_open(&r, f)) {
            printf("vdec-check: %s is not a clip of ours\n", path);
            ok = 0;
        } else if (hw) {
            replay_hw_open(&r);
            const uint64_t from = now_us();
            const unsigned free_open = vdec_mem_free();
            for (int got = 0; r.hw && n < VDEC_CHECK_ALL && (got = replay_frame(&r, 1, NULL, nv12, VDEC_STRIDE, NULL));) {
                if (got == REPLAY_NOT_YET)
                    usleep(200);
                else if (n++ < VDEC_CHECK_SAME)
                    sums[n - 1] = vdec_sum(nv12);
            }
            const uint64_t us = now_us() - from;
            ok = r.hw && n == (r.frames < VDEC_CHECK_ALL ? r.frames : VDEC_CHECK_ALL);
            left = r.frames;
            printf("vdec-check: hardware: pictures=%u of %u ms=%llu fps=%.1f copy_us=%u stamps=%s mem_free_mb=%u/%u "
                   "error=\"%s\"\n",
                   n, left, (unsigned long long)(us / 1000u), us ? n * 1e6 / (double)us : 0.0,
                   r.all.drawn ? (unsigned)(r.all.draw_us / r.all.drawn) : 0u, vdec.stamps > 0 ? "yes" : "no",
                   free_before >> 10, free_open >> 10, r.hw_why ? r.hw_why : "");
        } else if (h264_start(0)) {
            while (soft < n && soft < VDEC_CHECK_SAME && replay_frame(&r, 1, NULL, nv12, VDEC_STRIDE, NULL) == 2) {
                const int equal = vdec_sum(nv12) == sums[soft++];
                same += equal;
                if (!equal && !differs)
                    differs = soft;
            }
            printf("vdec-check: against software: same=%u of %u first_different=%u\n", same, soft, differs);
            ok = soft && same == soft;
        } else {
            printf("vdec-check: no software decoder to compare with\n");
            ok = 0;
        }
        replay_close(&r);
    }
    const uint64_t from = vdec_now();
    while (!vdec_reap() && vdec_now() - from < 2 * VDEC_GONE_US)
        usleep(5000);
    printf("vdec-check: process %s, mem_free_mb=%u\nvdec-check: %s\n",
           vdec.old ? "still runs" : vdec.old_killed ? "killed" : "ended by itself", vdec_mem_free() >> 10,
           ok && !vdec.old ? "OK" : "FAILED");
    free(nv12);
    return !(ok && !vdec.old);
}
#endif
#endif
