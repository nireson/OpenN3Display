/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The replay's hardware decoder (n3_vdec.h, replay_hw in n3_play.h) against a decoder library that is slow, fails at
 * each of its calls, hangs, and hands pictures back late, never, twice or in the wrong order.
 *
 * The decoder's process is a thread here. Its socket, its memory and DJI's library are the fakes below, the same on every
 * host. So this proves the code of both sides, not the real system calls and not DJI's library.
 * License: GPL-3.0-or-later, see LICENSE. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#include <sys/types.h>
struct pollfd { int fd; short events, revents; };
struct iovec { void *iov_base; size_t iov_len; };
struct msghdr { struct iovec *msg_iov; size_t msg_iovlen; void *msg_control; size_t msg_controllen; };
struct cmsghdr { size_t cmsg_len; int cmsg_level, cmsg_type; };
#define CMSG_LEN(n) (sizeof(struct cmsghdr) + (n))
#define CMSG_SPACE(n) ((CMSG_LEN(n) + 7) & ~(size_t)7)
#define CMSG_DATA(c) ((uint8_t *)((c) + 1))
#define CMSG_FIRSTHDR(h) ((h)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *)(h)->msg_control : NULL)
enum { POLLIN = 1, POLLOUT = 4, SOL_SOCKET = 1, SCM_RIGHTS = 1, AF_UNIX = 1, SOCK_STREAM = 1, SOCK_CLOEXEC = 0x80000,
       MSG_DONTWAIT = 0x40, MSG_NOSIGNAL = 0x4000, MSG_CMSG_CLOEXEC = 0x40000000, PROT_READ = 1, PROT_WRITE = 2,
       MAP_SHARED = 1, WNOHANG = 1, SIGKILL = 9, F_SETFD = 2, RTLD_NOW = 2, RTLD_GLOBAL = 0x100, PT_DYNAMIC = 2,
       DT_NULL = 0, DT_PLTRELSZ = 2, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_PLTREL = 20, DT_JMPREL = 23 };
#define MAP_FAILED ((void *)-1)
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; } Elf64_Phdr;
typedef struct { int64_t d_tag; union { uint64_t d_val, d_ptr; } d_un; } Elf64_Dyn;
typedef struct { uint64_t r_offset, r_info; int64_t r_addend; } Elf64_Rela;
typedef struct { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; } Elf64_Sym;
#define ELF64_R_SYM(i) ((i) >> 32)
#define ElfW(t) Elf64_##t
struct dl_phdr_info { uint64_t dlpi_addr; const char *dlpi_name; const Elf64_Phdr *dlpi_phdr; uint16_t dlpi_phnum; };
#undef environ
char **environ;
__declspec(dllimport) void *__stdcall LoadLibraryA(const char *);
__declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
/* Waits of 1 ms instead of 16. */
static void short_waits(void) {
    unsigned(__stdcall *begin)(unsigned) = (unsigned(__stdcall *)(unsigned))GetProcAddress(LoadLibraryA("winmm.dll"), "timeBeginPeriod");
    if (begin)
        begin(1);
}
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
static void short_waits(void) {}
#endif

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d (%s): %s\n", __FILE__, __LINE__, scene, #c); fflush(stdout); abort(); } } while (0)
static const char *scene = "";

/* ---------------------------------------------------------------- the system */

static pthread_mutex_t os = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t moved = PTHREAD_COND_INITIALIZER;
static __thread int in_child;
static struct {
    uint8_t ring[2][65536]; /* [side that reads] */
    size_t head[2], fill[2];
    int refs[2], fds[2][16], nfds[2];
} sock;
#define SIDE0 1000
#define FRAME_FD 2000
static int frame_fds, maps, dead, killed, reaped = 1, alive, kills, no_spawn, spawns;
static pthread_t child;
static void lib_end(void);

