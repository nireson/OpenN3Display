/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The changes of the film that has to come before the bench file fast_lock is used (n3_lcd_film.c): is the LCD ever black when the
 * controller's output stays off for 0, 2, 4 or 6 ms? A round is three changes, 0.6 s apart: from 60 Hz to 59.94 Hz with the delay,
 * from 59.94 Hz to itself with the delay, and back to 60 Hz without one. The code of the changes is the watcher's own.
 *
 * film_alone() is the caller's: 0 when DJI's UI is there. */
#ifndef N3_LCD_FILM_H
#define N3_LCD_FILM_H
#include "../n3_lcd_phase.h"

#define N3_FILM_STEP_US 600000u
#define N3_FILM_FAULTS 3
static struct n3_film {
    int rounds, only;   /* only: one delay in us for all rounds, below 0: 0, 2, 4 and 6 ms in turn */
    int round, delay, part; /* what the picture says: round 1..., its delay in us, and the next change of the round, 1 to 3 */
    int over;
} *film;                /* in shared memory */

static int film_alone(void);

/* In the watcher's process, in place of n3_lcd_control. */
static void n3_film_watch(pid_t owner)
{
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    while (n3_lcd_live(owner) && !n3_lcd_vsync_near(now_us() - 40000u, 1)) usleep(10000); /* the picture is there */
    if (!n3_lcd_live(owner)) return;
    const int fd = open("/dev/dji_display", O_RDWR | O_CLOEXEC);
    if (fd < 0 || !n3_regs_open() || n3_regs_now() != 0 || !n3_lcd_driver_has(fd, &stock)) {
        fprintf(stderr, "LCDFILM the LCD's controller cannot be used\n");
        if (fd >= 0) close(fd);
        film->over = 1;
        return;
    }
    n3_lcd_mask(1);
    const uint64_t begun = now_us();
    int owned = 0, faults = 0;
    usleep(N3_FILM_STEP_US);
    for (int i = 0; i < film->rounds && faults < N3_FILM_FAULTS && n3_lcd_live(owner); ++i) {
        int done = 1;
        film->round = i + 1;
        film->delay = n3_lcd_fixed = film->only >= 0 ? film->only : i % 4 * 2000;
        for (int part = 1; part <= 2 && done == 1; ++part) {
            film->part = part;
            usleep(N3_FILM_STEP_US);
            if (!n3_lcd_live(owner) || !film_alone() || !n3_lcd_announce()) { done = 3; break; }
            fprintf(stderr, "LCDFILM %.2f s: round %d, change %d, delay %d us\n", (double)(now_us() - begun) / 1e6, i + 1, part, n3_lcd_fixed);
            n3_lcd_own(owned = 1);
            done = n3_lcd_restarts(owner, fd, &stock, &tuned, 0);
        }
        if (done == 1) {
            film->part = 3;
            usleep(N3_FILM_STEP_US);
            if (!n3_lcd_apply(fd, &stock)) break;
        }
        if (done < 0 || done > 1) break; /* n3_lcd_finish does the rest */
        n3_lcd_own(owned = 0);
        if (n3_lcd_no_delay) { /* a fault, and the driver has started the display again: the next round tells how often */
            n3_lcd_no_delay = n3_lcd_by_driver = 0;
            ++faults;
        }
    }
    fprintf(stderr, "LCDFILM over after %.0f s: %d of %d rounds, %d faults, %u changes\n", (double)(now_us() - begun) / 1e6, film->round, film->rounds, faults,
            __atomic_load_n(&n3_lcd->changes, __ATOMIC_RELAXED));
    n3_lcd_finish(fd, &stock, owned);
    film->over = 1;
}

/* From the process that shows the picture, before it starts DJI's library and its threads. rounds: at most 30, about a minute. */
static int n3_film_start(int rounds, int only)
{
    n3_lcd = mmap(NULL, sizeof *n3_lcd, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    film = mmap(NULL, sizeof *film, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (n3_lcd == MAP_FAILED || film == MAP_FAILED) return 0;
    film->rounds = rounds < 1 ? 1 : rounds > 30 ? 30 : rounds;
    film->only = only > (int)N3_REGS_DELAY_MAX ? (int)N3_REGS_DELAY_MAX : only;
    n3_lcd->fast = 1;                 /* n3_lcd_quiet guards against a dark LCD */
    n3_lcd->hold = N3_LCD_HOLD_OVER;
    n3_lcd_fork(n3_film_watch);
    return n3_lcd != NULL;
}
#endif
