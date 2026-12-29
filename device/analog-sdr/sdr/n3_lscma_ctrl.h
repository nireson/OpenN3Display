/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_lscma_ctrl.h - when the antenna weights of the radio hook have to start again (n3_mrc4_ls.h, ODJI_CAP_LSCMA).
 *
 * The weights hold on to one signal and null the rest. The radio cannot tell which of two carriers is the video: when an
 * interferer was there first, they hold on to that. Only the decoder can say so: loud, steady, and no line has sync. Then
 * this counts up, the count goes to the hook in FM flag bits 24 to 26, and the weights start at a right angle to what they
 * followed. If that was not the video either, the next start comes after twice the time, 8 s at most.
 *
 * One step per stream epoch (4 fields, 68 to 82 ms), on the thread that reads the stream:
 *   dbm      level as on the display, with the gain counted in. Receiver noise reads about -66.
 *   video    a field with sync came in the last N3_LSCMA_VIDEO_US: cvbs_out_t.locked, and an accepted H edge on
 *            N3_LSCMA_ON_TIME % of its lines. The decoder goes on closing fields over noise, wideband interference and
 *            foreign carriers. In the test they are locked for the first 130 ms (cvbs.c gives up after 2,000 lines without
 *            a tracked edge) and none has an H edge; with a picture 78 % of the lines and more have one, also with
 *            interference as loud as the video. A few false edges can hold the lock, hence both. The limit is that of
 *            cvbs.c for a coasting field.
 *   settled  0 while the level belongs to the last gain or the input is overloaded: the gain loop has to finish first.
 *
 * What does not count up: a picture, a level under N3_LSCMA_DBM_MIN (nothing received, or a weak transmitter that has just
 * been lost), a level that moves by more than N3_LSCMA_SPREAD_DB (fading), a channel or antenna that has just been changed
 * (n3_lscma_reset). A foreign analog transmitter on the same channel has sync: it is a picture to this rule too.
 */
#ifndef N3_LSCMA_CTRL_H
#define N3_LSCMA_CTRL_H

#define N3_LSCMA_DBM_MIN     (-58)
#define N3_LSCMA_SPREAD_DB   8
#define N3_LSCMA_WAIT_US     500000ull     /* first wait; a decoder that has a signal locks sooner */
#define N3_LSCMA_WAIT_MAX_US 8000000ull
#define N3_LSCMA_HELD_US     1000000ull    /* a picture this long: the next wait is the first one again */
#define N3_LSCMA_VIDEO_US    250000ull
#define N3_LSCMA_ON_TIME     10            /* % of the active lines with an accepted H edge */

struct n3_lscma_ctrl {
    unsigned long long since_us;           /* start of the loud time without a picture, 0: none */
    unsigned long long video_us;           /* start of the picture, 0: none */
    unsigned long long wait_us;
    int lo, hi;                            /* levels seen since since_us */
    unsigned count;                        /* 0..7, what the hook gets */
};

/* New channel, antenna, radio setup or stream. The count stays: the hook compares it with that of its last job. */
static inline void n3_lscma_reset(struct n3_lscma_ctrl *c)
{
    c->since_us = c->video_us = 0ull;
    c->wait_us = N3_LSCMA_WAIT_US;
}

/* Returns 1 when it has counted up. now_us never goes back. */
static inline int n3_lscma_step(struct n3_lscma_ctrl *c, unsigned long long now_us, int dbm, int video, int settled)
{
    if (dbm > 0) dbm = 0;
    if (video) {
        c->since_us = 0ull;
        if (!c->video_us) c->video_us = now_us;
        else if (now_us - c->video_us >= N3_LSCMA_HELD_US) c->wait_us = N3_LSCMA_WAIT_US;
        return 0;
    }
    c->video_us = 0ull;
    if (!settled || dbm < N3_LSCMA_DBM_MIN) {
        c->since_us = 0ull;
        return 0;
    }
    if (c->since_us) {
        if (dbm < c->lo) c->lo = dbm;
        if (dbm > c->hi) c->hi = dbm;
    }
    if (!c->since_us || c->hi - c->lo > N3_LSCMA_SPREAD_DB) {
        c->since_us = now_us;
        c->lo = c->hi = dbm;
        return 0;
    }
    if (now_us - c->since_us < c->wait_us) return 0;
    c->since_us = now_us;
    c->lo = c->hi = dbm;
    c->wait_us = c->wait_us * 2ull > N3_LSCMA_WAIT_MAX_US ? N3_LSCMA_WAIT_MAX_US : c->wait_us * 2ull;
    c->count = (c->count + 1u) & 7u;
    return 1;
}

#endif /* N3_LSCMA_CTRL_H */