static void os_wait(int us) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += us * 1000l;
    if (t.tv_nsec >= 1000000000l)
        t.tv_sec++, t.tv_nsec -= 1000000000l;
    pthread_cond_timedwait(&moved, &os, &t);
}
static void f_exit(int code) {
    (void)code;
    CHECK(in_child);
    lib_end();
    pthread_mutex_lock(&os);
    sock.refs[1]--;
    dead = 1;
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&os);
    pthread_exit(NULL);
}
static void die_if_killed(void) {
    if (in_child && killed) {
        pthread_mutex_unlock(&os);
        f_exit(9);
    }
}
static int f_socketpair(int a, int b, int c, int *ends) {
    (void)a, (void)b, (void)c;
    CHECK(!sock.refs[0] && !sock.refs[1]); /* the last one was closed by both */
    memset(&sock, 0, sizeof sock);
    sock.refs[0] = sock.refs[1] = 1;
    ends[0] = SIDE0, ends[1] = SIDE0 + 1;
    return 0;
}
static int f_close(int fd) {
    pthread_mutex_lock(&os);
    if (fd >= FRAME_FD)
        frame_fds--;
    else
        sock.refs[fd - SIDE0]--;
    CHECK(frame_fds >= 0 && sock.refs[0] >= 0 && sock.refs[1] >= 0);
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&os);
    return 0;
}
static int f_poll(struct pollfd *p, int n, int ms) {
    const int me = p->fd - SIDE0;
    CHECK(n == 1 && (me == 0 || me == 1));
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const int64_t end = t.tv_sec * 1000ll + t.tv_nsec / 1000000 + ms;
    int ready;
    pthread_mutex_lock(&os);
    for (;;) {
        die_if_killed();
        ready = !sock.refs[!me] || (p->events == POLLIN ? sock.fill[me] > 0 : sock.fill[!me] < sizeof sock.ring[0]);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (ready || (ms >= 0 && t.tv_sec * 1000ll + t.tv_nsec / 1000000 >= end))
            break;
        os_wait(2000);
    }
    pthread_mutex_unlock(&os);
    return ready;
}
static ssize_t f_send(int fd, const void *buf, size_t n, int flags) {
    const int to = !(fd - SIDE0);
    size_t k = 0;
    CHECK(flags & MSG_NOSIGNAL);
    pthread_mutex_lock(&os);
    const int gone = !sock.refs[to];
    for (; !gone && k < n && k < 5000 && sock.fill[to] < sizeof sock.ring[0]; k++) /* in parts, as a socket may */
        sock.ring[to][(sock.head[to] + sock.fill[to]++) % sizeof sock.ring[0]] = ((const uint8_t *)buf)[k];
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&os);
    if (!k)
        errno = gone ? EPIPE : EAGAIN;
    return k ? (ssize_t)k : -1;
}
static ssize_t f_recv(int fd, void *buf, size_t n, int flags) {
    const int me = fd - SIDE0;
    size_t k = 0;
    (void)flags;
    pthread_mutex_lock(&os);
    for (; k < n && k < 7000 && sock.fill[me]; k++, sock.fill[me]--)
        ((uint8_t *)buf)[k] = sock.ring[me][sock.head[me]++ % sizeof sock.ring[0]];
    const int gone = !sock.refs[!me];
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&os);
    if (!k && !gone)
        errno = EAGAIN;
    return k ? (ssize_t)k : gone ? 0 : -1;
}
static ssize_t f_sendmsg(int fd, const struct msghdr *h, int flags) {
    const int to = !(fd - SIDE0);
    struct cmsghdr *c = CMSG_FIRSTHDR(h);
    pthread_mutex_lock(&os);
    sock.nfds[to] = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
    memcpy(sock.fds[to], CMSG_DATA(c), sock.nfds[to] * sizeof(int));
    if (sock.refs[to])
        frame_fds += sock.nfds[to]; /* the receiver's own copies */
    pthread_mutex_unlock(&os);
    return f_send(fd, h->msg_iov->iov_base, h->msg_iov->iov_len, flags);
}
static ssize_t f_recvmsg(int fd, struct msghdr *h, int flags) {
    const int me = fd - SIDE0;
    const ssize_t k = f_recv(fd, h->msg_iov->iov_base, h->msg_iov->iov_len, flags);
    pthread_mutex_lock(&os);
    const int n = k > 0 ? sock.nfds[me] : 0;
    if (n) {
        struct cmsghdr *c = h->msg_control;
        CHECK(h->msg_controllen >= CMSG_SPACE(n * sizeof(int)));
        c->cmsg_len = CMSG_LEN(n * sizeof(int)), c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(c), sock.fds[me], n * sizeof(int));
        sock.nfds[me] = 0;
    } else
        h->msg_controllen = 0;
    pthread_mutex_unlock(&os);
    return k;
}
static int vdec_main(int fd);
static void *child_main(void *fd) {
    in_child = 1;
    (void)vdec_main((int)(intptr_t)fd);
    f_exit(0);
    return NULL;
}
static int f_spawn(pid_t *pid, const char *exe, void *a, void *b, char **args, char **env) {
    (void)a, (void)b, (void)env;
    CHECK(!strcmp(exe, "/proc/self/exe") && !strcmp(args[1], "--vdec") && reaped); /* never two of them */
    if (no_spawn)
        return ENOENT;
    sock.refs[1]++;
    dead = killed = reaped = 0;
    alive = 1;
    spawns++;
    *pid = 4000 + spawns;
    CHECK(!pthread_create(&child, NULL, child_main, (void *)(intptr_t)atoi(args[2])));
    return 0;
}
static pid_t f_waitpid(pid_t pid, int *status, int flags) {
    (void)status;
    CHECK(flags == WNOHANG && pid == 4000 + spawns);
    pthread_mutex_lock(&os);
    const int now = dead;
    pthread_mutex_unlock(&os);
    if (!now)
        return 0;
    pthread_join(child, NULL);
    reaped = 1;
    alive = 0;
    return pid;
}
static int session_pid;
static int f_kill(pid_t pid, int sig) {
    if (!sig) {
        errno = ESRCH;
        return pid == session_pid ? 0 : -1;
    }
    CHECK(sig == SIGKILL && pid == 4000 + spawns);
    pthread_mutex_lock(&os);
    killed = 1;
    kills++;
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&os);
    return 0;
}

/* ---------------------------------------------------------------- the clip */

/* The parameter sets of a real recording of the goggles (High, level 5.2, one reference picture, 1920x1080). */
static const uint8_t SPS[] = {0x67, 0x64, 0x00, 0x34, 0xac, 0x4d, 0x00, 0xf0, 0x04, 0x4f, 0xcb, 0x35, 0x01, 0x01,
                              0x01, 0x40, 0x00, 0x00, 0xfa, 0x40, 0x00, 0x75, 0x30, 0x03, 0xc7, 0x0c, 0xa8};
static const uint8_t PPS[] = {0x68, 0xee, 0x3c, 0xb0};
#define W 1920u
#define H 1080u
#define CLIP_N 75u
#define KEY_EVERY 30u
/* What picture no looks like: row y of the luma, or of the chroma (u and v). */
static uint8_t luma_of(unsigned no, unsigned y) { return (uint8_t)(no * 7u + y); }
static uint8_t u_of(unsigned no, unsigned y) { return (uint8_t)(no * 5u + y); }
static uint8_t v_of(unsigned no, unsigned y) { return (uint8_t)(no * 3u + y + 1u); }
/* Number of the picture in an access unit, -1: none. */
static int number_in(const uint8_t *p, size_t n, int *key) {
    for (size_t i = 0; i + 8 <= n; i++) {
        const int type = p[i + 4] & 31;
        if (memcmp(p + i, "\0\0\0\1", 4) || (type != 1 && type != 5))
            continue;
        *key = type == 5;
        return (p[i + 5] & 127) << 7 | (p[i + 6] & 127);
    }
    return -1;
}

/* ---------------------------------------------------------------- the code under test */

static void *f_dlopen(const char *name, int flags);
static void *f_dlsym(void *lib, const char *name);
static int f_iterate(int (*one)(struct dl_phdr_info *, size_t, void *), void *arg);
static void *f_mmap(void *at, size_t n, int prot, int flags, int fd, int64_t off);
static int f_munmap(void *p, size_t n);
static int f_mprotect(void *p, size_t n, int prot);
#define socketpair(a, b, c, d) f_socketpair(a, b, c, d)
#define close(fd) f_close(fd)
#define poll(p, n, ms) f_poll(p, n, ms)
#define send(a, b, c, d) f_send(a, b, c, d)
#define recv(a, b, c, d) f_recv(a, b, c, d)
#define sendmsg(a, b, c) f_sendmsg(a, b, c)
#define recvmsg(a, b, c) f_recvmsg(a, b, c)
#define fcntl(a, b, c) ((void)(a), 0)
#define posix_spawn(a, b, c, d, e, f) f_spawn(a, b, c, d, e, f)
#define waitpid(a, b, c) f_waitpid(a, b, c)
#define kill(a, b) f_kill(a, b)
#define _exit(c) f_exit(c)
#define dlopen(a, b) f_dlopen(a, b)
#define dlsym(a, b) f_dlsym(a, b)
#define dl_iterate_phdr(a, b) f_iterate(a, b)
#define mmap(a, b, c, d, e, f) f_mmap(a, b, c, d, e, f)
#define munmap(a, b) f_munmap(a, b)
#define mprotect(a, b, c) f_mprotect(a, b, c)
#define VDEC_RUN_DIR ""
#define VDEC_TCP "tcp.txt"
static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static int card_gone;
static unsigned card_stall_us;
static size_t card_read(void *p, size_t size, size_t n, FILE *f) {
    if (card_stall_us)
        usleep(card_stall_us), card_stall_us = 0;
    return card_gone ? 0 : fread(p, size, n, f);
}
#define N3_VDEC_TEST
#define N3_REPLAY_TEST
#define N3_REPLAY_FAKE_DECODER
#define fread(p, size, n, f) card_read(p, size, n, f)
#include "n3_play.h"
#undef fread
#undef close
#undef kill
#undef _exit

