/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bench tool, not in the bundle: shows how late a row may still be written into the surface that the LCD is drawing (n3_scan_plan.h).
 * It never changes the LCD's timing. Run by n3_lcd_film.sh, never beside DJI's UI or an Analog session.
 *
 *   n3_scan_film [LOOPS] [SECONDS]      (2 loops, 4 s for each time ahead; at most 100 s in all)
 *
 * The number in the middle is the time ahead of the scan in ms, the squares under it count the loops. Left blocks: white when they
 * were in time, black when not. Right blocks: the same for the colour, red or grey. It can be read by eye.
 * One white flash among black blocks is a surface that VIDEO0 kept for a second refresh; the log counts those as "kept".
 *
 * License: GPL-3.0-or-later, see LICENSE; linking permission in THIRD_PARTY_NOTICES.md 1.1. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static inline uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}
#include "../n3_lcd_restore.h" /* only for the lock and the names of the marks */
#include "n3_scan_plan.h"

#define W 1920
#define H 1080
#define STRIDE 2048
#define N_BUFS 4
#define LIMIT_US 110000000u /* whatever happens */
#define WIDE 360            /* a block */
#define LEFT 240
#define RIGHT 1320
enum { BLACK = 16, BACK = 90, GREY = 150, WHITE = 235, RED_U = 90, RED_V = 210 };

/* DJI's UI has a socket named 0x1c00. No list, no film. */
static int film_alone(void)
{
    char line[256];
    FILE *f = fopen("/proc/net/unix", "re");
    int lines = 0, ui = 0;
    while (f && fgets(line, sizeof line, f)) {
        lines++;
        ui |= strstr(line, "0x1c00") != NULL;
    }
    if (f) fclose(f);
    if (ui || !lines) fprintf(stderr, "SCANFILM %s\n", ui ? "DJI's UI is there" : "cannot see whether DJI's UI is there");
    return lines && !ui;
}

static volatile sig_atomic_t stopped;
static void on_signal(int sig) { (void)sig; stopped = 1; }

static pthread_mutex_t clock_lock = PTHREAD_MUTEX_INITIALIZER;
static scan_clock vsyncs;
static int on_vsync(void *dev, void *event, void *user)
{
    (void)dev; (void)event; (void)user;
    const uint64_t at = now_us();
    static int raised;
    const struct sched_param above = { .sched_priority = 45 };
    if (!raised++ && sched_setscheduler(0, SCHED_FIFO, &above)) fprintf(stderr, "SCANFILM callback priority unchanged\n");
    pthread_mutex_lock(&clock_lock);
    scan_stamp(&vsyncs, (double)at);
    pthread_mutex_unlock(&clock_lock);
    return 0;
}
static scan_clock clock_now(void)
{
    pthread_mutex_lock(&clock_lock);
    const scan_clock c = vsyncs;
    pthread_mutex_unlock(&clock_lock);
    return c;
}

/* A descriptor that came back retires the earlier ones too. */
static void *desc[N_BUFS];
static uint32_t pushed_as[N_BUFS], returned;
static uint64_t pushed_at[N_BUFS];
static int pushed_step[N_BUFS]; /* -1: do not count */
static uint32_t kept[SCAN_STEPS]; /* VIDEO0 showed the surface before once more */
static uint32_t told[N_BUFS];
static void replaced(int i, uint32_t n) /* push n, in surface i, was never shown; both ways to see it count once */
{
    if (pushed_step[i] >= 0 && __atomic_exchange_n(&told[i], n, __ATOMIC_ACQ_REL) != n) __atomic_add_fetch(&kept[pushed_step[i]], 1, __ATOMIC_RELAXED);
}
static int recycle(void *inst, int8_t plane, void *fb, void *user)
{
    (void)inst; (void)plane; (void)user;
    for (int i = 0; i < N_BUFS; ++i) {
        const uint32_t n = __atomic_load_n(&pushed_as[i], __ATOMIC_ACQUIRE);
        if (fb == desc[i] && (int32_t)(n - __atomic_load_n(&returned, __ATOMIC_RELAXED)) > 0) {
            /* Shown for one refresh it comes back a refresh and SCAN_PUSH_US after its push; replaced while it waited, a refresh after it. */
            if (now_us() - pushed_at[i] < (uint64_t)(SCAN_PERIOD_US + SCAN_PUSH_US / 2)) replaced(i, n);
            __atomic_store_n(&returned, n, __ATOMIC_RELEASE);
        }
    }
    return 0;
}
static int is_free(int slot) { return (int32_t)(pushed_as[slot] - __atomic_load_n(&returned, __ATOMIC_ACQUIRE)) <= 0; }

