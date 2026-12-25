/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Beam (old_latency_mode 2, the Ultra of round 1): when a surface may go to VIDEO0 with only its upper rows drawn. No drawing, files or clock.
 *
 * The LCD (59.94 Hz, 1155 lines) starts a surface at a VSYNC and takes 8.1 ms to reach row BEAM_CUT. The rows
 * below it need the end of the field, so the surface goes out as soon as the rows above the cut are ready and
 * the others are drawn in the meantime. Any doubt about the time left means a complete frame instead. */
#ifndef N3_BEAM_H
#define N3_BEAM_H
#include <stdint.h>

#define BEAM_CUT 560
#define BEAM_PERIOD_US 16683u
#define BEAM_SCAN_TO_CUT_US 8088u   /* BEAM_CUT of 1155 lines */
#define BEAM_SCAN_RESERVE_US 1800u  /* drawing the lower rows takes 1.2 ms and starts before the deadline */
#define BEAM_LATCH_US 1250u         /* a push closer to the VSYNC can miss it (seen from 1.1 ms) */
#define BEAM_JITTER_US 2000u        /* between two fields of a steady signal: up to 1.9 ms on two antennas */
#define BEAM_READY_FLOOR_US 2000u   /* end of the field until it is decoded, measured 2.1 ms */
#define BEAM_DRAW_FLOOR_US 2200u    /* the lower rows, measured 1.2 ms, seldom 2.7 */
#define BEAM_HOLD_US 1000000u       /* after a field that came late */
#define BEAM_AGAIN 60u              /* fields since Beam ran in which it may begin again without waiting for the queue */
enum { BEAM_HEALTHY = 10,           /* steady fields before the first try */
       BEAM_PAUSE = 4,              /* complete fields after a fallback, */
       BEAM_STABLE = 3,             /* the last of them good for Beam */
       BEAM_SKIP_FIRST = 8, BEAM_SKIP_MAX = 512 };

/* Why a field was not sent early. LATE: it was, but its lower rows were not ready in time. */
typedef enum { BEAM_GO, BEAM_WAIT, BEAM_PHASE, BEAM_MARGIN, BEAM_QUEUE, BEAM_LATE, BEAM_REASONS } beam_reason;

typedef struct {
    uint32_t gen, healthy;                  /* last complete field, steady fields up to it */
    uint64_t end, hold_until;               /* the field's last samples */
    uint64_t ready_peak, draw_peak;         /* slowly falling maxima */
    uint32_t decided, sent, resume, good_gen, good;
    uint32_t blocked_gen, skip_gen, blocked, need;
    int replace;                            /* see beam_decide */
    uint32_t replaced_gen, entry_gen;       /* the last field that took a late one's place; and one that did so to begin again */
    int poor;                               /* the last field had few sync pulses on time */
    uint32_t trouble;                       /* fields that ended Beam for lack of time, or came late */
    /* since the last report */
    uint32_t fields, replaced, count[BEAM_REASONS];
    uint64_t early_sum, margin_min;
} beam_state;

static uint64_t beam_peak(uint64_t old, uint64_t seen, uint64_t floor)
{
    uint64_t v = old - old / 24u;
    if (v < seen) v = seen;
    return v < floor ? floor : v;
}

/* Every complete field. steady: NTSC fields; good: its sync pulses came on time; end: its last samples; seen: when it was
 * decoded. A sudden change of light spoils the sync of one field while the fields go on ending on time: one such field
 * does not end Beam, two in a row do. */
static void beam_field(beam_state *b, uint32_t gen, int steady, int good, uint64_t end, uint64_t seen)
{
    const uint64_t step = end - b->end;
    const int forgiven = !good && !b->poor && b->healthy >= BEAM_HEALTHY;
    b->poor = !good;
    if (!steady || !(good || forgiven) || !b->end || gen != b->gen + 1u || seen < end ||
        step < BEAM_PERIOD_US - BEAM_JITTER_US || step > BEAM_PERIOD_US + BEAM_JITTER_US) b->healthy = 0;
    else if (b->healthy < BEAM_HEALTHY) b->healthy++;
    b->gen = gen;
    b->end = end;
    if (steady && good && seen >= end) b->ready_peak = beam_peak(b->ready_peak, seen - end, BEAM_READY_FLOOR_US);
}

/* Only single NTSC fields. A PAL one is never sent early, so its rows must not wait at BEAM_CUT for that: after a change from
 * an NTSC to a PAL drone the LCD keeps its timing for up to 45 s. */
static int beam_can_send(uint32_t height, int single) { return height == 240u && single; }