/* ---------------------------------------------------------------- DJI's libraries */

enum { FINE, LATE, SLOW, NEVER, TWICE, SWAPPED, ERROR_CB, EMPTY, KEEPS_LAST, BAD_LAYOUT, NO_STAMP, WRONG, QUITS, STUCK };
static int mode, mode_at; /* what the decoder does wrong, and at which picture */
static int calls, fail_call, symbols, no_symbol;
static const char *hang_name, *no_library, *failed;
static struct {
    uint8_t mem[VDEC_FRAMES][VDEC_FRAME_BYTES], ram[VDEC_FRAMES][VDEC_FRAME_BYTES]; /* what the CPU sees; what is in memory */
    uint8_t strm[VDEC_STRMS][VDEC_STRM_BYTES];
    int frames, strms, flushed[VDEC_FRAMES], no[VDEC_FRAMES]; /* no: picture in it while the renderer has it, or -1 */
    vdec_open_cfg cb;
    void *in[VDEC_STRMS], *spare[VDEC_FRAMES];
    unsigned nin, nspare;
    int running, stop, last;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t more;
} lib = {.lock = PTHREAD_MUTEX_INITIALIZER, .more = PTHREAD_COND_INITIALIZER};

static void hang(void) {
    CHECK(in_child); /* the renderer never calls them */
    pthread_mutex_lock(&os);
    for (;;) {
        die_if_killed();
        os_wait(5000);
    }
}
/* Every call of the libraries comes through here. */
static int call(const char *name) {
    if (hang_name && !strcmp(name, hang_name))
        hang();
    if (++calls != fail_call)
        return 0;
    failed = name;
    return -7;
}
#define CALL(name) do { const int rc_ = call(name); if (rc_) return rc_; } while (0)
static int l_init(vdec_dev *d) {
    CALL("initialize");
    CHECK(!strcmp(d[0].name, "/dev/vdec0") && !strcmp(d[1].name, "/dev/ion0") && !d[2].name && d[0].attach && d[1].detach);
    return 0;
}
static void *lib_decode(void *none);
/* What DJI's library is given is what ../video0-rx/n3_video0_rx.c gives it: that has run on goggles. */
static int l_open(const char *name, void *cfg, void **dev) {
    CALL("open");
    if (!strcmp(name, "/dev/vdec0")) {
        lib.cb = *(vdec_open_cfg *)cfg;
        CHECK(lib.cb.codec == 0 && lib.cb.one == 1);
        for (int i = 0; i < 4; i++)
            CHECK(lib.cb.user[i]);
    }
    *dev = (void *)name;
    return 0;
}
static int l_start(void *dev, void *cfg) {
    CALL("start");
    if (!strcmp(dev, "/dev/vdec0")) {
        const vdec_start_cfg *c = cfg;
        CHECK(c->no_reorder == 1 && c->stride_align == 256 && c->pool->nframes == VDEC_FRAMES && c->pool->nstrms == VDEC_STRMS);
        CHECK(c->pool->frames == vd.frame && c->pool->strms == vd.strm && !c->scale_w && !c->scale_h && !c->flag24 && !c->val2c);
        static const struct { unsigned at, v; } nv12[] = {{0x28, 2}, {0x38, W}, {0x3c, H}, {0x40, 2048}, {0x4c, H}, {0x5c, 2048},
                                                          {0x60, H * 2048}, {0x68, H / 2}, {0xb0, 2}};
        for (unsigned i = 0; i < VDEC_FRAMES; i++) {
            CHECK(VDEC_PTR(vd.frame[i], 0x20) == lib.mem[i]);
            for (unsigned k = 0; k < sizeof nv12 / sizeof *nv12; k++)
                CHECK(VDEC_U32(vd.frame[i], nv12[k].at) == nv12[k].v);
        }
        for (unsigned i = 0; i < VDEC_STRMS; i++)
            CHECK(VDEC_PTR(vd.strm[i], 0x20) == lib.strm[i] && VDEC_U32(vd.strm[i], 0x30) == W && VDEC_U32(vd.strm[i], 0x34) == H);
        lib.stop = 0;
        lib.last = -1;
        CHECK(!pthread_create(&lib.thread, NULL, lib_decode, NULL));
        lib.running = 1;
    }
    return 0;
}
static int l_alloc(void *ion, void **mem, size_t n, uint32_t align, uint32_t heap, uint32_t flags) {
    (void)align, (void)heap;
    CALL("alloc");
    CHECK(!strcmp(ion, "/dev/ion0"));
    if (n == VDEC_STRM_BYTES) {
        CHECK(!flags);
        *mem = lib.strm[lib.strms++];
    } else {
        CHECK(n == VDEC_FRAME_BYTES && flags == 0x10);
        *mem = lib.mem[lib.frames++];
    }
    return 0;
}
static int l_map(void *mem, void **va) {
    CALL("map");
    *va = mem;
    return 0;
}
static int frame_of(const void *mem) { return (int)(((const uint8_t *)mem - lib.mem[0]) / sizeof lib.mem[0]); }
static int l_fd(void *mem, int *fd) {
    CALL("fd");
    *fd = FRAME_FD + frame_of(mem);
    return 0;
}
/* Cached memory: what the decoder wrote is seen only after this. */
static int l_sync(void *mem, uint32_t dir) {
    CALL("sync");
    const int i = frame_of(mem);
    if (dir == 1)
        memcpy(lib.mem[i], lib.ram[i], sizeof lib.mem[i]);
    else
        lib.flushed[i] = 1;
    return 0;
}
static int l_decstrm(void *dev, void **what) {
    CALL("decstrm");
    CHECK(!strcmp(dev, "/dev/vdec0") && !what[0] != !what[1] && !pthread_equal(pthread_self(), lib.thread));
    pthread_mutex_lock(&lib.lock);
    if (what[0]) {
        const int i = frame_of(VDEC_PTR(what[0], 0x20));
        CHECK(lib.flushed[i]);
        for (unsigned k = 0; k < lib.nspare; k++)
            CHECK(lib.spare[k] != what[0]); /* it has that frame already */
        /* The renderer had it: its picture is as it was, without a banner. */
        for (unsigned y = 0; lib.no[i] >= 0 && y < H; y++)
            CHECK(lib.mem[i][y * 2048u + 5] == luma_of(lib.no[i], y));
        lib.no[i] = -1;
        memset(lib.mem[i], 0xee, sizeof lib.mem[i]); /* it is the decoder's again: whoever still reads it shows this */
        lib.spare[lib.nspare++] = what[0];
    } else {
        int key;
        const int no = number_in(VDEC_PTR(what[1], 0x20), VDEC_U32(what[1], 0x40), &key);
        if (no >= mode_at && (mode == QUITS || mode == STUCK)) {
            pthread_mutex_unlock(&lib.lock);
            if (mode == QUITS)
                f_exit(1);
            hang();
        }
        CHECK(lib.nin < VDEC_STRMS);
        lib.in[lib.nin++] = what[1];
    }
    pthread_cond_broadcast(&lib.more);
    pthread_mutex_unlock(&lib.lock);
    return 0;
}
static int l_attach(void) { return 0; }
static void *lib_decode(void *none) {
    (void)none;
    void *kept = NULL; /* SWAPPED: the frame that comes one too late */
    pthread_mutex_lock(&lib.lock);
    for (;;) {
        while (!lib.stop && (!lib.nin || !lib.nspare))
            pthread_cond_wait(&lib.more, &lib.lock);
        if (lib.stop)
            break;
        void *s = lib.in[0], *f = lib.spare[0];
        memmove(lib.in, lib.in + 1, --lib.nin * sizeof *lib.in);
        memmove(lib.spare, lib.spare + 1, --lib.nspare * sizeof *lib.spare);
        pthread_mutex_unlock(&lib.lock);
        const uint8_t *p = VDEC_PTR(s, 0x20);
        const unsigned n = VDEC_U32(s, 0x40);
        int key = 0;
        const int no = number_in(p, n, &key), i = frame_of(VDEC_PTR(f, 0x20)), now = no >= mode_at;
        CHECK(no >= 0 && VDEC_U32(s, 0x30) == W && VDEC_U32(s, 0x34) == H);
        CHECK(key || no == lib.last + 1); /* the picture it refers to was decoded */
        CHECK(!key || (!memcmp(p, "\0\0\0\1\x67\x64\0\x2a", 8))); /* parameter sets first, level 4.2 */
        lib.last = no;
        const uint64_t stamp = VDEC_U64(s, 0x1c0);
        if (mode == LATE && now)
            usleep(40000); /* 25 a second, far below the clip's 60 */
        else if (mode == SLOW)
            usleep(11000);
        lib.cb.strm_empty(lib.cb.user[0], s);
        if ((mode == NEVER && now) || (mode == KEEPS_LAST && no == (int)CLIP_N - 1)) {
            pthread_mutex_lock(&lib.lock);
            continue;
        }
        if (mode == ERROR_CB && no == mode_at)
            lib.cb.error(lib.cb.user[3], f);
        lib.cb.frame_start(lib.cb.user[1], f);
        const unsigned uv = 1088u * 2048u;
        for (unsigned y = 0; y < H; y++)
            memset(lib.ram[i] + y * 2048u, luma_of(no + (mode == WRONG && no == mode_at), y), W);
        for (unsigned y = 0; y < H / 2; y++)
            for (unsigned x = 0; x < W; x += 2)
                lib.ram[i][uv + y * 2048u + x] = u_of(no, y), lib.ram[i][uv + y * 2048u + x + 1] = v_of(no, y);
        const int empty = mode == EMPTY && no == mode_at;
        VDEC_U32(f, 0x60) = mode == BAD_LAYOUT && now ? 3u << 20 : uv;
        VDEC_U32(f, 0x50) = empty ? 0 : uv;
        VDEC_U32(f, 0x6c) = empty ? 0 : uv / 2;
        VDEC_U64(f, 0x2f8) = mode == NO_STAMP ? 0 : stamp;
        lib.no[i] = -1;
        if (mode == SWAPPED && no == mode_at)
            kept = f;
        else
            lib.cb.frame_full(lib.cb.user[2], f);
        if (mode == TWICE && no == mode_at)
            lib.cb.frame_full(lib.cb.user[2], f);
        if (kept && kept != f) {
            lib.cb.frame_full(lib.cb.user[2], kept);
            kept = NULL;
        }
        pthread_mutex_lock(&lib.lock);
    }
    pthread_mutex_unlock(&lib.lock);
    return NULL;
}
/* The end of the decoder's process: its threads and its memory go with it. */
static void lib_end(void) {
    if (lib.running) {
        pthread_mutex_lock(&lib.lock);
        lib.stop = 1;
        pthread_cond_broadcast(&lib.more);
        pthread_mutex_unlock(&lib.lock);
        pthread_join(lib.thread, NULL);
    }
    lib.running = lib.frames = lib.strms = 0;
    lib.nin = lib.nspare = 0;
    memset(lib.flushed, 0, sizeof lib.flushed);
    memset(lib.no, -1, sizeof lib.no);
    for (unsigned i = 0; i < VDEC_FRAMES; i++)
        free(vd.frame[i]), vd.frame[i] = NULL;
    for (unsigned i = 0; i < VDEC_STRMS; i++)
        free(vd.strm[i]), vd.strm[i] = NULL;
}
static void *f_dlopen(const char *name, int flags) {
    (void)flags;
    CHECK(in_child); /* the renderer loads nothing for it */
    return no_library && !strcmp(name, no_library) ? NULL : (void *)name;
}
static void *f_dlsym(void *from, const char *name) {
    static const struct { const char *lib, *name; void *f; } all[] = {
        {"libduml_hal.so", "duss_hal_initialize", (void *)l_init},
        {"libduml_hal.so", "duss_hal_device_open", (void *)l_open},
        {"libduml_hal.so", "duss_hal_device_start", (void *)l_start},
        {"libduml_hal.so", "duss_hal_mem_alloc", (void *)l_alloc},
        {"libduml_hal.so", "duss_hal_mem_map", (void *)l_map},
        {"libduml_hal.so", "duss_hal_mem_get_fd", (void *)l_fd},
        {"libduml_hal.so", "duss_hal_mem_sync", (void *)l_sync},
        {"libduml_hal.so", "duss_hal_attach_ion_mem", (void *)l_attach},
        {"libduml_hal.so", "duss_hal_detach_ion_mem", (void *)l_attach},
        {"libduml_vcodec.so", "duss_hal_attach_vdec", (void *)l_attach},
        {"libduml_vcodec.so", "duss_hal_detach_vdec", (void *)l_attach},
        {"libduml_vcodec.so", "duss_hal_vdec_decstrm", (void *)l_decstrm},
    };
    if (++symbols == no_symbol)
        return NULL;
    for (unsigned i = 0; i < sizeof all / sizeof *all; i++)
        if (!strcmp(all[i].name, name) && !strcmp(all[i].lib, from))
            return all[i].f;
    CHECK(!"a symbol that the library does not have");
    return NULL;
}
/* A loaded library whose jump table has the debug hub's functions among others. */
static struct {
    _Alignas(4096) void *slot[5];
    ElfW(Dyn) dyn[6];
    ElfW(Rela) rel[5];
    ElfW(Sym) sym[5];
    char names[128];
} image;
static int unlocked;
static int f_mprotect(void *p, size_t n, int prot) {
    CHECK(p == (void *)image.slot && n == 4096 && prot == (PROT_READ | PROT_WRITE));
    unlocked = 1;
    return 0;
}
static int f_iterate(int (*one)(struct dl_phdr_info *, size_t, void *), void *arg) {
    static const char *const names[] = {"debug_hub_init", "malloc", "debug_hub_deinit", "debug_hub_dump_stream_buffer",
                                        "debug_hub_dump_frame_buffer"};
    const uintptr_t base = (uintptr_t)&image;
#define AT(p) ((uintptr_t)(p) - base)
    size_t at = 1;
    for (unsigned i = 0; i < 5; i++) {
        image.slot[i] = &image;
        strcpy(image.names + at, names[i]);
        image.sym[i].st_name = (uint32_t)at;
        at += strlen(names[i]) + 1;
        image.rel[i].r_offset = AT(&image.slot[i]);
        image.rel[i].r_info = (uint64_t)i << 32 | 1026; /* R_AARCH64_JUMP_SLOT */
    }
    const struct { int64_t tag; uint64_t v; } d[6] = {{DT_JMPREL, AT(image.rel)}, {DT_SYMTAB, AT(image.sym)}, {DT_STRTAB, AT(image.names)},
                                                    {DT_PLTRELSZ, sizeof image.rel}, {DT_PLTREL, DT_RELA}, {DT_NULL, 0}};
    for (unsigned i = 0; i < 6; i++)
        image.dyn[i].d_tag = d[i].tag, image.dyn[i].d_un.d_val = d[i].v;
    const ElfW(Phdr) head = {.p_type = PT_DYNAMIC, .p_vaddr = AT(image.dyn)};
    struct dl_phdr_info with = {.dlpi_addr = base, .dlpi_name = "libduml_vcodec.so", .dlpi_phdr = &head, .dlpi_phnum = 1};
    struct dl_phdr_info without = {.dlpi_name = "[vdso]"};
    return one(&without, sizeof without, arg) || one(&with, sizeof with, arg);
}
static int no_map;
static void *f_mmap(void *at, size_t n, int prot, int flags, int fd, int64_t off) {
    (void)at;
    CHECK(n == VDEC_FRAME_BYTES && prot == PROT_READ && flags == MAP_SHARED && !off && !in_child);
    if (no_map)
        return MAP_FAILED;
    maps++;
    return lib.mem[fd - FRAME_FD];
}
static int f_munmap(void *p, size_t n) {
    CHECK(p && n == VDEC_FRAME_BYTES && maps > 0);
    maps--;
    return 0;
}

