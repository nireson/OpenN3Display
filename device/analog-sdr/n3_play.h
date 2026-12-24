/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Read only the two layouts produced by this project. */
#include "n3_mjdec.h"
#include "n3_mp4.h"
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
} replay;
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
                a += len + 1;
            }
        }
        p += n;
    }
    if (!r->sync)
        r->kind = calloc(r->frames ? r->frames : 1, 1);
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
    else if (r->period && lag > r->period && !r->dropped && r->cost + r->draw / 2 < r->mean) {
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
    fprintf(stderr,
            "Replay%s: clip_ms=%llu wall_ms=%llu speed=%.3f decode_us=%u/%u draw_us=%u decoded=%u drawn=%u "
            "undrawn=%u skipped=%u jumps=%u restarts=%u stall_ms=%u lag_max_ms=%u frame=%u/%u\n",
            end ? " total" : "", (unsigned long long)(s->clip_us / 1000u), (unsigned long long)(wall / 1000u),
            (double)s->clip_us / (double)wall, replay_decode_us(s, 50), replay_decode_us(s, 95),
            s->drawn ? (unsigned)(s->draw_us / s->drawn) : 0u, s->decoded, s->drawn, s->decoded - s->drawn, s->skipped,
            s->jumps, s->restarts, (unsigned)(s->stall_us / 1000u), (unsigned)(s->lag_max / 1000u), r->index, r->frames);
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
/* Decode the next picture and set r->due to the end of it. AVI (640x360 MJPEG): into canvas, returns 1.
 * MP4 (1920x1080 H.264): straight into the NV12 surface nv12 with the overlay on top, returns 2; with
 * show == 0 the picture is decoded (later ones refer to it) but not drawn. 0: end or error.
 * Frame threads hand pictures back a few packets late (got == 0 at first); at the end of
 * the clip empty packets drain them. Each is shown for its own time (r->held). */
static int replay_frame(replay *r, int show, uint32_t *canvas, uint8_t *nv12, unsigned nv12_stride,
                        const play_overlay *ov) {
    static uint8_t data[REPLAY_AVI_PICTURE + 64];
    unsigned delay = 0;
    const int first = !r->all.decoded;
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
#endif