/* 1 if the field being decoded may go early. locked: the sync of the last complete field was good. */
static int beam_sync(const beam_state *b, int locked) { return locked || (b->poor && b->healthy >= BEAM_HEALTHY); }

/* vs: the last VSYNC, 0 if unknown. */
static beam_reason beam_time(const beam_state *b, uint32_t gen, uint64_t now, uint64_t vs, uint64_t *deadline)
{
    *deadline = 0;
    if (now < b->hold_until || b->healthy < BEAM_HEALTHY || gen != b->gen + 1u) return BEAM_WAIT;
    if (!vs || now < vs || now - vs >= BEAM_PERIOD_US - BEAM_LATCH_US) return BEAM_PHASE;
    const uint64_t ready = b->end + BEAM_PERIOD_US + b->ready_peak;
    const uint64_t draw = b->draw_peak > BEAM_DRAW_FLOOR_US ? b->draw_peak : BEAM_DRAW_FLOOR_US;
    *deadline = vs + BEAM_PERIOD_US + BEAM_SCAN_TO_CUT_US - BEAM_SCAN_RESERVE_US;
    return (ready > now ? ready : now) + draw <= *deadline ? BEAM_GO : BEAM_MARGIN;
}

/* Once per field, with the rows above the cut drawn. queue_free: VIDEO0 holds only the frame on the LCD.
 *
 * replace: now and then the display takes a surface one refresh late. When two are ready VIDEO0 shows the newer one and
 * gives both others back, so this field may go out early all the same and takes the late one's place. If the next decision
 * finds the queue busy again it falls back. After a pause the complete frames keep the queue busy, each one refresh late, so
 * Beam begins again in the same way: once a second at most, and only if it ran in the last second. */
static beam_reason beam_decide(beam_state *b, uint32_t gen, uint64_t now, uint64_t vs, int queue_free, uint64_t *deadline)
{
    const int running = b->sent && b->sent + 1u == gen;
    beam_reason r = beam_time(b, gen, now, vs, deadline);
    b->decided = gen;
    if (running) {
        if (r == BEAM_GO && !queue_free) {
            if (b->replace && b->replaced_gen + 1u != gen) {
                b->replaced_gen = gen;
                b->replaced++;
            } else r = BEAM_QUEUE;
        }
        if (r == BEAM_PHASE || r == BEAM_MARGIN) b->trouble++;
        if (r != BEAM_GO) {
            b->resume = gen + BEAM_PAUSE;
            b->good = 0;
        }
    } else if (r != BEAM_GO) {
        b->good = 0;
    } else {
        b->good = b->good && b->good_gen + 1u == gen ? b->good + 1u : 1u;
        b->good_gen = gen;
        /* resume is at most BEAM_PAUSE fields away. Farther: the receiver started again and counts from 1. */
        const uint32_t pause = b->resume ? b->resume - gen : 0;
        if ((pause && pause <= BEAM_PAUSE) || b->good < BEAM_STABLE) r = BEAM_WAIT;
        else if (!queue_free) {
            if (b->replace && b->sent && gen - b->sent <= BEAM_AGAIN && (!b->entry_gen || gen - b->entry_gen > BEAM_AGAIN)) {
                b->entry_gen = b->replaced_gen = gen;
                b->replaced++;
            } else r = BEAM_QUEUE;
        }
    }
    if (r == BEAM_QUEUE) b->blocked_gen = gen;
    b->count[r]++;
    return r;
}

static void beam_sent(beam_state *b, uint32_t gen)
{
    b->sent = gen;
    b->blocked = b->need = 0;
}

/* A complete frame that reaches the LCD one refresh late keeps VIDEO0 full, and so does every one after it: the
 * entry would never come. 1: leave this frame out. The fields between two tries double. */
static int beam_skip(beam_state *b, uint32_t gen)
{
    if (!gen || b->blocked_gen != gen) { b->blocked = 0; return 0; }
    if (!b->need) b->need = BEAM_SKIP_FIRST;
    b->blocked = b->blocked && b->skip_gen + 1u == gen ? b->blocked + 1u : 1u;
    b->skip_gen = gen;
    if (b->blocked < b->need) return 0;
    b->blocked = 0;
    if (b->need < BEAM_SKIP_MAX) b->need *= 2u;
    return 1;
}