/* ---------------------------------------------------------------- the software decoder */

#define SOFT_LAG 2u
static unsigned soft_opened, soft_n, soft_in[8];
static int soft_last;
static uint8_t soft_y[W * H], soft_u[W * H / 4], soft_v[W * H / 4];
static int soft_decode(void *ctx, frame_prefix *v, int *got, void *packet) {
    (void)ctx, (void)v;
    uint8_t *p;
    int size, key = 0;
    memcpy(&p, (uint8_t *)packet + 0x18, sizeof p);
    memcpy(&size, (uint8_t *)packet + 0x2c, sizeof size);
    if (size) {
        const int no = number_in(p, size, &key);
        CHECK(no >= 0 && (key || no == soft_last + 1));
        if (soft_last < 0) /* it may start anywhere: the clip's parameter sets, then the picture with its own */
            CHECK(key && !memcmp(p + 4, SPS, sizeof SPS) && !memcmp(p + 12 + sizeof SPS + sizeof PPS, SPS, sizeof SPS));
        soft_last = no;
        soft_in[soft_n++] = no;
    }
    *got = soft_n > (size ? SOFT_LAG : 0);
    if (*got) {
        const unsigned no = soft_in[0];
        memmove(soft_in, soft_in + 1, --soft_n * sizeof *soft_in);
        for (unsigned y = 0; y < H; y++)
            memset(soft_y + y * W, luma_of(no, y), W);
        for (unsigned y = 0; y < H / 2; y++)
            memset(soft_u + y * W / 2, u_of(no, y), W / 2), memset(soft_v + y * W / 2, v_of(no, y), W / 2);
    }
    return size;
}
static void soft_packet(void *packet) { (void)packet; }
static void soft_free_ctx(void **ctx) { *ctx = NULL; }
static void soft_free_frame(frame_prefix **frame) { *frame = NULL; }
static int h264_start(int cheap) {
    (void)cheap;
    static frame_prefix frame = {.data = {soft_y, soft_u, soft_v}, .stride = {W, W / 2, W / 2}, .w = W, .h = H};
    av.ctx = av.frame = &frame;
    av.decode = soft_decode;
    av.packet_init = soft_packet;
    av.free_ctx = soft_free_ctx;
    av.free_frame = soft_free_frame;
    soft_n = 0;
    soft_last = -1;
    soft_opened++;
    return 1;
}
static int h264_open(void) { return h264_start(1); }