static void sleep_until(uint64_t at)
{
    uint64_t now;
    while ((now = now_us()) < at)
        if (at - now > 400u) usleep((useconds_t)(at - now - 300u));
}

/* The memory is not cached; this empties the core's write buffer. */
static void written(void)
{
#ifdef __aarch64__
    __asm__ volatile("dsb st" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static void box(uint8_t *y, int left, int top, int w, int h, uint8_t luma)
{
    for (int r = top; r < top + h; ++r) memset(y + r * STRIDE + left, luma, (size_t)w);
}

/* 100 x 180, of seven bars */
static void digit(uint8_t *y, int left, int top, int n)
{
    static const uint8_t bars[10] = { 0x77, 0x24, 0x5d, 0x6d, 0x2e, 0x6b, 0x7b, 0x25, 0x7f, 0x6f };
    static const int at[7][4] = { { 0, 0, 100, 20 }, { 0, 0, 20, 100 }, { 80, 0, 20, 100 }, { 0, 80, 100, 20 }, { 0, 80, 20, 100 }, { 80, 80, 20, 100 }, { 0, 160, 100, 20 } };
    for (int i = 0; i < 7; ++i)
        if (bars[n % 10] >> i & 1) box(y, left + at[i][0], top + at[i][1], at[i][2], at[i][3], BLACK);
}

/* Rows of one block, in the old or the new colour. rows and from are even: the colour has half as many. */
static void block(uint8_t *y, int from, int rows, int fresh)
{
    box(y, LEFT, from, WIDE, rows, fresh ? WHITE : BLACK);
    for (int r = from / 2; r < (from + rows) / 2; ++r) {
        uint8_t *uv = y + (H + r) * STRIDE + RIGHT;
        for (int x = 0; x < WIDE; x += 8) {
            const uint8_t pair[8] = { RED_U, RED_V, RED_U, RED_V, RED_U, RED_V, RED_U, RED_V };
            if (fresh) memcpy(uv + x, pair, 8);
            else memset(uv + x, 128, 8);
        }
    }
}

static void picture(uint8_t *y, int step, int loop)
{
    const int ahead = step < 0 ? 0 : abs(scan_ahead[step]);
    box(y, 0, 0, STRIDE, H, BACK);
    box(y, 0, H, STRIDE, H / 2, 128);
    box(y, 660, 360, 600, 360, WHITE);
    if (step < 0) return;
    if (scan_ahead[step] < 0) box(y, 690, 500, 60, 20, BLACK);
    if (ahead >= 10000) digit(y, 780, 420, ahead / 10000);
    digit(y, 910, 420, ahead / 1000);
    box(y, 1030, 580, 20, 20, BLACK);
    digit(y, 1070, 420, ahead / 100);
    for (int i = 0; i <= loop; ++i) box(y, 780 + i * 60, 640, 40, 40, BLACK);
    for (int b = 0; b < SCAN_BLOCKS; ++b)
        if (scan_shown(step, b)) box(y, RIGHT, scan_row(b), WIDE, SCAN_ROWS, GREY);
}

typedef struct { uint8_t *y; double vsync; int step; } job;
#define JOBS 8u
static job jobs[JOBS];
static uint32_t jobs_in, jobs_out;
static struct { double least, most; uint32_t late, chunks; } wrote[SCAN_STEPS]; /* us ahead of the scan, when the rows were in memory */

static void high(int core, int priority)
{
    cpu_set_t one;
    const struct sched_param p = { .sched_priority = priority };
    CPU_ZERO(&one);
    CPU_SET(core, &one);
    if (sched_setaffinity(0, sizeof one, &one) || sched_setscheduler(0, SCHED_FIFO, &p)) fprintf(stderr, "SCANFILM priority or core unchanged\n");
}

static void *writer(void *arg)
{
    (void)arg;
    high(3, 40);
    for (;;) {
        const uint32_t n = jobs_out;
        if (n == __atomic_load_n(&jobs_in, __ATOMIC_ACQUIRE)) { usleep(150); continue; }
        const job j = jobs[n % JOBS];
        for (int b = 0; b < SCAN_BLOCKS; ++b) {
            if (!scan_shown(j.step, b)) continue;
            for (int r = scan_row(b); r < scan_row(b) + SCAN_ROWS; r += SCAN_CHUNK) {
                sleep_until((uint64_t)(j.vsync + scan_write_at(j.step, r)));
                block(j.y, r, SCAN_CHUNK, 1);
                written();
                const double ahead = j.vsync + scan_at(r) - (double)now_us();
                if (!wrote[j.step].chunks++ || ahead < wrote[j.step].least) wrote[j.step].least = ahead;
                if (wrote[j.step].chunks == 1 || ahead > wrote[j.step].most) wrote[j.step].most = ahead;
                wrote[j.step].late += ahead < scan_ahead[j.step] - 200;
            }
        }
        __atomic_store_n(&jobs_out, n + 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

typedef struct { const char *name; void *attach, *detach, *priv; } hal_dev;
typedef struct {
    uint8_t enable, alpha_on, pre, pad;
    uint32_t alpha;
    uint8_t alg, order, pad1[2];
    uint32_t pos;
    int32_t h, v;
} hal_blend;
_Static_assert(sizeof(hal_blend) == 0x18, "VIDEO0 blend ABI");

static void *hal;
static void *need(const char *name)
{
    void *p = dlsym(hal, name);
    if (!p) { fprintf(stderr, "SCANFILM %s is missing\n", name); _exit(1); }
    return p;
}
#define PUT32(p, off, v) (*(uint32_t *)((uint8_t *)(p) + (off)) = (uint32_t)(v))

int main(int argc, char **argv)
{
    const int loops = argc > 1 && atoi(argv[1]) >= 1 && atoi(argv[1]) <= 3 ? atoi(argv[1]) : 2;
    int seconds = argc > 2 && atoi(argv[2]) >= 1 && atoi(argv[2]) <= 5 ? atoi(argv[2]) : 4;
    if (loops * seconds * SCAN_STEPS > 100) seconds = 100 / (loops * SCAN_STEPS);
    /* A renderer, its watcher or --lcd-restore holds this lock. */
    if (!n3_lcd_lock_file(LOCK_EX)) { fprintf(stderr, "SCANFILM a renderer or its watcher runs\n"); return 1; }
    if (!film_alone()) return 1;
    if (access(N3_LCD_MARK_PATH, F_OK) == 0) { fprintf(stderr, "SCANFILM not now: an earlier session ended badly after a change (lcd_step_mark)\n"); return 1; }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    alarm(125); /* also when a call of the HAL does not return: this ends the program, and the script gives the UI back */

    hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hal) { fprintf(stderr, "SCANFILM %s\n", dlerror()); return 1; }
    int (*init)(hal_dev *) = need("duss_hal_initialize");
    int (*dev_open)(const char *, void *, void **) = need("duss_hal_device_open");
    int (*dev_start)(void *, void *) = need("duss_hal_device_start");
    int (*mem_alloc)(void *, void **, size_t, uint32_t, uint32_t, uint32_t) = need("duss_hal_mem_alloc");
    int (*mem_map)(void *, void **) = need("duss_hal_mem_map");
    int (*disp_open)(void *, void **, uint32_t) = need("duss_hal_display_open");
    int (*acquire)(void *, uint32_t, int8_t *) = need("duss_hal_display_aquire_plane");
    int (*blend)(void *, int8_t, hal_blend *) = need("duss_hal_display_plane_blending_set");
    int (*push)(void *, int8_t, void *) = need("duss_hal_display_push_frame");
    int (*on_cycle)(void *, int8_t, void *, void *) = need("duss_hal_display_register_frame_cycle_callback");
    int (*vsync_cb)(void *, int8_t, void *, void *) = need("duss_hal_display_register_vsync_callback");
    static hal_dev devs[3];
    devs[0] = (hal_dev){ "/dev/ion0", need("duss_hal_attach_ion_mem"), need("duss_hal_detach_ion_mem"), NULL };
    devs[1] = (hal_dev){ "/dev/dji_display", need("duss_hal_attach_disp"), need("duss_hal_detach_disp"), NULL };
    uint32_t zero = 0;
    void *ion = NULL, *dev = NULL, *disp = NULL;
    int8_t plane = 4; /* VIDEO0 */
    hal_blend bl = { .enable = 1, .alpha_on = 1, .alpha = 255 };
    if (init(devs) || dev_open("/dev/ion0", &zero, &ion) || dev_start(ion, &zero) || dev_open("/dev/dji_display", &zero, &dev) ||
        disp_open(dev, &disp, 0) || acquire(disp, 6, &plane) || plane != 4 || blend(disp, plane, &bl) ||
        on_cycle(disp, plane, (void *)recycle, NULL) || vsync_cb(disp, plane, (void *)on_vsync, NULL)) {
        fprintf(stderr, "SCANFILM VIDEO0 cannot be used\n");
        _exit(1);
    }
    void *mem[N_BUFS] = {0}, *va[N_BUFS] = {0};
    int drawn[N_BUFS];
    for (int i = 0; i < N_BUFS; ++i) {
        desc[i] = calloc(1, 0x330);
        if (!desc[i] || mem_alloc(ion, &mem[i], STRIDE * 1088 * 3 / 2 + 4096, 0x80, 0, 0) || mem_map(mem[i], &va[i])) {
            fprintf(stderr, "SCANFILM no memory\n");
            _exit(1);
        }
        /* as in n3_analog_disp.c: NV12, both planes in one buffer */
        *(void **)((uint8_t *)desc[i] + 0x20) = mem[i];
        PUT32(desc[i], 0x28, 2);
        PUT32(desc[i], 0x38, W);
        PUT32(desc[i], 0x3c, H);
        PUT32(desc[i], 0x40, STRIDE);
        PUT32(desc[i], 0x4c, H);
        PUT32(desc[i], 0x50, STRIDE * H);
        PUT32(desc[i], 0x5c, STRIDE);
        PUT32(desc[i], 0x60, STRIDE * H);
        PUT32(desc[i], 0x68, H / 2);
        PUT32(desc[i], 0x6c, STRIDE * H / 2);
        PUT32(desc[i], 0xb0, 2);
        picture(va[i], -1, 0);
        drawn[i] = -1;
    }
    written();

    const uint64_t begun = now_us();
    uint32_t n = 0;
    int stock = -1;
    /* Plain pictures until the VSYNC's clock is known, 5 s. */
    while (!stopped && now_us() - begun < 12000000u) {
        const scan_clock c = clock_now();
        if ((stock = scan_stock(&c)) >= 0) break;
        const uint32_t slot = n % N_BUFS;
        if (!is_free((int)slot)) { usleep(1000); continue; }
        pushed_step[slot] = -1;
        __atomic_store_n(&pushed_as[slot], ++n, __ATOMIC_RELEASE);
        if (push(disp, plane, desc[slot])) { fprintf(stderr, "SCANFILM the push failed\n"); _exit(1); }
        usleep(10000);
    }
    if (stock != 1) {
        fprintf(stderr, "SCANFILM %s\n", stopped ? "stopped" : stock < 0 ? "no VSYNC" : "the LCD does not run at 60 Hz");
        _exit(1);
    }

    pthread_t thread;
    if (pthread_create(&thread, NULL, writer, NULL)) _exit(1);
    high(2, 38);
    const unsigned lost = clock_now().lost;
    uint32_t pushes[SCAN_STEPS] = {0}, twice[SCAN_STEPS] = {0}, late[SCAN_STEPS] = {0}, held[SCAN_STEPS] = {0};
    double stamp_mean[SCAN_STEPS] = {0}, stamp_most[SCAN_STEPS] = {0};
    int ok = 1, last = -1, frame = 0, whole = 0;
    fprintf(stderr, "SCANFILM %d loops of %d times ahead, %d s each; row 0 counted %.0f us after the VSYNC\n", loops, SCAN_STEPS, seconds, scan_at(0));
    double target = clock_now().at + 6 * SCAN_PERIOD_US;
    const uint64_t shown = now_us();
    while (ok && !stopped && now_us() - begun < LIMIT_US) {
        const int part = (int)((now_us() - shown) / ((uint64_t)seconds * 1000000u)), step = part % SCAN_STEPS, loop = part / SCAN_STEPS;
        if (part != last && last >= 0) { /* the clock's stamps in the step that ends */
            pthread_mutex_lock(&clock_lock);
            const int s = last % SCAN_STEPS;
            const double mean = vsyncs.late_n ? vsyncs.late_sum / vsyncs.late_n : 0;
            if (mean > stamp_mean[s]) stamp_mean[s] = mean;
            if (vsyncs.late_most > stamp_most[s]) stamp_most[s] = vsyncs.late_most;
            vsyncs.late_n = 0;
            vsyncs.late_sum = vsyncs.late_most = 0;
            pthread_mutex_unlock(&clock_lock);
        }
        if (loop >= loops) { whole = last == loops * SCAN_STEPS - 1; break; }
        if (part != last) {
            fprintf(stderr, "SCANFILM %.1f s: %d us ahead of the scan, loop %d\n", (double)(now_us() - shown) / 1e6, scan_ahead[step], loop + 1);
            last = part;
            frame = 0;
        }
        /* The next refresh, on the clock as it is known now. */
        const double at = clock_now().at;
        if ((double)now_us() - at > 6 * SCAN_PERIOD_US) { fprintf(stderr, "SCANFILM the VSYNC stopped\n"); ok = 0; break; }
        target = at + SCAN_PERIOD_US * (double)(int64_t)((target - at) / SCAN_PERIOD_US + 0.5);
        const uint64_t out = (uint64_t)(target - SCAN_PUSH_US);
        const int slot = (int)(n % N_BUFS);
        while (!is_free(slot) && now_us() < out) usleep(200);
        if (!is_free(slot) || now_us() >= out) { /* the surface before stays for this refresh, with its rows written */
            twice[step] += frame >= SCAN_GAP;
            target += SCAN_PERIOD_US;
            continue;
        }
        if (drawn[slot] != part) picture(va[slot], step, loop);
        drawn[slot] = part;
        for (int b = 0; b < SCAN_BLOCKS; ++b)
            if (scan_shown(step, b)) block(va[slot], scan_row(b), SCAN_ROWS, 0);
        written();
        if (frame++ >= SCAN_GAP) {
            const uint32_t in = jobs_in;
            if (in - __atomic_load_n(&jobs_out, __ATOMIC_ACQUIRE) < JOBS) {
                jobs[in % JOBS] = (job){ va[slot], target, step };
                __atomic_store_n(&jobs_in, in + 1, __ATOMIC_RELEASE);
            }
        }
        sleep_until(out);
        pushed_step[slot] = frame > SCAN_GAP ? step : -1;
        pushed_at[slot] = now_us();
        __atomic_store_n(&pushed_as[slot], ++n, __ATOMIC_RELEASE);
        if (push(disp, plane, desc[slot])) { fprintf(stderr, "SCANFILM the push failed\n"); ok = 0; }
        if (frame > SCAN_GAP) {
            /* With VIDEO0 now: this one and the one on the LCD. */
            const uint32_t there = n - __atomic_load_n(&returned, __ATOMIC_ACQUIRE);
            if (there > held[step]) held[step] = there;
            if (there > 2) replaced((int)((n - 2) % N_BUFS), n - 1);
            pushes[step]++;
            late[step] += (double)now_us() > target - 1250;
        }
        target += SCAN_PERIOD_US;
    }
    const scan_clock c = clock_now();
    unsigned faults = c.lost - lost;
    for (int s = 0; s < SCAN_STEPS; ++s) {
        faults += wrote[s].late + late[s] + twice[s] + kept[s];
        fprintf(stderr, "SCANFILM asked %d us: %u refreshes, rows in memory %.0f to %.0f us ahead, %u of %u late, %u pushes late, %u shown twice, %u kept, at most %u with VIDEO0, stamps %.0f us late, at most %.0f\n", scan_ahead[s], pushes[s],
                wrote[s].least, wrote[s].most, wrote[s].late, wrote[s].chunks, late[s], twice[s], kept[s], held[s], stamp_mean[s], stamp_most[s]);
    }
    ok = ok && !stopped && scan_stock(&c) == 1 && whole;
    fprintf(stderr, "SCANFILM over after %.0f s, VSYNC lost %u times, %u disturbances in all: %s\n", (double)(now_us() - begun) / 1e6, c.lost - lost, faults, ok ? "complete" : "NOT complete");
    _exit(ok ? 0 : 1);
}
