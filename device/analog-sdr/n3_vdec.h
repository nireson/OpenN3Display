/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The goggles' H.264 decoder (/dev/vdec0) for the replay of our own MP4 clips. The bench file no_hw_replay keeps the software.
 *
 * It runs in a process of its own ("n3_analog_disp --vdec <fd>"), started when a clip opens and ended with it:
 *  - The renderer's own duss_hal_initialize and libraries stay as they are, so nothing here can keep the live picture
 *    away. libduml_vcodec.so is loaded, and its debug hub replaced, only in that process.
 *  - DJI's library can hang when it is taken down (n3_video0_rx.c ends with _exit for that reason), and it calls exit()
 *    itself on some errors. The end of a process frees the decoder and all its memory in every case.
 * The renderer sends pictures as Annex B over a socket. The process decodes them into 8 frames, whose memory the
 * renderer maps read-only. It copies a picture into its own surface, with the banner on top, and gives the frame back.
 * No frame of the decoder ever goes to VIDEO0, and nobody but the decoder writes into one: the next picture refers to it.
 *
 * The ABI is the one of ../video0-rx/n3_video0_rx.c.
 * License: GPL-3.0-or-later, see LICENSE; linking permission in THIRD_PARTY_NOTICES.md 1.1. */
#ifndef N3_VDEC_H
#define N3_VDEC_H
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32 /* there test_shim/vdec_win.h stands in for them */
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
#include <unistd.h>
#endif
#define NO_HW_REPLAY_PATH "/data/local/tmp/odji/no_hw_replay"
#define VDEC_W 1920u
#define VDEC_H 1080u
#define VDEC_STRIDE 2048u
#define VDEC_FRAMES 8u            /* as in n3_video0_rx.c */
#define VDEC_FRAME_BYTES (VDEC_STRIDE * 1088u * 3u / 2u + 4096u)
#define VDEC_STRMS 6u
#define VDEC_STRM_BYTES (1u << 20) /* a picture of our recorder has up to about 90 KB */
#define VDEC_AHEAD 3u             /* pictures inside the decoder: the next one is ready when its time comes */
#define VDEC_OPEN_US 900000u
#define VDEC_ANSWER_US 500000u    /* longer without a picture: it hangs */
#define VDEC_LAST_US 100000u      /* the same at the end of the clip: just the end */
#define VDEC_SEND_US 200000u
#define VDEC_GONE_US 300000u      /* the process ends by itself when the socket closes; then it is killed */
#define VDEC_STAMP0 5000000000ull /* above 32 bits: nothing else in a descriptor looks like it */
#define VDEC_STAMP_STEP 16667u
#define VDEC_NO_STAMP UINT64_MAX

/* Both directions. To the decoder: 'A' a picture of n bytes, which follow; 'B' frame n back.
 * From it: 'R' ready, with the frames' file descriptors; 'F' frame n has a picture; 'E' failed with code n. */
typedef struct {
    uint32_t kind;
    int32_t n;
    uint64_t stamp;
    union {
        uint32_t at[4]; /* 'F': luma stride and offset, chroma stride and offset; all 0: no picture in it */
        char why[24];
    };
} vdec_msg;

static uint64_t vdec_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* ---------------------------------------------------------------- the decoder's process */

typedef struct {
    const char *name;
    void *attach, *detach, *object; /* object: set by attach */
} vdec_dev;
typedef struct {
    uint32_t codec, one; /* 0: H.264 */
    int (*strm_empty)(void *, void *), (*frame_start)(void *, void *), (*frame_full)(void *, void *), (*error)(void *, void *);
    void *user[4], *rsv;
} vdec_open_cfg;
_Static_assert(sizeof(vdec_open_cfg) == 0x50, "vdec open ABI");
typedef struct {
    void **frames, **strms;
    uint32_t nframes, nstrms;
} vdec_pool;
typedef struct {
    uint64_t rsv[2];
    vdec_pool *pool;
    uint32_t scale_w, scale_h, stride_align, flag24;
    uint8_t no_reorder, pad[3];
    uint32_t val2c;
} vdec_start_cfg;
_Static_assert(sizeof(vdec_start_cfg) == 0x30, "vdec start ABI");
#define VDEC_STRM_DESC 0x1c8u
#define VDEC_FRAME_DESC 0x330u
#define VDEC_U32(p, off) (*(uint32_t *)((uint8_t *)(p) + (off)))
#define VDEC_U64(p, off) (*(uint64_t *)((uint8_t *)(p) + (off)))
#define VDEC_PTR(p, off) (*(void **)((uint8_t *)(p) + (off)))
/* duss_hal_mem_alloc flag and duss_hal_mem_sync directions, as DJI's own libraries use them */
#define VDEC_MEM_CACHED 0x10u
#define VDEC_SYNC_FOR_CPU 1u
#define VDEC_SYNC_FOR_DEVICE 6u