/* The field sent early at `sent`: its lower rows were drawn from begin to finish, or not at all (drawn 0). */
static void beam_done(beam_state *b, uint64_t sent, uint64_t begin, uint64_t finish, uint64_t deadline, int drawn)
{
    if (drawn) {
        b->draw_peak = beam_peak(b->draw_peak, finish - begin, BEAM_DRAW_FLOOR_US);
        const uint64_t margin = finish < deadline ? deadline - finish : 0;
        if (!b->fields || margin < b->margin_min) b->margin_min = margin;
        b->early_sum += finish - sent;
        b->fields++;
    }
    if (drawn && finish <= deadline) return;
    b->count[BEAM_LATE]++;
    b->trouble++;
    b->hold_until = finish + BEAM_HOLD_US;
    b->healthy = 0;
    b->resume = b->sent + 1u + BEAM_PAUSE;
    b->sent = 0;
}

static void beam_report_reset(beam_state *b)
{
    b->fields = b->replaced = 0;
    b->early_sum = b->margin_min = 0;
    for (int i = 0; i < BEAM_REASONS; i++) b->count[i] = 0;
}

/* Ultra on a weak signal. A complete frame in Ultra's LCD phase waits for the next refresh, and below -62 dB the HUD shows its
 * left corner: anything drawn turns Beam off, so there Standard is faster. The first loss of sync, or the mean of the last
 * seconds, gives Standard for 30 s and until the signal has been good for 3 s. The mean, because a weak signal jumps by 10 dB
 * from one reading to the next. Each way costs two timing changes of the LCD. */
#define ULTRA_WEAK_DB (-62)
#define ULTRA_GOOD_DB (-61)
#define ULTRA_MEAN_US 2000000ull
#define ULTRA_HOLD_US 30000000ull
#define ULTRA_GOOD_US 3000000ull
typedef struct { uint64_t tuned, picture, good, held, at; float db; } ultra_hold; /* since when, 0: not so now; the mean and its time */

static void ultra_since(uint64_t *since, int so, uint64_t now)
{
    if (!so) *since = 0;
    else if (!*since) *since = now;
}

/* 1 while Ultra runs as Standard. tuned: when the channel was set. menu: open, where another antenna or bandwidth
 * costs signal and sync too. */
static int ultra_held(ultra_hold *h, uint64_t tuned, int locked, int db, int menu, uint64_t now)
{
    if (tuned != h->tuned || !h->at) *h = (ultra_hold){ .tuned = tuned, .at = now, .db = (float)db };
    const uint64_t dt = now - h->at;
    if (!menu || h->held) h->db += ((float)db - h->db) * (dt < ULTRA_MEAN_US ? (float)dt / (float)ULTRA_MEAN_US : 1.0f);
    h->at = now;
    if (!h->held) {
        const int had = h->picture && now - h->picture >= ULTRA_GOOD_US; /* a picture on this channel before */
        if (had && !menu && (h->db < ULTRA_WEAK_DB || (!locked && db < ULTRA_WEAK_DB))) {
            h->held = now;
            h->good = 0;
        } else if (!had) ultra_since(&h->picture, locked, now); /* once is enough: a weak one loses its sync all the time */
    } else {
        ultra_since(&h->good, locked && h->db >= ULTRA_GOOD_DB, now);
        if (now - h->held >= ULTRA_HOLD_US && h->good && now - h->good >= ULTRA_GOOD_US) {
            h->picture = h->good;
            h->held = 0;
        }
    }
    return h->held != 0;
}

/* ---- Early rows (the bench file early_rows) ----
 * The same idea with other rules. The surface goes out with its first rows drawn, and every later row has its own deadline
 * ahead of the LCD's scan. Rows that are not decoded by then come from the last complete field, for this one refresh, and the
 * next field goes on as always. What counts is that the fields end on time, not how good their sync is. 480-line frames go
 * early too, and what is drawn on the picture goes with its rows. */
#define EARLY_SCAN_US 500u      /* the display may read so far ahead of the row it lights. ASSUMPTION: never filmed */
#define EARLY_OLD_US 300u       /* to draw EARLY_BLOCK rows of the last complete field */
#define EARLY_BLOCK 16          /* rows at a time: after each the scan and the decoder are looked at */
#define EARLY_JITTER_US 3000    /* a field this far from its time is still on time */
#define EARLY_STEADY 4u         /* fields on time before the first early one */
#define EARLY_BELOW_US 1500     /* so far out of the range asked for early rows go on, until the watcher corrects the phase; */
#define EARLY_ABOVE_US 500      /* less at the other end: there the phase for complete frames begins */
#define EARLY_REPORTS 5u        /* 10 s of 2 s reports */
#define EARLY_GOOD_REPORTS 90u  /* 3 minutes */
#define EARLY_FIELDS 60u        /* a report with fewer says nothing */
#define EARLY_REPEATS 4u        /* % of repeated pictures complete frames have on a weak signal too. MODEL */
/* early_hold: rows from here on are the ones of the last strips */
#define EARLY_HOLD_FROM 720
#define EARLY_HOLD_BLOCK 8

