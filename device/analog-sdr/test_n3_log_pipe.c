/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_log_pipe.h for real (Linux or Android): while a write to the log file takes 60 ms, a printf must not. A process that is started gets
 * the file itself, and the last lines before _exit() are there. test_n3_log_pipe FILE writes into FILE. Run by tests/test_log_pipe.py. */
#define _GNU_SOURCE
#include <string.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
static int slow; /* us for one write to the file */
static ssize_t slow_write(int fd, const void *p, size_t n)
{
    if (slow) usleep((useconds_t)slow);
    return write(fd, p, n);
}
#define write slow_write
#include "n3_log_pipe.h"
#undef write
#ifndef LINES
#define LINES 200
#endif

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    const int f = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600), say = dup(1);
    if (f < 0) return 2;
    dup2(f, 1);
    dup2(f, 2);
    setvbuf(stdout, NULL, _IOLBF, 4096);
    log_pipe_start();
    if (!log_pipe.on) { dprintf(say, "FAIL: no pipe\n"); return 1; }
    slow = 60000;
    uint64_t worst = 0;
    for (int i = 0; i < LINES; i++) {
        const uint64_t from = log_pipe_now();
        if (i & 1) printf("line %d from the library\n", i);
        else fprintf(stderr, "line %d\n", i);
        const uint64_t us = log_pipe_now() - from;
        if (us > worst) worst = us;
        usleep(2000);
    }
    const uint64_t slowest = worst;
    if (worst > 20000) { dprintf(say, "FAIL: a printf waited %u us for the file\n", (unsigned)worst); return 1; }
    /* The thread cannot write at all: the pipe fills up, lines are lost, and still nobody waits. */
    pthread_mutex_lock(&log_pipe.lock);
    worst = 0;
    for (int i = 0; i < 9000; i++) {
        const uint64_t from = log_pipe_now();
        fprintf(stderr, "full %d\n", i);
        const uint64_t us = log_pipe_now() - from;
        if (us > worst) worst = us;
    }
    pthread_mutex_unlock(&log_pipe.lock);
    if (worst > 20000) { dprintf(say, "FAIL: a full pipe held a line up for %u us\n", (unsigned)worst); return 1; }
    slow = 0;
    usleep(300000);
    pid_t child;
    extern char **environ;
    char *args[] = { "sh", "-c", "sleep 1; echo from the child", NULL };
    const char *sh = access("/system/bin/sh", X_OK) ? "/bin/sh" : "/system/bin/sh";
    if (posix_spawn(&child, sh, SPAWN_ACTIONS, NULL, args, environ)) { dprintf(say, "FAIL: spawn\n"); return 1; }
    dprintf(say, "worst printf %u us, worst write %u us\n", (unsigned)slowest, log_pipe.worst_us);
    if (log_pipe.worst_us < 60000) { dprintf(say, "FAIL: the file was not slow\n"); return 1; }
    fprintf(stderr, "the last line\n");
    if (argc > 2) exit(0); /* as DJI's library does */
    _exit(0); /* the child is still there */
}