static struct {
    int (*hal_init)(vdec_dev *), (*dev_open)(const char *, void *, void **), (*dev_start)(void *, void *);
    int (*mem_alloc)(void *, void **, size_t, uint32_t, uint32_t, uint32_t), (*mem_map)(void *, void **);
    int (*mem_get_fd)(void *, int *), (*mem_sync)(void *, uint32_t), (*decstrm)(void *, void **);
    void *ion, *dev;
    void *strm_mem[VDEC_STRMS], *strm_va[VDEC_STRMS], *strm[VDEC_STRMS];
    void *frame_mem[VDEC_FRAMES], *frame_va[VDEC_FRAMES], *frame[VDEC_FRAMES];
    vdec_pool pool;
    pthread_mutex_t lock, out;
    pthread_cond_t freed;
    int busy[VDEC_STRMS];
    int fd, stamp_at; /* stamp_at: where a frame's descriptor holds the stamp of its picture */
} vd;

/* All n bytes or nothing by `until` (0: no limit). 1 done, 0 too late, -1 the other side is gone. */
static int vdec_io(int fd, void *buf, size_t n, int out, uint64_t until) {
    for (uint8_t *p = buf; n;) {
        int ms = -1;
        if (until) {
            const uint64_t now = vdec_now();
            ms = now < until ? (int)((until - now + 999u) / 1000u) : 0;
        }
        struct pollfd pf = {.fd = fd, .events = out ? POLLOUT : POLLIN};
        const int ready = poll(&pf, 1, ms);
        if (!ready)
            return 0;
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        const ssize_t k = out ? send(fd, p, n, MSG_DONTWAIT | MSG_NOSIGNAL) : recv(fd, p, n, MSG_DONTWAIT);
        if (k > 0) {
            p += k;
            n -= (size_t)k;
        } else if (!k || (errno != EAGAIN && errno != EINTR)) {
            return -1;
        }
    }
    return 1;
}
static void vdec_tell(vdec_msg m) {
    pthread_mutex_lock(&vd.out);
    (void)vdec_io(vd.fd, &m, sizeof m, 1, vdec_now() + VDEC_SEND_US);
    pthread_mutex_unlock(&vd.out);
}
static void vdec_tell_error(const char *why, int code) {
    vdec_msg m = {.kind = 'E', .n = code};
    snprintf(m.why, sizeof m.why, "%s", why);
    fprintf(stderr, "vdec: %s failed (%d)\n", why, code);
    vdec_tell(m);
}
static void vdec_die(const char *why, int code) {
    vdec_tell_error(why, code);
    _exit(1); /* never exit(): DJI's destructors hang */
}
#define VDEC_TRY(why, call) do { const int rc_ = (call); if (rc_) vdec_die(why, rc_); } while (0)

/* Callbacks, on the library's threads. None may call decstrm. */
static int vdec_strm_empty(void *user, void *desc) {
    (void)user;
    pthread_mutex_lock(&vd.lock);
    for (unsigned i = 0; i < VDEC_STRMS; i++)
        if (vd.strm[i] == desc)
            vd.busy[i] = 0;
    pthread_cond_signal(&vd.freed);
    pthread_mutex_unlock(&vd.lock);
    return 0;
}
static int vdec_frame_start(void *user, void *desc) {
    (void)user;
    (void)desc;
    return 0;
}
static int vdec_is_stamp(uint64_t v) {
    return v >= VDEC_STAMP0 && (v - VDEC_STAMP0) % VDEC_STAMP_STEP == 0 && (v - VDEC_STAMP0) / VDEC_STAMP_STEP < 1000000u;
}
static int vdec_frame_full(void *user, void *desc) {
    (void)user;
    unsigned i = 0;
    while (i < VDEC_FRAMES && vd.frame[i] != desc)
        i++;
    if (i == VDEC_FRAMES)
        return 0;
    vdec_msg m = {.kind = 'F', .n = (int)i, .stamp = VDEC_NO_STAMP};
    if (VDEC_U32(desc, 0x50) && VDEC_U32(desc, 0x6c)) { /* the planes' sizes, set by the decoder */
        const int rc = vd.mem_sync(vd.frame_mem[i], VDEC_SYNC_FOR_CPU);
        if (rc) {
            vdec_tell_error("sync", rc);
            return 0;
        }
        /* Not known where the library puts the stamp: look for it once. */
        for (int at = 0; vd.stamp_at < 0 && at < (int)VDEC_FRAME_DESC; at += 8)
            if (vdec_is_stamp(VDEC_U64(desc, at)))
                vd.stamp_at = at;
        if (vd.stamp_at >= 0)
            m.stamp = VDEC_U64(desc, vd.stamp_at);
        const uint32_t at[4] = {VDEC_U32(desc, 0x40), VDEC_U32(desc, 0x44), VDEC_U32(desc, 0x5c), VDEC_U32(desc, 0x60)};
        memcpy(m.at, at, sizeof at);
        static int said;
        if (!said++)
            fprintf(stderr, "vdec: first picture: %ux%u luma stride=%u at=%u chroma stride=%u at=%u stamp at %d\n",
                    VDEC_U32(desc, 0x38), VDEC_U32(desc, 0x3c), at[0], at[1], at[2], at[3], vd.stamp_at);
    }
    vdec_tell(m);
    return 0;
}
static int vdec_error(void *user, void *desc) {
    (void)user;
    (void)desc;
    vdec_tell_error("decoder", 0);
    return 0;
}