typedef enum { EARLY_GO, EARLY_WAIT, EARLY_PHASE, EARLY_MARGIN, EARLY_QUEUE, EARLY_REASONS } early_reason;

/* first: rows in the surface when it goes out. vsync, least, most: from the end of a field to the VSYNC that starts showing it,
 * the wish and its range. share: % of early fields below which complete frames are the faster way. */
typedef struct { int first, vsync_us, least_us, most_us; uint32_t share; } early_level;
static const early_level early_levels[4] = {
    { 0, 0, 0, 0, 0 },
    { BEAM_CUT, 1500, 900, 3500, 85 },    /* the old Ultra's phase */
    { 2, -2800, -3200, 0, 65 },           /* the first of six strips */
    { 2, -7400, -7900, -4600, 40 },       /* of eight */
};

/* The number a bench file holds, with nothing but blanks around it; 0: it is not one from lo to hi. */
static int early_number(const char *text, int length, int lo, int hi)
{
    int i = 0, v = 0, digits = 0;
    while (i < length && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) i++;
    const int zero = i < length && text[i] == '0'; /* the receiver reads one digit */
    for (; i < length && text[i] >= '0' && text[i] <= '9' && digits < 5; i++, digits++) v = v * 10 + text[i] - '0';
    while (i < length && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) i++;
    return digits && i == length && v >= lo && v <= hi && !zero ? v : 0;
}

typedef struct {
    int level, hold;                      /* the bench files; 0: off */
    uint64_t end;                         /* the last field's, smoothed */
    uint32_t gen, steady;                 /* the last complete field, those on time up to it */
    int odd;                              /* the last one was not */
    int in_phase;                         /* the last VSYNC looked at was in the range */
    uint32_t decided, sent, replaced_gen;
    int whole;                            /* complete frames because of the signal */
    uint32_t moves, low, good;            /* to them, in this session; bad or good reports in a row */
    uint32_t whole_fields, whole_repeats; /* complete frames with the LCD in step */
    /* since the last report */
    uint32_t fields, early, late, torn;   /* fields that could go early, that did; late strips; rows the scan passed too soon */
    uint32_t count[EARLY_REASONS];
    int left_us, left_known;              /* least time from drawing a row to the scan */
} early_state;

/* When the scan is at row y of the surface that starts at the VSYNC v. */
static uint64_t early_scan(uint64_t v, int y) { return v + (uint64_t)y * BEAM_PERIOD_US / 1155u; }

/* Rows from y on must come from the last complete field if they are not decoded now. */
static uint64_t early_old_at(const early_state *e, uint64_t v, int y)
{
    if (e->hold && y >= EARLY_HOLD_FROM) return early_scan(v, y) + BEAM_PERIOD_US; /* the film is to show what comes too late */
    return early_scan(v, y) - EARLY_SCAN_US - EARLY_OLD_US;
}

/* early_hold: not before this. */
static uint64_t early_hold_until(const early_state *e, uint64_t v, int y)
{
    return e->hold && y >= EARLY_HOLD_FROM ? early_scan(v, y - e->hold) : 0;
}

/* A loss of samples, another channel: the fields' time has to be found again. */
static void early_restart(early_state *e) { e->steady = 0; e->end = 0; }

/* Every complete field. ntsc: 240 lines, or the 480-line frame made of them. end: its last samples. One field alone that
 * ends at another time changes nothing; a missing one, or two of them, mean lost samples. */
static void early_field(early_state *e, uint32_t gen, int ntsc, uint64_t end)
{
    const uint64_t due = e->end + BEAM_PERIOD_US;
    const int64_t off = (int64_t)(end - due);
    if (e->in_phase && ntsc && gen != e->decided && gen == e->gen + 1u) { /* complete before there was a moment to decide */
        e->fields++;
        e->count[EARLY_MARGIN]++;
    }
    if (!ntsc || !end) {
        early_restart(e);
    } else if (!e->end || gen != e->gen + 1u) {
        e->steady = 0;
        e->end = end;
        e->odd = 0;
    } else if (off >= -EARLY_JITTER_US && off <= EARLY_JITTER_US) {
        e->end = due + (uint64_t)(off / 8);
        if (e->steady < EARLY_STEADY) e->steady++;
        e->odd = 0;
    } else if (!e->odd && e->steady >= EARLY_STEADY) {
        e->end = due;
        e->odd = 1;
    } else {
        e->steady = 0;
        e->end = end;
        e->odd = 0;
    }
    e->gen = gen;
}