/* ---------------------------------------------------------------- the player */

/* A key picture every 30, as our recorder's 0.5 s; one gap in the capture. */
static void make_clip(const char *name, unsigned n, const uint8_t *sps, unsigned nsps) {
    static n3_mp4 m;
    uint8_t set[80] = {0, 0, 0, 1};
    FILE *f = fopen(name, "wb+");
    CHECK(f && !mp4_begin(&m, f));
    memcpy(set + 4, sps, nsps);
    CHECK(!mp4_nals(&m, set, 4 + nsps, 0, 1));
    memcpy(set + 4, PPS, sizeof PPS);
    CHECK(!mp4_nals(&m, set, 4 + sizeof PPS, 0, 1));
    m.frame_ticks = 1500;
    static uint8_t pic[24000]; /* the mean of a real clip */
    memset(pic, 0x55, sizeof pic);
    for (unsigned i = 0; i < n; i++) {
        const uint8_t head[] = {0, 0, 0, 1, i % KEY_EVERY ? 0x41 : 0x65, 128 | i >> 7, 128 | (i & 127)};
        memcpy(pic, head, sizeof head);
        CHECK(!mp4_nals(&m, pic, sizeof pic, i * 1500 + (i > 40) * 4500, 0));
    }
    CHECK(!mp4_finish(&m) && !fclose(f));
}
static uint64_t clip_at(unsigned i) { return i * 16667ull - i / 3 + (i > 40) * 50000ull; }