/* DJI's codec debug hub watches a folder in /data and aborts where it may not (n3_video0_rx.c). The receiver replaces
 * its functions by exporting its own. This program must not: its recorder uses the same library through OMX. So only
 * this process changes them, in the libraries' jump tables. */
static int vdec_hub_init(void **out, void *cfg) {
    static char hub[256];
    (void)cfg;
    if (out)
        *out = hub;
    return 0;
}
static int vdec_hub_none(void *hub) {
    (void)hub;
    return 0;
}
static int vdec_hub_out(struct dl_phdr_info *lib, size_t size, void *count) {
    (void)size;
    const uint8_t *base = (const uint8_t *)lib->dlpi_addr;
    const ElfW(Dyn) *dyn = NULL;
    for (int i = 0; i < lib->dlpi_phnum; i++)
        if (lib->dlpi_phdr[i].p_type == PT_DYNAMIC)
            dyn = (const void *)(base + lib->dlpi_phdr[i].p_vaddr);
    const ElfW(Rela) *rel = NULL;
    const ElfW(Sym) *syms = NULL;
    const char *names = NULL;
    size_t bytes = 0;
    int rela = 0;
    for (; dyn && dyn->d_tag != DT_NULL; dyn++) {
        if (dyn->d_tag == DT_JMPREL)
            rel = (const void *)(base + dyn->d_un.d_ptr);
        else if (dyn->d_tag == DT_SYMTAB)
            syms = (const void *)(base + dyn->d_un.d_ptr);
        else if (dyn->d_tag == DT_STRTAB)
            names = (const void *)(base + dyn->d_un.d_ptr);
        else if (dyn->d_tag == DT_PLTRELSZ)
            bytes = dyn->d_un.d_val;
        else if (dyn->d_tag == DT_PLTREL)
            rela = dyn->d_un.d_val == DT_RELA;
    }
    if (!rel || !syms || !names || !rela)
        return 0;
    for (size_t i = 0; i < bytes / sizeof *rel; i++) {
        const char *name = names + syms[ELF64_R_SYM(rel[i].r_info)].st_name;
        void *to = !strcmp(name, "debug_hub_init") ? (void *)vdec_hub_init
                   : !strcmp(name, "debug_hub_deinit") || !strcmp(name, "debug_hub_dump_stream_buffer") ||
                             !strcmp(name, "debug_hub_dump_frame_buffer")
                       ? (void *)vdec_hub_none
                       : NULL;
        if (!to)
            continue;
        const uintptr_t slot = (uintptr_t)base + rel[i].r_offset;
        if (mprotect((void *)(slot & ~(uintptr_t)4095), 4096, PROT_READ | PROT_WRITE))
            continue;
        *(void **)slot = to;
        ++*(int *)count;
    }
    return 0;
}