/* Once per field, with its first rows drawn. vs: a VSYNC up to now, 0: the LCD is not in step. held: surfaces VIDEO0 has.
 * vsync: the one this surface will start at. As with Beam a surface may take the place of one that still waits, but not
 * twice in a row: then the display is behind. */
static early_reason early_decide(early_state *e, uint32_t gen, uint64_t now, uint64_t vs, int held, uint64_t *vsync)
{
    const early_level *const l = &early_levels[e->level];
    const uint64_t end = e->end + BEAM_PERIOD_US;
    early_reason r = EARLY_GO;
    *vsync = 0;
    e->decided = gen;
    if (!vs) {
        e->in_phase = 0;
        r = EARLY_PHASE;
    } else if (!e->end || gen != e->gen + 1u || e->steady < EARLY_STEADY) {
        r = EARLY_WAIT;
    } else {
        /* the VSYNC nearest to where this field's belongs */
        const int64_t off = (int64_t)(end - vs) + l->vsync_us;
        const int64_t n = (off + (off < 0 ? -(int64_t)BEAM_PERIOD_US : (int64_t)BEAM_PERIOD_US) / 2) / (int64_t)BEAM_PERIOD_US;
        const uint64_t v = vs + (uint64_t)(n * (int64_t)BEAM_PERIOD_US);
        const int64_t after = (int64_t)(v - end);
        *vsync = v;
        e->in_phase = after >= l->least_us - EARLY_BELOW_US && after <= l->most_us + EARLY_ABOVE_US;
        if (!e->in_phase) r = EARLY_PHASE;
        else if (now + BEAM_LATCH_US > v || now + BEAM_PERIOD_US < v) r = EARLY_MARGIN;
        else if (held > 1 && (held > 2 || e->replaced_gen + 1u == gen)) r = EARLY_QUEUE;
        else if (held > 1) e->replaced_gen = gen;
    }
    e->count[r]++;
    if (e->in_phase) e->fields++;
    if (r == EARLY_GO) {
        e->sent = gen;
        e->early++;
    }
    return r;
}

/* Rows [y0, y1) are in the surface since `at`. */
static void early_drawn(early_state *e, uint64_t v, int y0, int y1, uint64_t at)
{
    const int left = (int)((int64_t)early_scan(v, y0) - (int64_t)at);
    if (!e->left_known || left < e->left_us) e->left_us = left;
    e->left_known = 1;
    for (int y = y0; y < y1 && early_scan(v, y) < at; y++) e->torn++;
}

/* To complete frames, once in a session: each way costs changes of the LCD's timing. 0: that was so already. */
static int early_give_way(early_state *e)
{
    if (!e->level || e->whole || e->moves) return 0;
    e->whole = 1;
    e->moves++;
    e->low = e->good = 0;
    return 1;
}

/* With every report. in_step: the LCD all the time; pictures, repeats: those judged, and refreshes without a new one; good: a
 * steady signal. 1: the signal is too weak for early rows, complete frames from now on. Starts the next report. */
static int early_report(early_state *e, int in_step, uint32_t pictures, uint32_t repeats, int good)
{
    const uint32_t fields = e->fields, early = e->early;
    e->fields = e->early = e->late = e->torn = 0;
    for (int i = 0; i < EARLY_REASONS; i++) e->count[i] = 0;
    e->left_us = e->left_known = 0;
    if (!e->level) return 0;
    if (e->whole) {
        e->good = good ? e->good + 1u : 0;
        return 0;
    }
    if (fields < EARLY_FIELDS) { /* complete frames for another reason: the menu, or the LCD has another phase */
        if (in_step && !fields && pictures >= EARLY_FIELDS) {
            if (e->whole_fields >= 60u * 120u) { e->whole_fields /= 2u; e->whole_repeats /= 2u; }
            e->whole_fields += pictures;
            e->whole_repeats += repeats;
        }
        e->low = 0;
        return 0;
    }
    const uint32_t seen = e->whole_fields >= EARLY_REPORTS * EARLY_FIELDS ? e->whole_repeats * 100u / e->whole_fields : 0;
    const uint32_t most = seen > EARLY_REPEATS ? seen : EARLY_REPEATS;
    e->low = early * 100u < fields * early_levels[e->level].share || (pictures >= EARLY_FIELDS && repeats * 100u > pictures * most) ? e->low + 1u : 0;
    return e->low >= EARLY_REPORTS && early_give_way(e);
}

/* Back to early rows after 3 good minutes, when nobody sees the change: hidden: no picture, or the menu is open. */
static void early_back(early_state *e, int hidden)
{
    if (e->whole && hidden && e->good >= EARLY_GOOD_REPORTS) e->whole = 0;
}

#endif
