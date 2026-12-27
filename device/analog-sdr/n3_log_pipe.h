/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The renderer's log off its threads: part of n3_analog_disp.c.
 *
 * The log is a file on /data, and a write there can wait for the disk (up to 147 ms seen). DJI's display library writes to it too: a line
 * every 2 s from inside duss_hal_display_push_frame, on the thread that draws just ahead of the LCD's scan. So stdout and stderr go into
 * a pipe, and a thread of ordinary priority copies that to the file. A full pipe (64 KB) loses lines, it never makes anyone wait. */
#ifndef N3_LOG_PIPE_H
#define N3_LOG_PIPE_H
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* The bench file to compare: every thread writes the log itself, as before. Read at start. */
#define LOG_DIRECT_PATH "/data/local/tmp/odji/log_direct"

static struct {
    int on, file, out; /* file: the log; out: the end of the pipe that is read */
    pthread_mutex_t lock;
    uint32_t worst_us; /* the longest write to the file since the last report */
    posix_spawn_file_actions_t child;
} log_pipe = { .lock = PTHREAD_MUTEX_INITIALIZER };

static uint64_t log_pipe_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/* With the lock: what is in the pipe goes to the file. */
static void log_pipe_drain(void)
{
    char text[4096];
    ssize_t n;
    while ((n = read(log_pipe.out, text, sizeof text)) > 0) {
        const uint64_t from = log_pipe_now();
        for (ssize_t at = 0, k; at < n; at += k)
            if ((k = write(log_pipe.file, text + at, (size_t)(n - at))) <= 0) break;
        const uint32_t us = (uint32_t)(log_pipe_now() - from);
        if (us > __atomic_load_n(&log_pipe.worst_us, __ATOMIC_RELAXED)) __atomic_store_n(&log_pipe.worst_us, us, __ATOMIC_RELAXED);
    }
}

static void *log_pipe_thread(void *unused)
{
    (void)unused;
    const struct sched_param normal = { 0 }; /* started by the display thread, whose class and core it has until here */
    (void)sched_setscheduler(0, SCHED_OTHER, &normal);
    cpu_set_t cores;
    CPU_ZERO(&cores);
    for (int c = 0; c < 3; c++) CPU_SET(c, &cores); /* core 3 is the display's */
    (void)sched_setaffinity(0, sizeof cores, &cores);
    for (;;) {
        struct pollfd p = { .fd = log_pipe.out, .events = POLLIN };
        if (poll(&p, 1, -1) <= 0) continue;
        pthread_mutex_lock(&log_pipe.lock);
        log_pipe_drain();
        pthread_mutex_unlock(&log_pipe.lock);
    }
    return NULL;
}

/* Before the process ends: the last lines say why. */
static void log_pipe_end(void)
{
    if (!__atomic_load_n(&log_pipe.on, __ATOMIC_ACQUIRE)) return;
    for (int i = 0; i < 300; i++) { /* the thread may be in a slow write */
        if (!pthread_mutex_trylock(&log_pipe.lock)) {
            log_pipe_drain();
            pthread_mutex_unlock(&log_pipe.lock);
            return;
        }
        usleep(1000);
    }
}

/* Before the display library starts. On any failure the log stays as it is. */
static void log_pipe_start(void)
{
    struct stat a, b;
    int ends[2];
    pthread_t t;
    if (access(LOG_DIRECT_PATH, F_OK) == 0) {
        fprintf(stderr, "n3_analog_disp: " LOG_DIRECT_PATH ": every thread writes the log itself\n");
        return;
    }
    if (fstat(STDOUT_FILENO, &a) || fstat(STDERR_FILENO, &b) || a.st_dev != b.st_dev || a.st_ino != b.st_ino) return; /* one log, or none */
    fflush(stdout);
    if ((log_pipe.file = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3)) < 0) return;
    if (pipe2(ends, O_CLOEXEC | O_NONBLOCK)) goto no_pipe;
    log_pipe.out = ends[0];
    if (posix_spawn_file_actions_init(&log_pipe.child)) goto no_actions;
    /* A process started from here has the file itself: it may live longer than the pipe. */
    if (posix_spawn_file_actions_adddup2(&log_pipe.child, log_pipe.file, STDOUT_FILENO) ||
        posix_spawn_file_actions_adddup2(&log_pipe.child, log_pipe.file, STDERR_FILENO) ||
        pthread_create(&t, NULL, log_pipe_thread, NULL)) goto no_thread;
    pthread_detach(t);
    __atomic_store_n(&log_pipe.on, 1, __ATOMIC_RELEASE);
    (void)dup2(ends[1], STDOUT_FILENO);
    (void)dup2(ends[1], STDERR_FILENO);
    close(ends[1]);
    (void)atexit(log_pipe_end); /* DJI's library ends the program with exit() when an assertion of its own fails */
    return;
no_thread:
    posix_spawn_file_actions_destroy(&log_pipe.child);
no_actions:
    close(ends[0]);
    close(ends[1]);
no_pipe:
    close(log_pipe.file);
}

static const posix_spawn_file_actions_t *log_pipe_child(void)
{
    return __atomic_load_n(&log_pipe.on, __ATOMIC_ACQUIRE) ? &log_pipe.child : NULL;
}

#define _exit(code) (log_pipe_end(), _exit(code))
#define SPAWN_ACTIONS log_pipe_child()
#endif
