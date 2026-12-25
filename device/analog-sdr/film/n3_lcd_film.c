/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bench tool, not in the bundle: a picture for a phone that films the LCD at 240 fps while its timing changes (n3_lcd_film.h).
 * Run by n3_lcd_film.sh, never beside DJI's UI or an Analog session.
 *
 *   n3_lcd_film [ROUNDS] [DELAY_US]
 *
 * The picture: bright bars from top to bottom, black numbers on white: the round, and its delay in ms. One to three squares under
 * them say which change comes next. The small square at the bottom changes sides with every picture drawn. A black LCD, a bar
 * that is not straight, or a picture that jumps shows in the film.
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
#include "../n3_lcd_restore.h"
#include "n3_lcd_film.h"

#define W 1920
#define H 1080
#define STRIDE 2048
#define N_BUFS 4
#define LIMIT_US 120000000u /* whatever happens */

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
    if (ui || !lines) fprintf(stderr, "LCDFILM %s\n", ui ? "DJI's UI is there" : "cannot see whether DJI's UI is there");
    return lines && !ui;
}

static volatile sig_atomic_t stopped;
static void on_signal(int sig) { (void)sig; stopped = 1; }

/* A descriptor that came back retires the earlier ones too. */
static void *desc[N_BUFS];
static uint32_t pushed_as[N_BUFS], returned;
static int recycle(void *inst, int8_t plane, void *fb, void *user)
{
    (void)inst; (void)plane; (void)user;
    for (int i = 0; i < N_BUFS; ++i) {
        const uint32_t n = __atomic_load_n(&pushed_as[i], __ATOMIC_ACQUIRE);
        if (fb == desc[i] && (int32_t)(n - __atomic_load_n(&returned, __ATOMIC_RELAXED)) > 0) __atomic_store_n(&returned, n, __ATOMIC_RELEASE);
    }
    return 0;
}

static void box(uint8_t *y, int left, int top, int w, int h, uint8_t luma)
{
    for (int r = top; r < top + h; ++r) memset(y + r * STRIDE + left, luma, (size_t)w);
}

/* 200 x 360, of seven bars */
static void digit(uint8_t *y, int left, int top, int n)
{
    static const uint8_t bars[10] = { 0x77, 0x24, 0x5d, 0x6d, 0x2e, 0x6b, 0x7b, 0x25, 0x7f, 0x6f };
    static const int at[7][4] = { { 0, 0, 200, 40 }, { 0, 0, 40, 200 }, { 160, 0, 40, 200 }, { 0, 160, 200, 40 }, { 0, 160, 40, 200 }, { 160, 160, 40, 200 }, { 0, 320, 200, 40 } };
    for (int i = 0; i < 7; ++i)
        if (bars[n % 10] >> i & 1) box(y, left + at[i][0], top + at[i][1], at[i][2], at[i][3], 16);
}

static void draw(uint8_t *y, uint32_t n)
{
    for (int x = 0; x < W; x += 120) memset(y + x, x / 120 % 2 ? 235 : 150, 120);
    for (int r = 1; r < H; ++r) memcpy(y + r * STRIDE, y, W);
    box(y, 480, 240, 960, 560, 235);
    digit(y, 540, 300, film->round / 10);
    digit(y, 800, 300, film->round);
    digit(y, 1180, 300, film->delay / 1000);
    for (int i = 0; i < film->part; ++i) box(y, 540 + i * 100, 710, 60, 60, 16);
    box(y, n % 2 ? 900 : 980, 900, 60, 60, 16);
    memset(y + STRIDE * H, 128, STRIDE * H / 2);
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
    if (!p) { fprintf(stderr, "LCDFILM %s is missing\n", name); _exit(1); }
    return p;
}
#define PUT32(p, off, v) (*(uint32_t *)((uint8_t *)(p) + (off)) = (uint32_t)(v))

int main(int argc, char **argv)
{
    /* A renderer, its watcher or --lcd-restore holds this lock, and the film's watcher takes it over from here. */
    if (!n3_lcd_lock_file(LOCK_EX)) { fprintf(stderr, "LCDFILM a renderer or its watcher runs\n"); return 1; }
    if (!film_alone()) return 1;
    if (access(N3_LCD_MARK_PATH, F_OK) == 0 || access(N3_LCD_OFF_PATH, F_OK) == 0) {
        fprintf(stderr, "LCDFILM not now: an earlier session ended badly after a change (lcd_step_mark or lcd_step_off)\n");
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    if (!n3_film_start(argc > 1 ? atoi(argv[1]) : 24, argc > 2 ? atoi(argv[2]) : -1)) return 1;

    hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hal) { fprintf(stderr, "LCDFILM %s\n", dlerror()); return 1; }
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
    int (*on_vsync)(void *, int8_t, void *, void *) = need("duss_hal_display_register_vsync_callback");
    static hal_dev devs[3];
    devs[0] = (hal_dev){ "/dev/ion0", need("duss_hal_attach_ion_mem"), need("duss_hal_detach_ion_mem"), NULL };
    devs[1] = (hal_dev){ "/dev/dji_display", need("duss_hal_attach_disp"), need("duss_hal_detach_disp"), NULL };
    uint32_t zero = 0;
    void *ion = NULL, *dev = NULL, *disp = NULL;
    int8_t plane = 4; /* VIDEO0 */
    hal_blend bl = { .enable = 1, .alpha_on = 1, .alpha = 255 };
    if (init(devs) || dev_open("/dev/ion0", &zero, &ion) || dev_start(ion, &zero) || dev_open("/dev/dji_display", &zero, &dev) ||
        disp_open(dev, &disp, 0) || acquire(disp, 6, &plane) || plane != 4 || blend(disp, plane, &bl) ||
        on_cycle(disp, plane, (void *)recycle, NULL)) {
        fprintf(stderr, "LCDFILM VIDEO0 cannot be used\n");
        _exit(1);
    }
    void *mem[N_BUFS] = {0}, *va[N_BUFS] = {0};
    for (int i = 0; i < N_BUFS; ++i) {
        desc[i] = calloc(1, 0x330);
        if (!desc[i] || mem_alloc(ion, &mem[i], STRIDE * 1088 * 3 / 2 + 4096, 0x80, 0, 0) || mem_map(mem[i], &va[i])) {
            fprintf(stderr, "LCDFILM no memory\n");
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
    }

    if (on_vsync(disp, plane, (void *)n3_lcd_vsync, NULL)) {
        fprintf(stderr, "LCDFILM no VSYNC\n");
        _exit(1); /* the watcher has not begun, and ends too */
    }
    const uint64_t begun = now_us();
    uint32_t n = 0;
    while (!stopped && !film->over && n3_lcd_watcher > 0 && now_us() - begun < LIMIT_US) {
        n3_lcd_video(1); /* also while silent: only then the VSYNCs are stamped */
        n3_lcd_check();
        const uint32_t slot = n % N_BUFS;
        if (n3_lcd_quiet() || (int32_t)(pushed_as[slot] - __atomic_load_n(&returned, __ATOMIC_ACQUIRE)) > 0) {
            usleep(1000);
            continue;
        }
        draw(va[slot], n);
        if (n3_lcd_quiet()) continue;
        __atomic_store_n(&pushed_as[slot], ++n, __ATOMIC_RELEASE);
        if (push(disp, plane, desc[slot])) {
            fprintf(stderr, "LCDFILM the push failed\n");
            break;
        }
        usleep(10000);
    }
    for (int i = 0; i < 10 && n3_lcd_watcher > 0; ++i) n3_lcd_stop(); /* it may be asleep for 0.6 s */
    _exit(film->over ? 0 : 1);
}