static int row_on(const void *ctx, int y, int chroma) { (void)ctx, (void)chroma; return y >= 100 && y < 140; }
static void row_banner(uint8_t *row, int y, int chroma, const void *ctx) {
    (void)y, (void)ctx;
    memset(row + 200, chroma ? 128 : 235, 400);
}
static struct {
    unsigned shown, hw_shown;
    int first, last, hw;
    unsigned biggest_step;  /* between the numbers of two pictures on the display */
    uint64_t longest_dark;  /* between two pictures on the display */
    uint64_t longest_call;  /* the display thread was away */
    replay_stats all;
    char why[48];
} seen;
/* The loop of n3_analog_disp.c. leave_at: the user leaves after so many pictures; stall_at, gone_at: the card. */
static unsigned leave_at, stall_at, gone_at;
static void play(const char *name, const char *what, int m, int at) {
    static uint8_t surface[2048u * H * 3 / 2];
    const play_overlay ov = {row_on, row_banner, NULL};
    static replay r;
    scene = what;
    mode = m, mode_at = at;
    calls = symbols = 0;
    soft_opened = 0;
    failed = NULL;
    memset(&seen, 0, sizeof seen);
    seen.first = seen.last = -1;
    FILE *f = fopen(name, "rb");
    CHECK(f && replay_open(&r, f));
    const uint64_t opening = now_us();
    replay_hw_open(&r); /* clip service */
    CHECK(now_us() - opening < 1700000);
    r.due = now_us();
    uint64_t before = now_us(), origin = 0;
    for (;;) {
        (void)vdec_reap();
        const uint64_t now = now_us();
        if (now < r.due) {
            usleep(r.due - now < 5000 ? r.due - now : 5000);
            continue;
        }
        const uint64_t due = r.due;
        const int show = replay_pace(&r, now);
        if (stall_at && r.index >= stall_at)
            card_stall_us = 700000, stall_at = 0;
        if (gone_at && r.index >= gone_at)
            card_gone = 1;
        const uint64_t from = now_us();
        const int got = replay_frame(&r, show, NULL, show ? surface : NULL, 2048, &ov);
        const uint64_t took = now_us() - from;
        if (took > seen.longest_call)
            seen.longest_call = took;
        if (!got)
            break;
        if (got == REPLAY_NOT_YET) {
            usleep(1000);
            continue;
        }
        CHECK(got == 2);
        if (!show)
            continue;
        /* Which picture is it? All of it must be of the same one, with the banner on top. */
        const uint8_t *uv = surface + 2048u * H;
        const int step = (uint8_t)(surface[0] - luma_of(seen.last < 0 ? 0 : seen.last, 0)) * 183u % 256u; /* 1/7 mod 256 */
        const int no = (seen.last < 0 ? 0 : seen.last) + step;
        CHECK(seen.last < 0 || step > 0);
        for (unsigned y = 0; y < H; y++)
            CHECK(surface[y * 2048u + 1919] == luma_of(no, y) &&
                  surface[y * 2048u + 300] == (y >= 100 && y < 140 ? 235 : luma_of(no, y)));
        for (unsigned y = 0; y < H / 2; y++)
            CHECK(uv[y * 2048u + 1918] == u_of(no, y) && uv[y * 2048u + 1919] == v_of(no, y) &&
                  uv[y * 2048u + 300] == (y >= 50 && y < 70 ? 128 : u_of(no, y)));
        if (seen.last < 0)
            seen.first = no, origin = r.all.wall_from - clip_at(no);
        else {
            if ((unsigned)step > seen.biggest_step)
                seen.biggest_step = step;
            if (now_us() - before > seen.longest_dark)
                seen.longest_dark = now_us() - before;
            if (!r.all.restarts) /* at its own time, whichever decoder it came from */
                CHECK(due - origin + 2500 > clip_at(no) && due - origin < clip_at(no) + 2500);
        }
        before = now_us();
        seen.last = no;
        seen.shown++;
        if (leave_at && seen.shown == leave_at)
            break;
    }
    seen.all = r.all;
    seen.hw = r.hw;
    seen.hw_shown = r.hw_shown;
    snprintf(seen.why, sizeof seen.why, "%s", r.hw_why ? r.hw_why : "");
    replay_log(&r, now_us(), 1);
    const uint64_t closing = now_us();
    replay_close(&r);
    CHECK(now_us() - closing < 50000); /* the display thread does not wait for the process */
    while (!vdec_reap()) {
        CHECK(now_us() - closing < 1000000);
        usleep(2000);
    }
    /* Everything is free again. */
    CHECK(!alive && !frame_fds && !maps && !sock.refs[0] && !sock.refs[1] && !lib.running);
    leave_at = stall_at = gone_at = card_gone = 0;
    printf("  %-28s shown=%u hw=%u step=%u dark_ms=%u call_ms=%u %s\n", what, seen.shown, seen.hw_shown, seen.biggest_step,
           (unsigned)(seen.longest_dark / 1000), (unsigned)(seen.longest_call / 1000), seen.why);
    fflush(stdout);
}
/* The clip went on in software: to its end, in order, without a hole of more than the way to the next key picture. */
static void check_software(const char *why) {
    CHECK(!seen.hw && seen.last == (int)CLIP_N - 1 && soft_opened);
    CHECK(!why || !strncmp(seen.why, why, strlen(why)));
    CHECK(seen.why[0] && seen.biggest_step <= KEY_EVERY + 1);
    CHECK(seen.longest_dark < 1000000 && seen.longest_call < 300000);
}

/* ---------------------------------------------------------------- the tests */