static void *vdec_sym(void *lib, const char *name) {
    void *p = dlsym(lib, name);
    if (!p)
        vdec_die(name + 9 /* without "duss_hal_" */, 0);
    return p;
}
/* Free memory in KB, 0: not known. */
static unsigned vdec_mem_free(void) {
    char line[128];
    unsigned kb = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && !kb && fgets(line, sizeof line, f))
        (void)sscanf(line, "MemAvailable: %u", &kb);
    if (f)
        fclose(f);
    return kb;
}
static void vdec_bring_up(void) {
    /* Only for the log, no limit: with the menu's rights about 100 MB are available. This decoder takes 6 MB of
     * them, the software one 28 (goggles, 2026-12-26); its frames come from DJI's own video memory outside of it. */
    const unsigned kb = vdec_mem_free();
    void *hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL), *vc = dlopen("libduml_vcodec.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hal || !vc)
        vdec_die("library", !hal);
    int hub = 0;
    dl_iterate_phdr(vdec_hub_out, &hub);
    vd.hal_init = vdec_sym(hal, "duss_hal_initialize");
    vd.dev_open = vdec_sym(hal, "duss_hal_device_open");
    vd.dev_start = vdec_sym(hal, "duss_hal_device_start");
    vd.mem_alloc = vdec_sym(hal, "duss_hal_mem_alloc");
    vd.mem_map = vdec_sym(hal, "duss_hal_mem_map");
    vd.mem_get_fd = vdec_sym(hal, "duss_hal_mem_get_fd");
    vd.mem_sync = vdec_sym(hal, "duss_hal_mem_sync");
    vd.decstrm = vdec_sym(vc, "duss_hal_vdec_decstrm");
    vdec_dev devs[3] = {
        {"/dev/vdec0", vdec_sym(vc, "duss_hal_attach_vdec"), vdec_sym(vc, "duss_hal_detach_vdec"), NULL},
        {"/dev/ion0", vdec_sym(hal, "duss_hal_attach_ion_mem"), vdec_sym(hal, "duss_hal_detach_ion_mem"), NULL},
        {NULL, NULL, NULL, NULL}};
    VDEC_TRY("initialize", vd.hal_init(devs)); /* 0 even if a device did not attach: opening it fails then */
    uint32_t zero = 0;
    VDEC_TRY("ion open", vd.dev_open("/dev/ion0", &zero, &vd.ion));
    VDEC_TRY("ion start", vd.dev_start(vd.ion, &zero));
    for (unsigned i = 0; i < VDEC_STRMS; i++) {
        VDEC_TRY("stream memory", vd.mem_alloc(vd.ion, &vd.strm_mem[i], VDEC_STRM_BYTES, 0x80, 0, 0));
        VDEC_TRY("stream map", vd.mem_map(vd.strm_mem[i], &vd.strm_va[i]));
        VDEC_TRY("descriptor", !(vd.strm[i] = calloc(1, VDEC_STRM_DESC)));
        VDEC_PTR(vd.strm[i], 0x20) = vd.strm_mem[i];
        VDEC_U32(vd.strm[i], 0x30) = VDEC_W;
        VDEC_U32(vd.strm[i], 0x34) = VDEC_H;
    }
    for (unsigned i = 0; i < VDEC_FRAMES; i++) {
        /* Cached: the renderer reads all of it, and reading display memory is several times slower. */
        VDEC_TRY("frame memory", vd.mem_alloc(vd.ion, &vd.frame_mem[i], VDEC_FRAME_BYTES, 0x80, 0, VDEC_MEM_CACHED));
        VDEC_TRY("frame map", vd.mem_map(vd.frame_mem[i], &vd.frame_va[i]));
        /* Nothing of the cleared memory may still be on its way out of the cache when the decoder writes. */
        VDEC_TRY("frame sync", vd.mem_sync(vd.frame_mem[i], VDEC_SYNC_FOR_DEVICE));
        void *d = vd.frame[i] = calloc(1, VDEC_FRAME_DESC);
        VDEC_TRY("descriptor", !d);
        VDEC_PTR(d, 0x20) = vd.frame_mem[i];
        VDEC_U32(d, 0x28) = 2; /* NV12 */
        VDEC_U32(d, 0x38) = VDEC_W;
        VDEC_U32(d, 0x3c) = VDEC_H;
        VDEC_U32(d, 0x40) = VDEC_STRIDE;
        VDEC_U32(d, 0x4c) = VDEC_H;
        VDEC_U32(d, 0x5c) = VDEC_STRIDE;
        VDEC_U32(d, 0x60) = VDEC_H * VDEC_STRIDE;
        VDEC_U32(d, 0x68) = VDEC_H / 2;
        VDEC_U32(d, 0xb0) = 2;
    }
    vdec_open_cfg open_cfg = {.codec = 0, .one = 1, .strm_empty = vdec_strm_empty, .frame_start = vdec_frame_start,
                              .frame_full = vdec_frame_full, .error = vdec_error, .user = {&vd, &vd, &vd, &vd}};
    VDEC_TRY("vdec open", vd.dev_open("/dev/vdec0", &open_cfg, &vd.dev));
    vd.pool = (vdec_pool){vd.frame, vd.strm, VDEC_FRAMES, VDEC_STRMS};
    vdec_start_cfg start_cfg = {.pool = &vd.pool, .stride_align = 256, .no_reorder = 1};
    VDEC_TRY("vdec start", vd.dev_start(vd.dev, &start_cfg));
    for (unsigned i = 0; i < VDEC_FRAMES; i++)
        VDEC_TRY("first frames", vd.decstrm(vd.dev, (void *[2]){vd.frame[i], NULL}));
    fprintf(stderr, "vdec: open, %u frames, %u MB free before, debug hub calls replaced: %d\n", VDEC_FRAMES, kb >> 10, hub);
}
/* 'R' and the frames' file descriptors. */
static void vdec_tell_ready(void) {
    vdec_msg m = {.kind = 'R', .n = VDEC_FRAMES};
    int fds[VDEC_FRAMES];
    for (unsigned i = 0; i < VDEC_FRAMES; i++)
        VDEC_TRY("frame fd", vd.mem_get_fd(vd.frame_mem[i], &fds[i]));
    union {
        struct cmsghdr align;
        char room[CMSG_SPACE(sizeof fds)];
    } c = {0};
    struct iovec v = {&m, sizeof m};
    struct msghdr h = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = c.room, .msg_controllen = sizeof c.room};
    struct cmsghdr *part = CMSG_FIRSTHDR(&h);
    part->cmsg_level = SOL_SOCKET;
    part->cmsg_type = SCM_RIGHTS;
    part->cmsg_len = CMSG_LEN(sizeof fds);
    memcpy(CMSG_DATA(part), fds, sizeof fds);
    if (sendmsg(vd.fd, &h, MSG_NOSIGNAL) != (ssize_t)sizeof m)
        vdec_die("hand over", errno);
}
/* A stream buffer the decoder is done with, -1 if it holds all of them for too long. */
static int vdec_free_strm(void) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += VDEC_ANSWER_US * 1000l;
    if (until.tv_nsec >= 1000000000l)
        until.tv_sec++, until.tv_nsec -= 1000000000l;
    int found = -1;
    pthread_mutex_lock(&vd.lock);
    for (int late = 0;;) {
        for (unsigned i = 0; i < VDEC_STRMS && found < 0; i++)
            if (!vd.busy[i])
                vd.busy[found = (int)i] = 1;
        if (found >= 0 || late)
            break;
        late = pthread_cond_timedwait(&vd.freed, &vd.lock, &until);
    }
    pthread_mutex_unlock(&vd.lock);
    return found;
}
/* n3_analog_disp --vdec <fd>. Ends when the renderer closes the socket or dies. */
static int vdec_main(int fd) {
    memset(&vd, 0, sizeof vd);
    vd.fd = fd;
    vd.stamp_at = -1;
    pthread_mutex_init(&vd.lock, NULL);
    pthread_mutex_init(&vd.out, NULL);
    pthread_cond_init(&vd.freed, NULL);
#ifndef N3_VDEC_TEST /* there it is a thread */
    prctl(PR_SET_NAME, "n3_vdec", 0, 0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
    for (int i = 3; i < 1024; i++)
        if (i != fd)
            close(i);
    /* posix_spawn inherits class and cores of the thread that opened the clip */
    struct sched_param normal = {0};
    (void)sched_setscheduler(0, SCHED_OTHER, &normal);
    (void)setpriority(PRIO_PROCESS, 0, -5);
    cpu_set_t cores;
    CPU_ZERO(&cores);
    for (int i = 1; i <= 3; i++)
        CPU_SET(i, &cores);
    (void)sched_setaffinity(0, sizeof cores, &cores);
#endif
    vdec_bring_up();
    vdec_tell_ready();
    for (vdec_msg m; vdec_io(fd, &m, sizeof m, 0, 0) > 0;) {
        if (m.kind == 'B' && m.n >= 0 && m.n < (int)VDEC_FRAMES) {
            VDEC_TRY("frame back", vd.decstrm(vd.dev, (void *[2]){vd.frame[m.n], NULL}));
        } else if (m.kind == 'A' && m.n > 0 && m.n <= (int)VDEC_STRM_BYTES) {
            const int i = vdec_free_strm();
            if (i < 0)
                vdec_die("no stream buffer", 0);
            if (vdec_io(fd, vd.strm_va[i], (size_t)m.n, 0, 0) <= 0)
                break;
            VDEC_U32(vd.strm[i], 0x40) = (uint32_t)m.n;
            VDEC_U64(vd.strm[i], 0x1c0) = m.stamp;
            VDEC_TRY("decode", vd.decstrm(vd.dev, (void *[2]){NULL, vd.strm[i]}));
        } else {
            vdec_die("message", (int)m.kind);
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- the renderer's side */

typedef struct {
    const uint8_t *y, *uv;
    unsigned y_stride, uv_stride;
    int frame; /* for vdec_give_back */
} vdec_picture;
static struct {
    int wanted; /* 0: the bench file no_hw_replay was there at the start */
    int fd;     /* -1 without a decoder, as at the start: vdec_init */
    pid_t pid;
    pid_t old; /* its process was told to end and is not collected yet */
    uint64_t old_since;
    int old_killed;
    void *map[VDEC_FRAMES];
    int lent[VDEC_FRAMES];     /* frames with a picture that the decoder has not got back */
    unsigned no[VDEC_AHEAD], n; /* numbers of the pictures inside, oldest first */
    int stamps;                /* 1: the stamps come back with the pictures, -1: they do not */
    uint64_t since;            /* last picture sent or received */
    unsigned errors;
    char why[48]; /* why the clip does not play in hardware */
} vdec = {.fd = -1};

/* Collects the last process. 1: none is left. Called while the clip service is idle, or by it. */
static int vdec_reap(void) {
    if (!vdec.old)
        return 1;
    const pid_t got = waitpid(vdec.old, NULL, WNOHANG);
    if (got == vdec.old || (got < 0 && errno == ECHILD)) {
        vdec.old = 0;
        return 1;
    }
    if (!vdec.old_killed && vdec_now() - vdec.old_since > VDEC_GONE_US) {
        fprintf(stderr, "vdec: process %d did not end, killed\n", (int)vdec.old);
        kill(vdec.old, SIGKILL);
        vdec.old_killed = 1;
    }
    return 0;
}
/* Never waits. */
static void vdec_stop(void) {
    if (vdec.fd >= 0)
        close(vdec.fd);
    vdec.fd = -1;
    for (unsigned i = 0; i < VDEC_FRAMES; i++) {
        if (vdec.map[i])
            munmap(vdec.map[i], VDEC_FRAME_BYTES);
        vdec.map[i] = NULL;
        vdec.lent[i] = 0;
    }
    if (vdec.pid > 0) {
        vdec.old = vdec.pid;
        vdec.old_since = vdec_now();
        vdec.old_killed = 0;
    }
    vdec.pid = 0;
    vdec.n = 0;
    vdec.stamps = 0;
}
static void vdec_fail(const char *why, int code) {
    vdec.errors++;
    if (code)
        snprintf(vdec.why, sizeof vdec.why, "%s (%d)", why, code);
    else
        snprintf(vdec.why, sizeof vdec.why, "%s", why);
    fprintf(stderr, "vdec: %s: the clip goes on in software\n", vdec.why);
    vdec_stop();
}
/* 'R' with the frames. */
static int vdec_ready(uint64_t until) {
    vdec_msg m = {0};
    int fds[VDEC_FRAMES], n = 0;
    union {
        struct cmsghdr align;
        char room[CMSG_SPACE(sizeof fds)];
    } c = {0};
    struct pollfd pf = {.fd = vdec.fd, .events = POLLIN};
    for (uint64_t now; (now = vdec_now()) < until && poll(&pf, 1, (int)((until - now) / 1000u) + 1) < 1;)
        ;
    struct iovec v = {&m, sizeof m};
    struct msghdr h = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = c.room, .msg_controllen = sizeof c.room};
    const ssize_t got = recvmsg(vdec.fd, &h, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    struct cmsghdr *part = got > 0 ? CMSG_FIRSTHDR(&h) : NULL;
    if (part && part->cmsg_level == SOL_SOCKET && part->cmsg_type == SCM_RIGHTS) {
        n = (int)((part->cmsg_len - CMSG_LEN(0)) / sizeof *fds);
        memcpy(fds, CMSG_DATA(part), (size_t)n * sizeof *fds);
    }
    int mapped = 0;
    for (int i = 0; i < n; i++) {
        void *p = mmap(NULL, VDEC_FRAME_BYTES, PROT_READ, MAP_SHARED, fds[i], 0);
        if (p != MAP_FAILED)
            vdec.map[i] = p, mapped++;
        close(fds[i]);
    }
    if (got == (ssize_t)sizeof m && m.kind == 'R' && mapped == (int)VDEC_FRAMES)
        return 1;
    m.why[sizeof m.why - 1] = 0;
    if (got == (ssize_t)sizeof m && m.kind == 'E')
        vdec_fail(m.why, m.n);
    else
        vdec_fail(got < 0 ? "did not open in time" : !got ? "process ended" : "frames", 0);
    return 0;
}
#ifndef SPAWN_ACTIONS /* n3_log_pipe.h: where the new process writes its log */
#define SPAWN_ACTIONS NULL
#endif
/* Starts the process and waits until it can decode. On the clip service's thread. */
static int vdec_start(void) {
    const uint64_t from = vdec_now();
    while (!vdec_reap() && vdec_now() - from < 2 * VDEC_GONE_US)
        usleep(5000);
    if (vdec.old) {
        vdec_fail("the last one still runs", 0);
        return 0;
    }
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends)) {
        vdec_fail("socket", errno);
        return 0;
    }
    char fd[12];
    snprintf(fd, sizeof fd, "%d", ends[1]);
    char *args[] = {"n3_vdec", "--vdec", fd, NULL};
    extern char **environ;
    (void)fcntl(ends[1], F_SETFD, 0);
    const int rc = posix_spawn(&vdec.pid, "/proc/self/exe", SPAWN_ACTIONS, NULL, args, environ);
    close(ends[1]);
    vdec.fd = ends[0];
    if (rc) {
        vdec.pid = 0;
        vdec_fail("start", rc);
        return 0;
    }
    if (!vdec_ready(from + VDEC_OPEN_US))
        return 0;
    vdec.since = vdec_now();
    fprintf(stderr, "vdec: ready after %u ms\n", (unsigned)((vdec.since - from) / 1000u));
    return 1;
}
/* Picture number no goes in. 0: failed. */
static int vdec_send(uint8_t *p, unsigned n, unsigned no) {
    vdec_msg m = {.kind = 'A', .n = (int)n, .stamp = VDEC_STAMP0 + (uint64_t)no * VDEC_STAMP_STEP};
    const uint64_t until = vdec_now() + VDEC_SEND_US;
    if (n > VDEC_STRM_BYTES || vdec.n == VDEC_AHEAD) {
        vdec_fail("picture too large", (int)n);
        return 0;
    }
    int rc = vdec_io(vdec.fd, &m, sizeof m, 1, until);
    if (rc > 0)
        rc = vdec_io(vdec.fd, p, n, 1, until);
    if (rc < 1) {
        /* What it said before it ended is the better reason. */
        vdec_msg last;
        while (vdec_io(vdec.fd, &last, sizeof last, 0, vdec_now() + 1000u) > 0)
            if (last.kind == 'E') {
                last.why[sizeof last.why - 1] = 0;
                vdec_fail(last.why, last.n);
                return 0;
            }
        vdec_fail(rc ? "process ended" : "takes no data", 0);
        return 0;
    }
    vdec.no[vdec.n++] = no;
    vdec.since = vdec_now();
    return 1;
}
/* For the bench check: who else is using the display or the decoder now, NULL if nobody. */
#ifndef VDEC_RUN_DIR
#define VDEC_RUN_DIR "/data/local/tmp/odji/"
#define VDEC_TCP "/proc/net/tcp"
#endif
static const char *vdec_session(void) {
    const char *who[2][2] = {{VDEC_RUN_DIR "disp.pid", "an analog session"}, {VDEC_RUN_DIR "sdr_daemon.pid", "the analog receiver"}};
    for (int i = 0; i < 2; i++) {
        int pid = 0;
        FILE *f = fopen(who[i][0], "r");
        if (f && fscanf(f, "%d", &pid) != 1)
            pid = 0;
        if (f)
            fclose(f);
        if (pid > 0 && (!kill(pid, 0) || errno != ESRCH))
            return who[i][1];
    }
    /* The PC stream has no pid file. It listens on or holds TCP port 5572 (0x15C4). */
    char line[256];
    FILE *f = fopen(VDEC_TCP, "r");
    const char *pc = NULL;
    while (f && !pc && fgets(line, sizeof line, f)) {
        unsigned port = 0, state = 0;
        if (sscanf(line, " %*d: %*[0-9A-Fa-f]:%x %*[0-9A-Fa-f]:%*x %x", &port, &state) == 2 && port == 0x15c4 &&
            (state == 1 || state == 10)) /* connected, listening */
            pc = "the PC stream";
    }
    if (f)
        fclose(f);
    return pc;
}
static void vdec_give_back(int frame) {
    vdec_msg m = {.kind = 'B', .n = frame};
    vdec.lent[frame] = 0;
    /* If it does not arrive, the next picture sent or awaited fails. */
    (void)vdec_io(vdec.fd, &m, sizeof m, 1, vdec_now() + VDEC_SEND_US);
}
/* The next picture in the order they went in. 1 got it, 0 not yet (after at most wait_ms), -1 failed. */
static int vdec_take(vdec_picture *out, int wait_ms) {
    if (vdec.fd < 0) /* giving a frame back or sending failed before */
        return -1;
    for (;;) {
        struct pollfd pf = {.fd = vdec.fd, .events = POLLIN};
        if (poll(&pf, 1, wait_ms) < 1) {
            if (!vdec.n || vdec_now() - vdec.since < VDEC_ANSWER_US)
                return 0;
            vdec_fail("no answer", 0);
            return -1;
        }
        vdec_msg m;
        if (vdec_io(vdec.fd, &m, sizeof m, 0, vdec_now() + VDEC_SEND_US) < 1) {
            vdec_fail("process ended", 0);
            return -1;
        }
        if (m.kind != 'F' || m.n < 0 || m.n >= (int)VDEC_FRAMES) {
            m.why[sizeof m.why - 1] = 0;
            vdec_fail(m.kind == 'E' ? m.why : "message", m.n);
            return -1;
        }
        if (vdec.lent[m.n] || (!vdec.n && m.at[0])) {
            vdec_fail("a picture twice", 0);
            return -1;
        }
        vdec.lent[m.n] = 1;
        if (!m.at[0]) { /* a frame without a picture */
            vdec_give_back(m.n);
            continue;
        }
        const int right = m.stamp == VDEC_STAMP0 + (uint64_t)vdec.no[0] * VDEC_STAMP_STEP;
        if (!vdec.stamps)
            vdec.stamps = right ? 1 : -1; /* without them only their order counts */
        if (vdec.stamps > 0 && !right) {
            vdec_fail("pictures out of order", 0);
            return -1;
        }
        const uint64_t y_end = (uint64_t)m.at[1] + (uint64_t)m.at[0] * VDEC_H, uv_end = (uint64_t)m.at[3] + (uint64_t)m.at[2] * VDEC_H / 2u;
        if (m.at[0] < VDEC_W || m.at[2] < VDEC_W || y_end > VDEC_FRAME_BYTES || uv_end > VDEC_FRAME_BYTES) {
            vdec_fail("picture layout", 0);
            return -1;
        }
        *out = (vdec_picture){(const uint8_t *)vdec.map[m.n] + m.at[1], (const uint8_t *)vdec.map[m.n] + m.at[3], m.at[0], m.at[2], m.n};
        memmove(vdec.no, vdec.no + 1, --vdec.n * sizeof *vdec.no);
        vdec.since = vdec_now();
        return 1;
    }
}

/* ---- Is the clip one of ours? ---- */
typedef struct {
    const uint8_t *p;
    unsigned bits, at;
} vdec_bits;
static unsigned vdec_u(vdec_bits *b, unsigned n) {
    unsigned v = 0;
    for (; n--; b->at++)
        v = v << 1 | (b->at < b->bits ? b->p[b->at / 8] >> (7 - b->at % 8) & 1u : 0u);
    return v;
}
static unsigned vdec_ue(vdec_bits *b) {
    unsigned zeros = 0;
    while (zeros < 31 && b->at < b->bits && !vdec_u(b, 1))
        zeros++;
    return (1u << zeros) - 1u + vdec_u(b, zeros);
}
/* sps: from its header byte on. NULL if the decoder can take the clip, or the reason why not. Our recorder writes High
 * profile, level 5.2, one reference picture, no reordering (picture order type 2), 1920x1088 cut to 1080. */
static const char *vdec_unfit(const uint8_t *sps, unsigned n) {
    uint8_t raw[255];
    unsigned len = 0;
    for (unsigned i = 1, zeros = 0; i < n && len < sizeof raw; i++) {
        if (zeros >= 2 && sps[i] == 3) { /* emulation prevention */
            zeros = 0;
            continue;
        }
        zeros = sps[i] ? 0 : zeros + 1;
        raw[len++] = sps[i];
    }
    vdec_bits b = {raw, len * 8u, 0};
    const unsigned profile = vdec_u(&b, 8);
    (void)vdec_u(&b, 16); /* constraints, level */
    (void)vdec_ue(&b);
    if (profile != 66 && profile != 77 && profile != 100)
        return "profile";
    if (profile == 100) {
        if (vdec_ue(&b) != 1 || vdec_ue(&b) || vdec_ue(&b)) /* 4:2:0, 8 bits */
            return "colour format";
        (void)vdec_u(&b, 1);
        if (vdec_u(&b, 1))
            return "scaling lists";
    }
    (void)vdec_ue(&b);
    if (vdec_ue(&b) != 2)
        return "picture order";
    const unsigned refs = vdec_ue(&b);
    (void)vdec_u(&b, 1);
    const unsigned w = vdec_ue(&b), h = vdec_ue(&b), frames_only = vdec_u(&b, 1);
    if (b.at >= b.bits)
        return "parameters";
    if (w != 119 || h != 67 || !frames_only)
        return "size";
    return refs > 4 ? "reference pictures" : NULL;
}
/* Level 5.2 allows 16 reference pictures of this size, and a decoder may want room for all of them. Our clips have
 * one and fit level 4.2 (1080p60, 4 pictures), about what the PC stream sends to this decoder. p: Annex B, changed. */
static void vdec_lower_level(uint8_t *p, unsigned n) {
    for (unsigned i = 0; i + 8 <= n; i++) {
        if (p[i] || p[i + 1] || p[i + 2] || p[i + 3] != 1)
            continue;
        const unsigned type = p[i + 4] & 31;
        if (type == 7 && p[i + 7] > 42)
            p[i + 7] = 42;
        if (type == 5 || type == 1)
            return; /* parameter sets come before the picture */
    }
}
#endif