static void bits(uint8_t *p, unsigned *at, unsigned v, unsigned n) {
    for (; n--; ++*at)
        p[*at / 8] |= (uint8_t)((v >> n & 1u) << (7 - *at % 8));
}
static void ue(uint8_t *p, unsigned *at, unsigned v) {
    unsigned n = 1;
    while ((v + 1) >> n)
        n++;
    bits(p, at, v + 1, 2 * n - 1);
}
/* A High profile SPS with these values. */
static const char *unfit(unsigned profile, unsigned chroma, unsigned depth, unsigned order, unsigned refs, unsigned w, unsigned h,
                         unsigned frames) {
    uint8_t p[64] = {0};
    unsigned at = 0;
    bits(p, &at, 0x67, 8), bits(p, &at, profile, 8), bits(p, &at, 0, 8), bits(p, &at, 52, 8), ue(p, &at, 0);
    if (profile >= 100)
        ue(p, &at, chroma), ue(p, &at, depth), ue(p, &at, depth), bits(p, &at, 0, 2);
    ue(p, &at, 4), ue(p, &at, order), ue(p, &at, refs), bits(p, &at, 0, 1), ue(p, &at, w), ue(p, &at, h);
    bits(p, &at, frames, 1), bits(p, &at, 1, 1), bits(p, &at, 0xff, 8), bits(p, &at, 1, 1);
    return vdec_unfit(p, at / 8 + 1);
}
static void clips_that_fit(void) {
    scene = "which clips fit";
    CHECK(!vdec_unfit(SPS, sizeof SPS));
    CHECK(!unfit(100, 1, 0, 2, 1, 119, 67, 1) && !unfit(77, 1, 0, 2, 4, 119, 67, 1) && !unfit(66, 1, 0, 2, 1, 119, 67, 1));
    CHECK(!strcmp(unfit(110, 1, 2, 2, 1, 119, 67, 1), "profile") && !strcmp(unfit(100, 2, 0, 2, 1, 119, 67, 1), "colour format"));
    CHECK(!strcmp(unfit(100, 1, 2, 2, 1, 119, 67, 1), "colour format"));
    CHECK(!strcmp(unfit(100, 1, 0, 0, 1, 119, 67, 1), "picture order"));
    CHECK(!strcmp(unfit(100, 1, 0, 2, 5, 119, 67, 1), "reference pictures"));
    CHECK(!strcmp(unfit(100, 1, 0, 2, 1, 79, 44, 1), "size") && !strcmp(unfit(100, 1, 0, 2, 1, 119, 33, 0), "size"));
    for (unsigned n = 0; n < 10; n++) /* cut short */
        CHECK(vdec_unfit(SPS, n));
    uint8_t au[48] = {0, 0, 0, 1};
    memcpy(au + 4, SPS, sizeof SPS);
    memcpy(au + 4 + sizeof SPS, "\0\0\0\1\x65\0\0\0\1\x67\x64\0\x34", 13); /* behind the picture nothing is touched */
    vdec_lower_level(au, 4 + sizeof SPS + 13);
    CHECK(au[7] == 42 && au[4 + sizeof SPS + 12] == 0x34);
}
static void beside_a_session(void) {
    scene = "session";
    FILE *f;
    remove("disp.pid"), remove("sdr_daemon.pid"), remove("tcp.txt");
    CHECK(!vdec_session());
    CHECK((f = fopen("disp.pid", "w")) && fprintf(f, "77\n") > 0 && !fclose(f));
    session_pid = 77;
    CHECK(vdec_session() && vdec_check("clip.mp4") == 1 && !spawns);
    session_pid = 0; /* left over from a session that crashed */
    CHECK(!vdec_session());
    const char *head = "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n";
    const struct { const char *line; int busy; } tcp[] = {
        {"   0: 00000000:15C4 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 1 1 0\n", 1},
        {"   0: 0100A8C0:15C4 0200A8C0:C001 01 00000000:00000000 00:00000000 00000000     0        0 1 1 0\n", 1},
        {"   0: 0100A8C0:15C4 0200A8C0:C001 06 00000000:00000000 00:00000000 00000000     0        0 1 1 0\n", 0},
        {"   0: 0100A8C0:C001 0200A8C0:15C4 01 00000000:00000000 00:00000000 00000000     0        0 1 1 0\n", 0}};
    for (int i = 0; i < 4; i++) {
        CHECK((f = fopen("tcp.txt", "w")) && fprintf(f, "%s%s", head, tcp[i].line) > 0 && !fclose(f));
        CHECK(!vdec_session() == !tcp[i].busy);
    }
    remove("disp.pid"), remove("tcp.txt");
}
static void all_well(void) {
    play("clip.mp4", "all well", FINE, 0);
    CHECK(seen.hw && !soft_opened && !seen.why[0] && seen.last == (int)CLIP_N - 1 && !seen.first);
    CHECK(seen.hw_shown == CLIP_N && seen.all.decoded == CLIP_N && !seen.all.jumps && !seen.all.restarts && !kills);
    CHECK(seen.shown == CLIP_N && seen.biggest_step == 1);
    CHECK(unlocked && image.slot[0] == (void *)vdec_hub_init && image.slot[1] == (void *)&image);
    CHECK(image.slot[2] == (void *)vdec_hub_none && image.slot[3] == image.slot[2] && image.slot[4] == image.slot[2]);
    play("clip.mp4", "11 ms a picture", SLOW, 0); /* the software decoder needs about 20 */
    CHECK(seen.hw && seen.hw_shown == CLIP_N);
    play("clip.mp4", "no stamps", NO_STAMP, 0);
    CHECK(seen.hw && seen.hw_shown == CLIP_N);
    play("clip.mp4", "keeps the last picture", KEEPS_LAST, 0);
    CHECK(seen.hw && seen.hw_shown == CLIP_N - 1 && !soft_opened);
    play("clip.mp4", "a frame without a picture", EMPTY, 10); /* the picture itself never comes */
    check_software("pictures out of order");
}
static void too_slow(void) {
    play("clip.mp4", "25 pictures a second", LATE, 10); /* goes on at key pictures, as the software does */
    CHECK(seen.hw && !soft_opened && seen.all.jumps && seen.all.decoded + seen.all.skipped == CLIP_N);
    CHECK(seen.shown == seen.hw_shown); /* what is decoded is shown */
}
static void wrong_pictures(void) {
    static const struct { int mode, at; const char *what, *why; } bad[] = {
        {NEVER, 0, "never a picture", "no answer"},
        {NEVER, 20, "no picture after 20", "no answer"},
        {NEVER, 70, "no picture after 70", NULL},
        {TWICE, 12, "a picture twice", NULL}, /* noticed as that, or as one out of order */
        {SWAPPED, 12, "pictures swapped", "pictures out of order"},
        {ERROR_CB, 0, "an error at the first", "decoder"},
        {ERROR_CB, 31, "an error at 31", "decoder"},
        {BAD_LAYOUT, 12, "a layout beyond the frame", "picture layout"},
        {QUITS, 0, "ends at the first", "process ended"},
        {QUITS, 33, "ends at 33", "process ended"},
        {STUCK, 0, "hangs at the first", "no answer"},
        {STUCK, 20, "hangs at 20", "no answer"},
    };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        const int before = kills;
        play("clip.mp4", bad[i].what, bad[i].mode, bad[i].at);
        if (bad[i].at == 70) { /* no key picture is left: the clip ends */
            CHECK(!seen.hw && seen.last >= 68 && !strcmp(seen.why, "no answer"));
            continue;
        }
        check_software(bad[i].why);
        CHECK(seen.first == 0);
        CHECK(kills - before == (bad[i].mode == STUCK)); /* only a process that hangs has to be killed */
    }
    play("clip.mp4", "the last picture twice", TWICE, CLIP_N - 1);
    CHECK(seen.shown == CLIP_N && !strcmp(seen.why, "a picture twice") && !soft_opened);
}
/* Every call of DJI's libraries fails once, and every symbol is missing once. */
static void each_call(void) {
    play("clip.mp4", "count the calls", FINE, 0);
    const int all = symbols;
    leave_at = 1;
    play("clip.mp4", "calls to the first picture", FINE, 0);
    const int start = 1 + 4 + 2 * VDEC_STRMS + 3 * VDEC_FRAMES + VDEC_FRAMES + VDEC_FRAMES;
    CHECK(all == 12 && calls > start);
    for (int i = 1; i <= start; i++) {
        fail_call = i;
        leave_at = 1;
        play("clip.mp4", "a call fails", FINE, 0);
        CHECK(!seen.hw && soft_opened == 1 && seen.first == 0 && failed && strstr(seen.why, "(-7)"));
    }
    fail_call = start + 30; /* while it plays */
    play("clip.mp4", "a call fails later", FINE, 0);
    check_software(NULL);
    fail_call = 0;
    for (no_symbol = 1; no_symbol <= all; no_symbol++) {
        leave_at = 1;
        play("clip.mp4", "a symbol is missing", FINE, 0);
        CHECK(!seen.hw && soft_opened == 1);
    }
    no_symbol = 0;
    static const char *const libs[] = {"libduml_hal.so", "libduml_vcodec.so"};
    for (int i = 0; i < 2; i++) {
        no_library = libs[i];
        leave_at = 1;
        play("clip.mp4", "no library", FINE, 0);
        CHECK(!seen.hw && !strncmp(seen.why, "library", 7));
    }
    no_library = NULL;
    static const char *const names[] = {"initialize", "open", "start", "alloc", "sync", "decstrm"};
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
        hang_name = names[i];
        leave_at = 1;
        const int before = kills;
        play("clip.mp4", "a call hangs", FINE, 0);
        CHECK(!seen.hw && soft_opened == 1 && !strcmp(seen.why, "did not open in time") && kills == before + 1);
    }
    hang_name = NULL;
    no_spawn = 1;
    leave_at = 1;
    play("clip.mp4", "no process", FINE, 0);
    CHECK(!seen.hw && !strncmp(seen.why, "start", 5));
    no_spawn = 0;
    no_map = 1;
    leave_at = 1;
    play("clip.mp4", "no frames mapped", FINE, 0);
    CHECK(!seen.hw && !strcmp(seen.why, "frames"));
    no_map = 0;
}
/* The next clip is opened while the process of the last one still hangs. */
static void next_clip_at_once(void) {
    scene = "a clip left while the decoder hangs";
    mode = STUCK, mode_at = 0;
    static uint8_t surface[2048u * H * 3 / 2];
    static replay r;
    FILE *f = fopen("clip.mp4", "rb");
    CHECK(f && replay_open(&r, f));
    replay_hw_open(&r);
    CHECK(r.hw && replay_frame(&r, 1, NULL, surface, 2048, NULL) == REPLAY_NOT_YET);
    usleep(20000);
    const int before = kills;
    replay_close(&r);
    play("clip.mp4", "the next clip at once", FINE, 0);
    CHECK(seen.hw && seen.hw_shown == CLIP_N && kills == before + 1);
}
static void user_and_card(void) {
    next_clip_at_once();
    leave_at = 20;
    play("clip.mp4", "any key", FINE, 0);
    CHECK(seen.hw && seen.shown == 20 && !soft_opened);
    stall_at = 30;
    play("clip.mp4", "the card stalls", FINE, 0);
    CHECK(seen.hw && seen.all.restarts == 1 && seen.all.stall_us >= 700000 && !seen.all.skipped && !soft_opened);
    gone_at = 30;
    play("clip.mp4", "the card is gone", FINE, 0);
    CHECK(seen.hw && seen.hw_shown == 30 && !soft_opened); /* all that was read */
    /* A clip with a broken end: the last picture is not all there. */
    static uint8_t copy[8u << 20];
    FILE *f = fopen("clip.mp4", "rb");
    CHECK(f);
    const size_t n = fread(copy, 1, sizeof copy, f);
    CHECK(n > 100000 && n < sizeof copy && !fclose(f) && (f = fopen("cut.mp4", "wb")));
    CHECK(fwrite(copy, 1, n - 5000, f) == n - 5000 && !fclose(f));
    play("cut.mp4", "a broken end", FINE, 0);
    CHECK(seen.hw && seen.last == (int)CLIP_N - 2 && !soft_opened);
}
static void other_clips(void) {
    const int before = spawns;
    uint8_t small[sizeof SPS];
    memcpy(small, SPS, sizeof small);
    small[1] = 110;
    make_clip("other.mp4", 10, small, sizeof small);
    scene = "another profile";
    replay r;
    FILE *f = fopen("other.mp4", "rb");
    CHECK(f && replay_open(&r, f));
    replay_hw_open(&r);
    CHECK(!r.hw && !strcmp(r.hw_why, "profile") && spawns == before);
    replay_close(&r);
    /* With the bench file no_hw_replay nothing starts at all. */
    vdec.wanted = 0;
    scene = "no_hw_replay";
    CHECK((f = fopen("clip.mp4", "rb")) && replay_open(&r, f));
    replay_hw_open(&r);
    CHECK(!r.hw && !r.hw_why && spawns == before);
    replay_close(&r);
    vdec.wanted = 1;
}
static void bench_check(void) {
    scene = "bench check";
    mode = FINE;
    CHECK(!vdec_check("clip.mp4"));
    mode = WRONG, mode_at = 3; /* one line of the picture is another */
    CHECK(vdec_check("clip.mp4") == 1);
    mode = NEVER, mode_at = 40;
    CHECK(vdec_check("clip.mp4") == 1 && vdec_check("no.mp4") == 1);
    CHECK(!alive && !maps && !frame_fds);
}
int main(int argc, char **argv) {
    short_waits();
    memset(lib.no, -1, sizeof lib.no);
    CHECK(vdec.fd == -1);
    make_clip("clip.mp4", CLIP_N, SPS, sizeof SPS);
    const char *only = argc > 1 ? argv[1] : "";
    clips_that_fit();
    beside_a_session();
    vdec.wanted = 1;
    static const struct { const char *name; void (*run)(void); } all[] = {
        {"well", all_well}, {"slow", too_slow}, {"wrong", wrong_pictures}, {"calls", each_call}, {"card", user_and_card},
        {"other", other_clips}, {"check", bench_check}};
    for (unsigned i = 0; i < sizeof all / sizeof *all; i++)
        if (!*only || !strcmp(only, all[i].name))
            all[i].run();
    printf("n3_vdec: ok\n");
    return 0;
}
