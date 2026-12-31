# SPDX-License-Identifier: GPL-3.0-or-later
"""20 MHz with one, two or four antennas in the receiver (s2_sdr_daemon_n3.c), and what the menu says about it.

Radio hooks that report ODJI_CAP_MRC4_30M combine antennas there, on 4 chains whatever antenna is set; with older hooks
and with the opt-out file no_bw5_multi one antenna runs. DUAL is two antennas with ODJI_CAP_CHAIN_DROP. The hook refuses a ring rate that it cannot decode (0xe0000006);
bw5_ladder() answers that, and the bandwidth goes back to 10 MHz only through a radio reset that has run.

The receiver's own start, tune, stream-error and recovery code runs here against a model of the radio, the launcher
and the clock. The model counts what must never happen to a running radio."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]
ROOT = REPO / "device" / "analog-sdr"


def _read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")


DAEMON = _read("s2_sdr_daemon_n3.c")


def _between(src: str, start: str, end: str, *, keep_end: bool = True) -> str:
    assert src.count(start) == 1, (src.count(start), start)
    at = src.index(start)
    stop = src.index(end, at + len(start))
    return src[at:stop + (len(end) if keep_end else 0)]


def _func(signature: str) -> str:
    return _between(DAEMON, signature, "\n}\n")


def _gcc() -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    return gcc


def _run(tmp_path: Path, code: str, *flags: str, sources: tuple[Path, ...] = ()) -> str:
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([_gcc(), "-std=gnu11", "-O1", "-Wall", "-Wno-unused", "-Wno-format-truncation", *flags,
                    "-Werror=implicit-function-declaration", "-I", str(ROOT), "-I", str(ROOT / "sdr"),
                    str(src), *map(str, sources), "-o", str(exe), "-lm"], check=True, timeout=120)
    return subprocess.run([str(exe)], cwd=tmp_path, check=True, timeout=120, capture_output=True, text=True).stdout


# ---- the ladder as a table ----

LADDER_NAMES = ["none", "retune", "one antenna", "reset to 10", "ask for the reset to 10", "end"]


def test_ladder_table(tmp_path: Path) -> None:
    """Every (what runs, retunes so far, before the first picture or in flight, UI bound, setups used) -> action."""
    body = _between(DAEMON, "#define BW5_RETUNES 2u", "return guarded ? BW5_ASK_RESET_10 : BW5_RESET_10;\n}\n")
    ants = "\n".join(re.findall(r"^#define ANT_\w+ .*$", DAEMON, re.M))
    out = _run(tmp_path, "#include <stdio.h>\n#include <stdint.h>\ntypedef uint32_t u32; typedef uint64_t u64; typedef int64_t s64;\n"
               + ants + "\n" + body + r'''
int main(void)
{
    const u32 sel[] = { 0u, 1u, 2u, ANT_DUAL, ANT_QUAD };
    for (int a = 0; a < 5; a++) for (u32 t = 0; t < 4; t++) for (int fly = 0; fly < 2; fly++)
    for (int g = 0; g < 2; g++) for (u32 s = 0; s < 5; s++)
        printf("%u %u %d %d %u %d\n", sel[a], t, fly, g, s,
               bw5_ladder(5u, 5u, (s64)0xe0000006u, sel[a], t, fly, g, s, 3u));
    /* anything else is not its business: 10 MHz, another site, the DMA timeout, a sign-extended code still is */
    printf("x %d %d %d %d\n", bw5_ladder(4u, 5u, 0xe0000006, ANT_QUAD, 0, 0, 0, 0, 3), bw5_ladder(5u, 13u, 0xe0000006, 0, 0, 0, 0, 0, 3),
           bw5_ladder(5u, 5u, 0xe0000005, 0, 0, 0, 0, 0, 3), bw5_ladder(5u, 5u, (s64)(int32_t)0xe0000006, 0, 0, 0, 0, 0, 3));
    return 0;
}''').splitlines()
    assert out[-1] == "x 0 0 0 1"
    rows = [tuple(map(int, r.split())) for r in out[:-1]]
    assert len(rows) == 5 * 4 * 2 * 2 * 5
    for sel, tries, fly, guarded, setups, act in rows:
        name = LADDER_NAMES[act]
        if tries < 2:
            want = "retune"                       # never a reset for the first two, whatever runs
        elif sel >= 5 and (fly or setups >= 3):
            want = "one antenna"                  # a picture was there: fewer antennas first, still 20 MHz, no reset
        elif not fly and setups >= 3:
            want = "end"                          # the start limit holds here too
        else:
            want = "ask for the reset to 10" if guarded else "reset to 10"
        assert name == want, (sel, tries, fly, guarded, setups)


# ---- the receiver around it ----

MODEL = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef int16_t s16; typedef uint32_t u32; typedef int32_t s32;
typedef unsigned long long u64; typedef long long s64;
#include "n3_path_align.h"
#define PUBLISH_TUNED_CH() ((void)0)
#define ODJI_DIR "odji"
#define PATH_NO_DCFIT "no_dcfit"
#define PATH_RF_SWITCH "switch"
#define PATH_RF_SWITCH_V "vswitch"
#define PATH_BW5_ACTIVE "odji/bw5_active"
#define PATH_BW5_EXPERIMENTAL "odji/bw5_experimental"
#define PATH_GUARD_ACK "odji/analog-ack"
#define O_RDONLY 0
#define O_WRONLY 1
#define O_CREAT 64
#define O_TRUNC 512
#define SIGCHLD 17
enum { SYS_clone = 1, SYS_execve, SYS_exit_group, SYS_wait4 };
@DEFINES@
struct odji_rsp { u32 magic, cmd, status, len; };

/* ---- one clock for everything ---- */
static u64 t_ms = 9000u;
static u64 now_us(void) { return t_ms * 1000ULL; }

/* ---- what must never happen ---- */
static int live_bw, reset_under_ui, torn_down, added_live, mask_0c, mixed_ran;
/* ---- counters ---- */
static int setups, resets, refusals, ends;

/* ---- the launcher: takes the UI down ui_ms after the receiver asked (0: never), attaches it after 4 s of picture ---- */
static int bound, wants_ui; static u64 ui_ms, ui_down_at, good_since;
static void launcher(int picture)
{
    if (ui_down_at && t_ms >= ui_down_at) { ui_down_at = 0; bound = 0; }
    if (!picture) good_since = 0;
    else if (!good_since) good_since = t_ms;
    else if (wants_ui && !bound && !ends && t_ms - good_since >= 4000u) bound = 1;
}
static void sleep_ms(u32 ms) { while (ms) { const u32 k = ms < 50u ? ms : 50u; t_ms += k; ms -= k; launcher(0); } }

/* ---- files ---- */
static int file_off, conf_bw = 5, bw5_active_file; static char status_file[200];
static int path_exists(const char *p) { return strstr(p, "no_bw5_multi") ? file_off : 0; }
static u32 menu_conf_rf_bw(void) { return (u32)conf_bw; }
static s64 sys_open(const char *p, int f, int m)
{
    (void)f; (void)m;
    if (strstr(p, "disp_stop")) ends++;
    if (strstr(p, "guard_reset") && bound && ui_ms && !ui_down_at) ui_down_at = t_ms + ui_ms;
    if (strstr(p, "bw5_active")) { bw5_active_file = 1; return 9; }
    return -1;
}
static void sys_close(int fd) { (void)fd; }
static s64 sys_unlink(const char *p) { if (strstr(p, "bw5_active")) bw5_active_file = 0; if (strstr(p, "rf-popup")) status_file[0] = 0; return 0; }
static int write_file_atomic(const char *tmp, const char *path, const void *b, size_t n)
{
    if (strcmp(tmp, path) && strstr(path, "rf-popup.txt")) { memcpy(status_file, b, n); status_file[n] = 0; }
    return 0;
}
static int ui_bound(void) { return bound; }
static int starts_with(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }
static int streq(const char *a, const char *b) { return !strcmp(a, b); }
static int verbose; static char said[1 << 16];
static void out_str(const char *s)
{
    if (strlen(said) + strlen(s) < sizeof said - 1) strcat(said, s);
    if (verbose) { static int nl = 1; if (nl) printf("   %8.2f s  ", (double)t_ms / 1000); printf("%s", s); nl = s[strlen(s) - 1] == '\n'; }
}
static void err_str(const char *s) { out_str(s); }
static void log_write(int fd, const char *s, size_t n) { char b[512]; (void)fd; if (n > 500) n = 500; memcpy(b, s, n); b[n] = 0; out_str(b); }

/* ---- the radio ---- */
static u32 caps, new_caps;            /* what the hook of the next setup reports */
static int hook_alive, setup_rc;      /* setup_rc != 0: the setup script fails */
static int scanned, tunes, tunes_before_scan;
static int lost_pings, no_reset;      /* pings of the receiver that get no answer; setups that found the hook alive */
static const char *action_run = "";   /* what run_rf_switch() started */
static u32 bw_word, run_bw, chains;   /* run_bw, chains: what L1C runs since its first tune; 0 = not tuned yet */
static u32 hold, cur_nf, req4r, meas_word, boot_mode[4];
static u32 tab[4][7], res[4][9];
/* refusals to give: of the first requests on several antennas, on one, and whether for ever (-1) */
static int refuse_multi, refuse_one, dead_l1c, dead_wide, die;   /* dead_wide: L1C stops in every tune at 20 MHz */
                                        /* die: L1C stops in the tune after the next refusal (2: armed) */
static void set_chain(u32 i, u32 m)
{
    static const s32 t[4] = { 10, 240, 20, -4 };       /* as mode 3, these taps move to mode 2 */
    tab[i][0] = 0x5a000000u | ((m & 0xffu) << 16);
    tab[i][1] = pa_pack(t[0], t[1]);
    tab[i][2] = pa_pack(t[2], t[3]);
    res[i][0] = 0xa5000000u | (m & 0xffu);
    for (u32 k = 0u; k < 4u; k++) res[i][1u + k] = (u32)t[k];
    res[i][8] = (m & 0x100u) ? 0u : 1u;                /* 0x100: a result that cannot be moved */
}
static u32 mode(u32 i) { return (tab[i][0] >> 16) & 0xffu; }
static void radio_boot(void)
{
    if (bound) reset_under_ui++;
    resets++; dead_l1c = 0; hook_alive = 1; bw_word = 4u; run_bw = chains = 0u; hold = 0x7320e040u; cur_nf = 0u; req4r = 0u;
    caps = new_caps;
    for (u32 i = 0u; i < 4u; i++) set_chain(i, boot_mode[i]);
}
static u32 *pa_word(u32 a)
{
    for (u32 i = 0u; i < 4u; i++) {
        if (a >= PA_TABLE(i) && a < PA_TABLE(i) + 7u * 4u) return &tab[i][(a - PA_TABLE(i)) / 4u];
        if (a >= PA_RESULT(i) && a < PA_RESULT(i) + 9u * 4u) return &res[i][(a - PA_RESULT(i)) / 4u];
    }
    return NULL;
}
static u32 reg(u32 a)
{
    const u32 *p = pa_word(a);
    if (p) return *p;
    switch (a) {
    case 0x712070a0u: return dead_l1c ? 0x04280000u : (u32)(2u * t_ms) << 16;
    case 0x712070a4u: return dead_l1c ? 0x0428u : (u32)(2u * t_ms - 3u) & 0xffffu;
    case 0x71238dacu: return 4u | (cur_nf << 16);
    case 0x73029db0u: return hold;
    case 0x7124fff4u: return req4r;
    case 0x6118001cu: return meas_word;
    }
    return 0u;
}
static int s2_cmd(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                  struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    (void)a2; (void)a3; (void)tmo;
    u32 *w = (u32 *)payload;
    t_ms += 1u;
    rsp->status = 0u; rsp->len = 0u;
    if (fd < 0 || !hook_alive) return -1;
    switch (cmd) {
    case CMD_PING: w[0] = (u32)t_ms; rsp->len = 32u; break;
    case CMD_R32:
        for (u32 i = 0u; i < a1 && i * 4u < max_len; i++) w[i] = reg(a0 + 4u * i);
        rsp->len = 4u * a1; break;
    case CMD_W32: {
        u32 *p = pa_word(a0);
        if (p) *p = a1;
        if (a0 == 0x73029db0u) hold = a1;
        w[0] = a1; rsp->len = 4u; break;
    }
    case CMD_SET_BW:
        if (run_bw && a0 != run_bw) live_bw++;
        bw_word = a0; w[0] = a0 << 16; rsp->len = 4u; break;
    case CMD_SCAN_CH:                 /* tunes with the request word as it is, and writes none */
        if (!scanned) { scanned = 1; tunes_before_scan = tunes; }
        /* fallthrough */
    case CMD_TUNE_5G: {
        if (cmd == CMD_TUNE_5G) tunes++;
        const u32 q4 = cmd == CMD_SCAN_CH ? (req4r ? 4u : 2u)
                     : (a1 & ODJI_TUNE_QUAD4R) && (bw_word == 4u || (caps & ODJI_CAP_MRC4_30M)) ? 4u : 2u;
        if (die == 2) { die = 0; dead_l1c = 1; }
        if (dead_wide && bw_word == 5u) dead_l1c = 1;
        if (dead_l1c) { t_ms += 500u; w[0] = cur_nf; w[1] = 0u; rsp->len = 8u; break; }
        req4r = q4 == 4u ? (bw_word == 5u ? 2u : 1u) : 0u;
        if (a0 == cur_nf) { w[0] = cur_nf; w[1] = 0u; rsp->len = 8u; break; }
        if (chains == 4u && q4 == 2u) torn_down++;
        if (chains == 2u && q4 == 4u && bw_word == 5u) added_live++;
        if (run_bw && bw_word != run_bw) live_bw++;
        run_bw = bw_word; chains = q4;
        t_ms += bw_word == 5u ? 860u : 380u; cur_nf = a0; w[0] = a0; w[1] = 40u;
        rsp->len = 8u; break;
    }
    }
    return 0;
}
static int probe_hook_live(int *fdp);
static u64 setup_ms = 18700u;         /* 15.3 s of script (live) and the wait for DJI's schedule */
static s64 sc6(int nr, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f)
{
    (void)a; (void)c; (void)d; (void)e; (void)f;
    if (nr == SYS_clone) return 77;
    if (nr == SYS_wait4) {
        /* s2_rf_switch.sh cmd_setup: "setup" leaves a hook that answers it alone and returns 0 */
        if (hook_alive && !strcmp(action_run, "setup")) { no_reset++; t_ms += 900u; *(int *)(uintptr_t)b = 0; return 77; }
        setups++; t_ms += setup_ms;
        if (!setup_rc) radio_boot();
        *(int *)(uintptr_t)b = setup_rc << 8;
        return 77;
    }
    return -1;
}
static void close_sparrow2_bulk10(int fd) { (void)fd; }
static void mset(void *p, int v, size_t n) { memset(p, v, n); }
static u32 mhz_to_nf(u32 mhz) { return mhz == 5806u ? 0x0a3cu : 0u; }
static const char *BAND_NAMES[] = { "A", "B", "E", "F", "R" };
static void write_analog_status(int l, s32 d, u32 f, u32 s) { (void)l; (void)d; (void)f; (void)s; }
static int scan(int fd)
{
    struct odji_rsp rsp; u32 res[8];
    for (u32 nf = 0x0a00u; nf < 0x0a05u; nf++) s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof res, 2500);
    return 0;
}
static int quick_scan_raceband(int fd, u32 *b, u32 *c, u32 *f) { (void)b; (void)c; (void)f; return scan(fd); }
static void pipe_drain(void) {} static void bb_pause_worker(void) {} static void bb_signal_epoch(int r) { (void)r; }
static void reapply_rf_gain(int fd) { (void)fd; }
static u32 g_dcfit, g_nf_override, g_ant_probe_rem, g_psd_peak[4], g_auto_ant_idx, g_cp_ready = 1u, g_bb_tx_diag;
static u32 g_pipe_frames, g_bb_active, g_stream_err_site;
static s64 g_stream_err_rc;
static s32 g_finetune_nf;
static u64 g_probe_gap_us;
static int g_usb_2k_framing, g_spec_disabled, g_dual_fallback, g_dual_crashed, g_rf_gain_mode, g_video_mode;
static int g_rf_gain_idx = 12, g_cv_inited;
static volatile u32 g_pa_prearm;
static u32 g_rf_bw = 4u;
static int g_no_ant_iq, g_iq_dc = 1;  /* no file no_ant_iq; the CPU has FP16 */
@CODE@

static int probe_hook_live(int *fdp)
{
    t_ms += 5u;
    if (lost_pings) { lost_pings--; *fdp = -1; g_rf_hooked = 0; return 0; }
    if (!hook_alive) { *fdp = -1; return 0; }
    g_hook_caps = caps; g_rf_hooked = 1; *fdp = 3; return 1;
}
static int cur_mode, fd = -1, worker_ok = 1;
static int resumed;   /* c_main: --resume */
static u32 cur_freq = 5806u, cur_band = 4u, cur_ch = 5u, cur_ant = ANT_QUAD;
static u64 t_start;
static struct odji_rsp rsp;
@STATE@
static int had_freq = 1;              /* the launcher always sends a frequency */
static void set_mode_analog(void)
{
    @SET_MODE@
}

/* The hook's answer to one stream request: 0 = pictures. */
static int radio_streams(u32 asel)
{
    t_ms += 8u;
    if (dead_l1c) { g_stream_err_site = 5u; g_stream_err_rc = 0xe0000005u; return -1; }
    if (bw_word != 5u) { meas_word = 206489u; return 0; }          /* 10 MHz has its own tests */
    if (asel == 4u) mask_0c++;
    int refuse = 0;
    if (asel == 0x0fu) {
        u32 lo = 9u, hi = 0u;
        for (u32 i = chains == 4u ? 0u : 2u; i < 4u; i++) { const u32 m = mode(i); if (m < lo) lo = m; if (m > hi) hi = m; }
        if (lo != hi) refuse = 1;                                  /* the 16-byte ring */
        if (!(caps & ODJI_CAP_MRC4_30M)) refuse = 1;
        if (refuse_multi) { refuse = 1; if (refuse_multi > 0) refuse_multi--; }
    } else if (refuse_one) { refuse = 1; if (refuse_one > 0) refuse_one--; }
    meas_word = refuse ? 825951u : 412978u;
    if (!refuse) return 0;
    if (die) die = 2;
    refusals++; g_stream_err_site = 5u; g_stream_err_rc = 0xe0000006u;
    return -1;
}

static u32 shown_ant; static int shown_bw; static u64 last_picture_ms, longest_gap;
static void step(void)
{
    if (cur_mode == 1 && fd >= 0) {
        u32 asel;
        int is_probe = 0;
        @ROUTE@
        }
        @CHAIN@
        const u64 t0 = t_ms;
        if (!radio_streams(asel)) {
            t_ms = t0 + 70u;
            g_pipe_frames += 4u;
            shown_ant = asel; shown_bw = (int)run_bw;
            if (last_picture_ms && t_ms - last_picture_ms > longest_gap) longest_gap = t_ms - last_picture_ms;
            last_picture_ms = t_ms;
            @GOOD@
            @SHOWN@
            launcher(1);
        } else {
            launcher(0);
            @ERROR@
        }
    }
    @RECOVER@
    } else sleep_ms(50);
}
static void run_s(double s) { for (u64 end = t_ms + (u64)(s * 1000); t_ms < end && !ends; ) step(); }   /* disp_stop: the launcher ends it */
/* what a new channel does to the antenna state */
static void other_channel(u32 nf)
{
    g_dual_fallback = g_dual_crashed; g_ant_probe_rem = (ant_in_use(cur_ant) == 0u) ? 1u : 0u;
    if (fd >= 0 && n3_tune_and_clock(fd, nf) != -1) last_tuned_nf = nf;
}
static void bad_things(void)
{
    printf(" live_bw=%d under_ui=%d torn=%d added=%d mask0c=%d", live_bw, reset_under_ui, torn_down, added_live, mask_0c);
}
'''


def _receiver() -> str:
    defines = "\n".join(re.findall(r"^#define (?:CMD_(?:PING|R32|W32|TUNE_5G|SET_BW|SCAN_CH)|ODJI_TUNE_\w+|ODJI_CAP_\w+|ANT_\w+)\b.*$",
                                   DAEMON, re.M))
    helpers = _between(DAEMON, "static char *buf_str(char *p, const char *s)", "static u32 parse_hex(const char *s)", keep_end=False)
    pick = _between(DAEMON, "static u32 g_hook_caps;", "/* Called once per fresh Analog entry", keep_end=False) + _func("static void pick_startup_bw(void)")
    tune = (_between(DAEMON, "static int g_start_trace;", "\n") + _func("static void start_trace(int fd, const char *step)")
            + _func("static void trace_tune(int fd, u32 want, int trc, const u32 *tres)")
            + _func("static int l1c_c001_queue_frozen(int fd)\n{")
            + _between(DAEMON, "static const u32 k_phy_arg1_ms[]", "/* Release/re-apply the N3", keep_end=False)
            + _func("static void n3_set_slot_hold(int fd, int hold)") + _func("static int n3_tune_and_clock(int fd, u32 nf)"))
    ants = (_between(DAEMON, "static int bw5_multi_on(void)\n{", "static void bw5_log(u32 sel_ant", keep_end=False)
            + _func("static void bw5_log(u32 sel_ant") + _func("static u32 pa_prearm_on(u32 ant)")
            + _func("static const char *ant_chain_name(u32 idx)"))
    run = _between(DAEMON, "#define PATH_GUARD_RESET ", "static int probe_hook_live(", keep_end=False)
    started = "    g_guard_reset_us = 0ULL;\n    const char *script = PATH_RF_SWITCH;\n"
    assert run.count(started) == 1
    run = run.replace(started, "    action_run = action;\n" + started)
    code = (helpers + pick + tune + ants + run + "static int probe_hook_live(int *fdp);\n"
            + _func("static int ensure_analog_rf(int *fdp)"))
    state = _between(DAEMON, "    u32 last_tuned_nf = 0u;", "    shm_share_start();", keep_end=False)
    state = re.sub(r"^ +(load_analog_conf|PUBLISH_TUNED_CH|write_analog_status|g_pipe_t_start).*\n", "", state, flags=re.M)
    state = re.sub(r"^    (u32|s32|int|u64) ", r"static \1 ", state, flags=re.M)
    set_mode = _between(DAEMON, "int was_analog = (cur_mode == 1);",
                        '} else if (starts_with(line, "set-mode digital"))', keep_end=False)
    route = _between(DAEMON, "            bw5_path_check(fd, cur_ant);", "            } else if (sel_ant == 0u && g_ant_probe_rem > 0u &&",
                     keep_end=False) + "            } else { asel = g_auto_ant_idx & 3u;"
    chain = _between(DAEMON, "            const u32 chain_id = ", "if (drop) asel = 0x0fu;\n")
    good = _between(DAEMON, "                    dead_streak = 0u;\n                    site5_reclock = 0;\n                    quad_rate_tries = 0u;",
                    "u64 usb_dt_ms", keep_end=False)
    shown = _between(DAEMON, "frames  = g_pipe_frames;", "hsync   = g_pipe_hsync;", keep_end=False).replace("cur_dbm = g_pipe_dbm;", "")
    error = _between(DAEMON, "                    int site5 = (g_stream_err_site == 5u && (u32)g_stream_err_rc == 0xe0000005u);",
                     "            } else if (s2_cmd(fd, CMD_IQ_FIELD_FM, probe_bytes", keep_end=False)
    error = error[:error.rindex("}")]      # the brace of the stream request's own else
    recover = _between(DAEMON, "} else if (cur_mode == 1 && fd < 0) {", "            sleep_ms(50);\n")[2:]
    assert code.count("static int g_iq_dc_ok;") == 1
    code = code.replace("static int g_iq_dc_ok;", "static int g_iq_dc_ok = 1;")      # c_main: cpu_has_fp16()
    code = MODEL.replace("@CODE@", code).replace("@DEFINES@", defines)
    for key, text in (("@STATE@", state), ("@SET_MODE@", set_mode), ("@ROUTE@", route), ("@CHAIN@", chain), ("@GOOD@", good),
                      ("@SHOWN@", shown), ("@ERROR@", error), ("@RECOVER@", recover)):
        code = code.replace(key, text)
    return code


SESSION = r"""
/* 0 none refused; the first request (1) or two (2) on several antennas; all on several (3); all (4); the first on one
 * antenna (5); L1C stops in the retune after the first refusal (6); ANT3's path mode cannot be moved (7); L1C stops in
 * every tune at 20 MHz (8) */
static void policy(int pol)
{
    refuse_multi = pol == 1 || pol == 6 ? 1 : pol == 2 ? 2 : pol == 3 || pol == 4 ? -1 : 0;
    refuse_one = pol == 4 ? -1 : pol == 5 || pol == 6 ? 1 : 0;
    die = pol == 6;
    dead_wide = pol == 8;
}
/* One session: Analog starts, runs 60 s, changes the channel once, runs 120 s. */
int main(int argc, char **argv)
{
    if (argc < 7) return 2;
    const int hook = atoi(argv[1]), off = atoi(argv[2]), guard = atoi(argv[4]), when = atoi(argv[5]), pol = atoi(argv[6]);
    verbose = argc > 7;
    cur_ant = (u32)atoi(argv[3]); g_ant_set = cur_ant;
    new_caps = hook == 2 ? 0x3ffu : hook ? 0x1ffu : 0xffu;
    file_off = off;
    wants_ui = guard > 0; ui_ms = guard == 1 ? 16500u : 0u;        /* the slowest handoff the launcher can take */
    for (u32 i = 0u; i < 4u; i++) boot_mode[i] = 2u + (i & 1u);    /* mixed, as in 23 of 23 logged radio boots */
    if (pol == 7) boot_mode[3] = 0x103u;                           /* ... and ANT3 cannot be moved */
    if (when == 0) policy(pol);
    const u64 t0 = t_ms;
    set_mode_analog();
    while (!g_pipe_frames && !ends && t_ms - t0 < 400000u) step();
    const double first = (double)(t_ms - t0) / 1000;
    run_s(60);
    const u32 ant1 = shown_ant; const int bw1 = shown_bw; const u32 ch1 = chains;
    longest_gap = 0;
    if (when == 1) policy(pol);
    const u64 t1 = t_ms;
    if (cur_mode == 1) other_channel(0x0a14u);
    run_s(120);
    const u32 f = g_pipe_frames;
    const double ended = ends ? (double)(t_ms - t1) / 1000 : 0;
    if (cur_mode == 1 && !ends) run_s(2);
    printf("first=%.1f bw1=%d ant1=%x ch1=%u gap=%.1f bw=%d ant=%x chains=%u alive=%d ends=%d ended=%.1f resets=%d refusals=%d "
           "drop=%d refused=%d active=%d note=%s", first, bw1, ant1, ch1, (double)longest_gap / 1000, shown_bw, shown_ant, chains,
           g_pipe_frames > f, ends, ended, resets, refusals, g_bw5_drop, g_bw5_refused, bw5_active_file, bw_note());
    bad_things();
    puts("");
    return 0;
}"""


ANT = {"auto": 0, "ant3": 2, "dual": 5, "quad": 6}
POLICIES = {"none refused": 0, "first of several": 1, "first two of several": 2, "all of several": 3, "all": 4,
            "first of one": 5, "L1C stops in the retune": 6, "ANT3 cannot be aligned": 7}
GUARD = {"no UI": 0, "UI goes in 16.5 s": 1, "UI never goes": 2}


@pytest.fixture(scope="module")
def session(tmp_path_factory: pytest.TempPathFactory):
    """Runs one session of the receiver against the model: a process each, because the receiver's state is static."""
    tmp = tmp_path_factory.mktemp("bw20")
    src, exe = tmp / "t.c", tmp / "t.exe"
    src.write_text(_receiver() + SESSION, encoding="utf-8")
    subprocess.run([_gcc(), "-std=gnu11", "-O1", "-Wall", "-Wno-unused", "-Wno-format-truncation",
                    "-Werror=implicit-function-declaration", "-I", str(ROOT), "-I", str(ROOT / "sdr"),
                    str(src), "-o", str(exe)], check=True, timeout=120)

    def one(*case: int) -> dict[str, str]:
        out = subprocess.run([str(exe), *map(str, case)], check=True, timeout=60, capture_output=True, text=True).stdout
        return dict(kv.split("=", 1) for kv in out.split())
    return one


def test_every_session_ends_with_a_picture_and_never_harms_the_radio(session) -> None:
    """All settings, hooks, guard states and refusals, at the start and on a later channel."""
    from concurrent.futures import ThreadPoolExecutor
    from itertools import product
    cases = list(product((0, 1, 2), (0, 1), ANT.values(), GUARD.values(), (0, 1), POLICIES.values()))
    with ThreadPoolExecutor(8) as pool:
        results = list(pool.map(lambda c: session(*c), cases))
    slowest_start = slowest_gap = slowest_guarded = slowest_end = 0.0
    for (hook, off, ant, guard, when, pol), r in zip(cases, results):
        where = (hook, off, ant, guard, when, pol, r)
        # never: another bandwidth on a running radio, a reset under the UI, 4 chains back to 2, 2 up to 4 at 20 MHz,
        # or the two-antenna mask that the hook has no 20 MHz ring for
        assert [r[k] for k in ("live_bw", "under_ui", "torn", "added", "mask0c")] == ["0"] * 5, where
        assert int(r["refusals"]) <= 6, where
        four = hook and not off                         # 4 chains, whatever antenna is set
        several = four and (ant >= 5 or hook == 2)      # mask 0x0f: ... and with ODJI_CAP_CHAIN_DROP for every setting
        gives_up = pol in (4, 6) or (pol == 3 and several and when == 0)      # no picture yet: all antennas at 10 MHz
        if guard == 2 and when == 1 and gives_up:
            # The UI never lets go: no reset, still 20 MHz, and the session ends (stock O4 comes back).
            assert r["ends"] == "1" and r["resets"] == "1" and r["bw"] == "5" and r["drop"] == "1" and r["active"] == "1", where
            slowest_end = max(slowest_end, float(r["ended"]))
            continue
        assert r["ends"] == "0" and r["alive"] == "1", where
        slowest_start = max(slowest_start, float(r["first"]))
        if when == 1:
            if guard:
                slowest_guarded = max(slowest_guarded, float(r["gap"]))
            else:
                slowest_gap = max(slowest_gap, float(r["gap"]))
        if gives_up:
            assert (r["bw"], r["resets"], r["refused"], r["active"], r["note"]) == ("4", "2", "1", "0", "refused"), where
            want10 = "f" if hook == 2 else {5: "4", 6: "f"}.get(ant)
            assert want10 is None or r["ant"] == want10, where          # the setting runs again at 10 MHz
            continue
        assert (r["bw"], r["resets"], r["refused"], r["active"]) == ("5", "1", "0", "1"), where
        assert r["chains"] == ("4" if four else "2"), where
        if several and pol not in (3, 7):
            assert r["ant"] == "f" and r["note"] == ("four_antennas" if ant == 5 and hook == 1 else "ok"), where
        elif ant >= 5:
            assert r["ant"] in "01" and r["note"] == ("ant_refused" if several else "one_antenna"), where
        else:
            assert r["ant"] in ("0", "1") and r["note"] == "ok", where
    # the bounds the pilot sees: 26.3 s more than a good start (19.7 s) before the first picture, in flight 28.1 s,
    # 44.6 s with the slowest handoff of the UI, and the end after 30 s of waiting for it
    assert slowest_start < 47 and slowest_gap < 29 and slowest_guarded < 46 and slowest_end < 41, (
        slowest_start, slowest_gap, slowest_guarded, slowest_end)


# ---- which chains must have the same path mode ----

def test_only_the_chains_that_run_are_aligned(tmp_path: Path) -> None:
    """The table holds path modes of RX0 and RX1 with two chains too, so they must not decide (or be written) there."""
    out = _run(tmp_path, _receiver() + r'''
static void one(u32 chains4, u32 ant, u32 bw, u32 m0, u32 m1, u32 m2, u32 m3)
{
    const u32 m[4] = { m0, m1, m2, m3 };
    hook_alive = 1; caps = g_hook_caps = 0x1ffu; g_rf_hooked = 1; run_bw = chains = 0u; bw_word = 4u; cur_nf = 0u; req4r = 0u;
    for (u32 i = 0u; i < 4u; i++) set_chain(i, m[i]);
    g_rf_bw = bw; g_bw5_multi = chains4 < 2u; g_ant_set = cur_ant = ant; g_radio_new = chains4 != 0u; g_tune_quad4r = 0u; g_dual_fallback = 0;
    n3_tune_and_clock(3, 0x0a3cu);
    bw5_path_check(3, cur_ant);
    if (bw == 4u && ant_in_use(cur_ant) == ANT_QUAD) quad_path_mode_check(3);
    printf("%u%u%u%u>%u ", mode(0), mode(1), mode(2), mode(3), ant_in_use(cur_ant));
}
int main(void)
{
    one(0, ANT_QUAD, 5, 2, 3, 2, 3); one(0, ANT_DUAL, 5, 2, 3, 3, 3); one(0, ANT_QUAD, 5, 0x103, 2, 2, 3);
    one(0, ANT_DUAL, 5, 2, 2, 2, 0x103); one(0, ANT_DUAL, 5, 4, 4, 2, 3); puts("");
    one(1, ANT_QUAD, 5, 2, 3, 2, 3); one(1, ANT_QUAD, 5, 0x103, 2, 2, 2); one(1, ANT_DUAL, 5, 2, 3, 2, 3); puts("");
    one(2, ANT_QUAD, 5, 2, 3, 2, 3); one(2, ANT_QUAD, 4, 2, 3, 2, 3); one(1, ANT_QUAD, 4, 0x103, 2, 2, 2); puts("");
    return 0;
}''').replace("\r", "")
    assert out == (
        # a radio that runs two chains: ANT3 is moved, RX0/RX1 are left alone, also where RX0 could not be moved;
        # only ANT3 that cannot be moved sends it to one antenna
        "2322>5 2333>5 3222>5 2223>0 4422>5 \n"
        # a new radio runs four and needs them all; DUAL is four antennas with a hook that leaves none out
        + "2222>6 3222>0 2222>6 \n"
        # no_bw5_multi: no path mode is written at 20 MHz. 10 MHz as before: QUAD aligns all four, or runs as DUAL
        + "2323>0 2222>6 3222>5 \n")


# ---- the stream request ----

def _request() -> str:
    code = _between(DAEMON, "            bw5_path_check(fd, cur_ant);",
                    "            const u32 req_bytes = (fm_flags & FM_FLG_IQ_OUT) ? (epoch_bytes << 1) : epoch_bytes;")
    return re.sub(r"#ifdef N3_FAST_GAIN_BENCH.*?#endif\n", "", code, flags=re.S)


def _request_program(main: str) -> str:
    defs = re.findall(r"^#define (?:FM_\w+|IQ_DC_ACTIVE\(\))(?!\w).*$", DAEMON, re.M)
    return (_receiver() + "\n".join(re.sub(r"/\*.*", "", d) for d in defs) + r'''
static u32 g_last_pk_iq, g_bw5_v2, g_bigreq, g_fm_on_a55;
static int g_locked_ntsc, g_gapfill;
#include "n3_lscma_ctrl.h"
static struct n3_lscma_ctrl g_lscma;
static u32 ran;                /* index for ant_chain_name(), as analog.status gets it (ant_active=) */
static int dcfit_on(void) { return 0; }
''' + _func("static int bw5_v2_on(void)") + r'''
static void request(void)
{
    int is_probe = 0;
    u32 asel;
''' + _request() + r'''
    ran = chain_id;
    printf("%u:%x:%x:%u%s ", sel_ant, asel, fm_flags & (FM_FLG_IQ_OUT | FM_FLG_A55_DC | 2u), req_bytes, cur_vmode ? "f" : "");
}
''' + main)


def test_stream_requests(tmp_path: Path) -> None:
    """setting -> what runs : mask : I/Q (0x20000), A55 DC (0x40000) and 2:1 (2) flags : bytes, for 10 and 20 MHz."""
    out = _run(tmp_path, _request_program(r'''
int main(void)
{
    static const u32 set[] = { 0u, 2u, ANT_DUAL, ANT_QUAD };
    fd = 3; hook_alive = 1; caps = 0x1ffu; for (u32 i = 0u; i < 4u; i++) set_chain(i, 2u);
    for (u32 bw = 4u; bw < 6u; bw++) for (u32 multi = 0u; multi < 2u; multi++) for (int fast = 0; fast < 2; fast++) {
        g_rf_bw = bw; g_bw5_multi = multi; g_video_mode = fast; g_hook_caps = 0x1ffu; g_iq_dc = 1;
        for (int i = 0; i < 4; i++) {
            g_ant_set = cur_ant = set[i]; g_radio_new = 1; g_tune_quad4r = 0u;
            g_tune_quad4r = quad4r_wanted(); g_radio_new = 0; g_quad_pa_checked = 1;
            request();
        }
        puts("");
    }
    return 0;
}''')).replace("\r", "").splitlines()
    ten = "0:0:0:1261568 2:1:0:1261568 5:4:0:1261568 6:f:60000:2523136 "
    ten_fast = "0:0:2:622592f 2:1:2:622592f 5:4:2:622592f 5:4:2:622592f "
    one = "0:0:20000:2523136 2:1:20000:2523136 0:0:20000:2523136 0:0:20000:2523136 "
    # the DC tracker of 10 MHz QUAD runs at 20 MHz too, on one antenna as on several
    four = "0:0:60000:2523136 2:1:60000:2523136 6:f:60000:2523136 6:f:60000:2523136 "
    assert out[:4] == [ten, ten_fast] * 2                 # 10 MHz: the file changes nothing, fast mode is 2:1
    # 20 MHz: never the 2:1 decimator, which the hook refuses there, and never mask 0x0c
    assert out[4:8] == [one, one, four, four]
    assert len(out) == 8


def test_black_and_white_at_20_mhz_is_the_full_picture_without_colour(tmp_path: Path) -> None:
    config = _between(DAEMON, "c.mode       = ", "\n", keep_end=False)
    assert "vmode == 1u || __atomic_load_n(&g_bb_mono" in config and "CVBS_MODE_MONO : CVBS_MODE_COLOR" in config
    assert "__atomic_store_n(&g_bb_mono, (u32)(g_rf_bw == 5u && g_video_mode == 1)" in DAEMON
    cvbs = ROOT / "sdr" / "cvbs"
    out = _run(tmp_path, r'''
#define main cvbs_main
#include "cvbs/test_cvbs.c"
#undef main
typedef struct { int fields, colour, late; double sd; long n; } seen_t;
static void field(const cvbs_t *d, int idx, void *ctx)
{
    seen_t *s = ctx; int rows, par;
    if (s->late && idx == 14) { cvbs_cfg_t c = d->cfg; c.mode = CVBS_MODE_MONO; cvbs_config((cvbs_t *)d, &c); }
    if (idx < 25) return;                         /* the noise reduction lets the last colour fade over 10 fields */
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, &par);
    for (int y = 20; y < rows - 20; y += 3) for (int b = 0; b < 8; b++) {
        double m = 0, q = 0;
        for (int x = b * 80 + 24; x < b * 80 + 56; x++) { m += f[y * YR + x]; q += (double)f[y * YR + x] * f[y * YR + x]; }
        s->sd += q / 32 - m / 32 * (m / 32); s->n++;
    }
    for (int y = 0; y < rows; y++) for (int x = CVBS_W; x < YR; x++) if (abs(f[y * YR + x] - 128) > 2) s->colour = 1;
    s->fields++;
}
int main(void)
{
    bars = BARS_LOW;
    for (int pal = 0; pal < 2; pal++) {
        double sd[3];
        for (int m = 0; m < 3; m++) {
            const gen_t g = { std_of(pal), 15.36e6, 12, 0.6, 0, 0 };
            seen_t s = { .late = m == 2 };
            tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, m == 1 ? CVBS_MODE_MONO : CVBS_MODE_COLOR);
            g_tune.ext_magic = CVBS_CFG_EXT_MAGIC; g_tune.mono_comb = 1;
            run_t r = run(&g, (long)(0.75 * g.fs), field, &s);
            sd[m] = sqrt(s.sd / s.n);
            printf("%d%d%d ", s.fields > 10, s.colour, r.conc > 0.001);
        }
        printf("%d\n", sd[1] < 0.9 * sd[0] && fabs(sd[2] - sd[1]) < 0.3);
    }
    return 0;
}''', "-w", sources=tuple(cvbs / f"{n}.c" for n in ("cvbs", "cvbs_sync", "cvbs_line", "cvbs_field", "cvbs_yuv")))
    # fields seen, colour, concealed rows: in colour, in black and white, switched while it runs; then: less noise
    assert out.replace("\r", "") == "110 100 100 1\n" * 2


# ---- when the bandwidth is picked ----

def test_goggles_that_cannot_run_20_mhz_get_a_picture_at_10(session) -> None:
    """L1C stops in every tune at 20 MHz, which is the default: the third setup runs at 10 with the same antennas."""
    for hook in (1, 2):
        for ant, chains in ((ANT["quad"], "f"), (ANT["dual"], None), (ANT["auto"], None)):
            r = session(hook, 0, ant, 0, 0, 8)
            assert (r["bw"], r["resets"], r["ends"], r["alive"], r["note"], r["active"]) == ("4", "3", "0", "1", "refused", "0"), r
            assert chains is None or r["ant"] == chains, r
            assert [r[k] for k in ("live_bw", "under_ui", "torn", "added", "mask0c")] == ["0"] * 5 and float(r["first"]) < 75, r
            # in flight: no end of the session, 20 MHz twice more, then 10
            r = session(hook, 0, ant, 0, 1, 8)
            assert (r["bw"], r["ends"], r["alive"], r["note"]) == ("4", "0", "1", "refused"), r


def test_a_failed_first_setup_still_brings_20_mhz(tmp_path: Path) -> None:
    """The start's setup fails, so the hook's capabilities are not known: the pick waits for the setup that works."""
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    new_caps = 0x1ffu; cur_ant = ANT_QUAD; g_ant_set = cur_ant; setup_rc = 1;
    for (u32 i = 0u; i < 4u; i++) boot_mode[i] = 2u;
    set_mode_analog();
    printf("bw=%u due=%d note=%s setups=%d | ", g_rf_bw, g_bw_pick_due, bw_note(), setups);
    setup_rc = 0;
    run_s(40);
    printf("bw=%d ant=%x due=%d file=%d setups=%d live=%d | ", shown_bw, shown_ant, g_bw_pick_due, bw5_active_file, setups, live_bw);
    /* the radio runs at 20 MHz now: another pick (the menu, a second start command) must not touch it */
    conf_bw = 4; g_bw_next = 4u;
    pick_startup_bw();
    run_s(5); other_channel(0x0a14u); run_s(5);
    printf("bw=%u live=%d next=%u\n", g_rf_bw, live_bw, g_bw_next);
    return 0;
}''').replace("\r", "")
    assert out == "bw=4 due=1 note=ok setups=1 | bw=5 ant=f due=0 file=1 setups=2 live=0 | bw=5 live=0 next=4\n"
    search = _between(DAEMON, '} else if (starts_with(line, "search ")) {', "run_live_scan(", keep_end=False)
    assert (search.index("ensure_analog_rf(&fd) == 0") < search.index("if (cur_mode != 1 || g_bw_pick_due) pick_startup_bw();"))
    assert DAEMON.count("pick_startup_bw();") == 4          # start, start again with a radio, search, recovery


def test_a_changed_antenna_at_20_mhz_probes_for_the_better_one(tmp_path: Path) -> None:
    handler = _between(DAEMON, '} else if (starts_with(line, "set-antenna ")) {', '} else if (starts_with(line, "set-gain ")) {',
                       keep_end=False)[len("} else "):]
    out = _run(tmp_path, _receiver() + _func("static u32 parse_hex(const char *s)") + _func("static s32 parse_dec(const char *s)") + r'''
static int pipe_pending;
static void command(const char *line)
{
    int pipe_pending_reset = 0;
    ''' + handler + r'''}
    pipe_pending = pipe_pending_reset;
}
int main(void)
{
    static const char *const to[] = { "set-antenna dual", "set-antenna quad", "set-antenna ant3", "set-antenna auto" };
    fd = 3; hook_alive = 1; caps = g_hook_caps = 0x1ffu; cur_mode = 1; last_tuned_nf = 0x0a3cu;
    for (u32 multi = 0u; multi < 2u; multi++) {
        g_rf_bw = 5u; g_bw5_multi = multi; cur_ant = g_ant_set = 1u; g_radio_new = 0; g_tune_quad4r = multi;
        for (int i = 0; i < 4; i++) { g_ant_probe_rem = 0u; command(to[i]); printf("%u:%u ", ant_in_use(cur_ant), g_ant_probe_rem); }
    }
    printf("tunes=%d added=%d torn=%d\n", run_bw != 0u, added_live, torn_down);
    return 0;
}''').replace("\r", "")
    assert out == "0:1 0:1 2:0 0:1 6:0 6:0 2:0 0:1 tunes=0 added=0 torn=0\n"


def test_an_old_reset_request_does_not_end_a_later_session(tmp_path: Path) -> None:
    """The radio came back on its own while the UI was still up. Minutes later it stops for good: the launcher gets its
    full time again. The old stamp made the second request end Analog at once."""
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    new_caps = 0x1ffu; conf_bw = 4; cur_ant = ANT_DUAL; g_ant_set = cur_ant; wants_ui = 1;     /* it never lets go */
    for (u32 i = 0u; i < 4u; i++) boot_mode[i] = 2u;
    set_mode_analog(); run_s(20);
    printf("bound=%d ", bound);
    g_guard_reset_us = now_us();                 /* asked, and then the radio streams again */
    run_s(60);
    const u64 t0 = t_ms;
    dead_l1c = 1;
    run_s(200);
    printf("ends=%d waited=%d resets=%d under=%d\n", ends, t_ms - t0 >= 30000u, resets, reset_under_ui);
    return 0;
}''').replace("\r", "")
    assert out == "bound=1 ends=1 waited=1 resets=1 under=0\n"


# ---- what the status and the menu say ----

def test_status_fits_and_the_menu_reads_it_back(tmp_path: Path) -> None:
    writer = _func("static void write_analog_status_now(")
    size = int(re.search(r"char buf\[(\d+)\]", writer).group(1))
    statics = _between(DAEMON, "static volatile u32 g_st_dec_us = 0u", "static void write_analog_status_now(", keep_end=False)
    helpers = _between(DAEMON, "static char *buf_str(char *p, const char *s)", "static u32 parse_hex(const char *s)", keep_end=False)
    out = _run(tmp_path, r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef int32_t s32; typedef unsigned long long u64; typedef long long s64;
#include "usb_async.h"
static struct usb_async_config g_usb_async_cfg = { 1u, 65536u, 32u };
static struct usb_async_stats g_usb_async_stats = { ~0ULL, ~0ULL, ~0u, ~0u, ~0ULL, ~0u, 0 };
static int g_usb_async_off;
#define PATH_ANALOG_TMP "a"
#define PATH_ANALOG_ST "b"
#define ANALG3N_VERSION "10.10.10-longer"
''' + helpers + _func("static const char *ant_chain_name(u32 idx)") + r'''
static u32 g_rf_bw = 5u, g_rt_drops = ~0u, g_usb_halt_clears = ~0u, g_bb_band = 4u, g_bb_ch = 8u, g_live_fps = ~0u;
static int g_rf_hooked = 1;
static char g_scan_mask_hex[24] = "ffffffffffffffffffffff";
static volatile u32 g_st_on_time;
static int temp_ok = 1;
static int read_soc_temp_c(s32 *c) { if (temp_ok) *c = -20; return temp_ok; }
static const char *note = "ok";
static size_t longest; static char status[2048];
static int write_file_atomic(const char *t, const char *p, const void *b, size_t n)
{ (void)t; (void)p; if (n > longest) longest = n; memcpy(status, b, n); status[n] = 0; return 0; }
''' + statics + "static const char *bw_note(void) { return note; }\n" + writer + r'''
#include "n3_menu.h"
#include "n3_hud.h"
int main(void)
{
    static const char *const notes[] = { "ok", "refused", "no_hook", "bench_guarded", "one_antenna", "ant_refused", "two_antennas", "four_antennas" };
    char back[16]; int wide = 7, good = 0;
    write_analog_status_now(0, 0, 0, 0);
    printf("%d ", !strstr(status, "ant_active="));       /* nothing has run yet: no antenna is named */
    g_st_run = 5u;
    write_analog_status_now(0, 0, 0, 0);
    printf("%d ", strstr(status, "ant_active=DUAL2+3\n") != NULL);          /* and before the first statistics it is */
    g_st_dec_us = g_st_conc_pct = g_st_fp16 = g_st_dual_fb = g_st_on_time = g_st_freezes = g_st_freeze_max = ~0u;
    g_st_carrier_khz = -2147483647 - 1; g_st_valid = 1u;
    for (int i = 0; i < 8; i++) for (u32 bw = 4u; bw < 6u; bw++) {
        note = notes[i]; g_rf_bw = bw;
        write_analog_status_now(1, -2147483647 - 1, ~0u, ~0u);
        good += status_bw(status, &wide, back) && wide == (bw == 5u) && !strcmp(back, notes[i]);
    }
    g_rf_hooked = 0; wide = 7;
    write_analog_status_now(1, 0, 0, 0);
    printf("%d %d %zu ", good, status_bw(status, &wide, back), longest);     /* stock radio: no bandwidth */
    long drops = -1;
    g_rt_drops = 12345u;
    write_analog_status_now(1, 0, 0, 0);
    printf("%d\n", status_int(status, "rt_drops=", &drops) && drops == 12345);  /* for the renderer's give-up rule */
    printf("%d%d ", strstr(status, "temp_valid=1\ntemp_c=-20\n") != NULL, strstr(status, "\nusb_async=1\n") != NULL);
    temp_ok = 0; g_usb_async_off = 1;                    /* no invented temperature; the reader that failed says so */
    write_analog_status_now(1, 0, 0, 0);
    printf("%d%d", strstr(status, "temp_valid=0\ntemp_c=unknown\n") != NULL, strstr(status, "\nusb_async=0\n") != NULL);
    g_usb_async_cfg.enabled = 0u;
    write_analog_status_now(1, 0, 0, 0);
    printf("%d\n", !strstr(status, "usb_async") && !strstr(status, "usb_chunk"));
    return 0;
}''').split()
    assert out[:4] == ["1", "1", "16", "0"]
    assert int(out[4]) + 32 < size, (out[4], size)
    assert out[6:] == ["11", "111"]
    assert out[5] == "1" and 'status_int(text, "rt_drops=", &r.rt_drops)' in _read("n3_analog_disp.c")
    # every word of bw_note() is known to the menu
    notes = set(re.findall(r'"([a-z_]+)"', _func("static const char *bw_note(void)\n{"))) | set(
        re.findall(r'g_bw_note = "([a-z_]+)"', DAEMON)) | {"no_hook", "bench_guarded"}
    menu = _between(_read("n3_menu.h"), "menu_rf_note(const char *", "\n}\n")
    assert notes == {"ok", "refused", "no_hook", "bench_guarded", "one_antenna", "ant_refused", "two_antennas", "four_antennas"}
    assert all(f'"{n}"' in menu for n in notes - {"ok", "bench_guarded"})


@pytest.mark.parametrize("lingers", [False, True])
def test_stopping_the_receiver_forgets_that_it_ran_at_20_mhz(tmp_path: Path, lingers: bool) -> None:
    """The renderer of an older receiver reads bw5_active: a file left behind would show 20 MHz at the next start."""
    from test_wave4_lifecycle import _STUBS, _func as shell_func, _run_sh
    launcher = _read("n3_analog_launcher.sh")
    res = _run_sh(_STUBS + f"""
RUN_DIR=.
DISP_PID=./disp.pid
restore_cpu_dvfs() {{ :; }}
disp_kill() {{ :; }}
kill() {{ :; }}
pkill() {{ :; }}
pgrep() {{ return 1; }}
disp_running() {{ [ {int(lingers)} = 1 ]; }}
daemon_running() {{ [ {int(lingers)} = 1 ]; }}
: > ./bw5_active
""" + shell_func(launcher, "stop_daemons") + "stop_daemons\n[ ! -e ./bw5_active ]\n", tmp_path)
    assert res.returncode == 0, res.stderr.decode()


# ---- rare orders of events ----

NEW_RADIO = '''
static void new_radio(u32 ant, int multi)
{
    new_caps = 0x1ffu; file_off = !multi; cur_ant = g_ant_set = ant;
    for (u32 i = 0u; i < 4u; i++) boot_mode[i] = 2u;
}
'''


def _command(start: str, end: str) -> str:
    return _between(DAEMON, start, end, keep_end=False)[len("} else "):] + "}"


def _set_antenna() -> str:
    return (_func("static u32 parse_hex(const char *s)") + _func("static s32 parse_dec(const char *s)")
            + "static void command(const char *line)\n{\n    int pipe_pending_reset = 0;\n"
            + _command('} else if (starts_with(line, "set-antenna ")) {', '} else if (starts_with(line, "set-gain ")) {')
            + "\n    else " + _command('} else if (starts_with(line, "set-bw ")) {', '} else if (starts_with(line, "bbdump ")) {')
            + "\n    (void)pipe_pending_reset;\n}\n")


def test_dual_picked_in_the_menu_keeps_the_chains_of_the_start(tmp_path: Path) -> None:
    """Every start begins with ANT_DEFAULT on 4 chains, and they stay. DUAL is then two antennas with a hook that can leave
    chains out, four with an older one, and it says so."""
    assert "u32 cur_ant  = ANT_DEFAULT;" in DAEMON and re.search(r"^#define ANT_DEFAULT\s+ANT_QUAD\b", DAEMON, re.M)
    for caps, multi, want in (("0x3ffu", 1, "4 f ok"), ("0x1ffu", 1, "4 f four_antennas"), ("0x3ffu", 0, "2 0 one_antenna")):
        out = _run(tmp_path, _receiver() + NEW_RADIO + _set_antenna() + rf'''
int main(void)
{{
    new_radio(ANT_DEFAULT, {multi}); new_caps = {caps};
    set_mode_analog(); run_s(20);
    command("set-antenna dual"); run_s(5); other_channel(0x0a14u); run_s(5);
    printf("%u %x %s", chains, shown_ant, bw_note());
    bad_things();
    return 0;
}}''')
        assert out == want + " live_bw=0 under_ui=0 torn=0 added=0 mask0c=0"
    help_line = _between(_read("n3_ui_draw.h"), 'if (strstr(v, "4 now")) return "', '"', keep_end=False)
    assert help_line.endswith("At 20 MHz all 4 antennas run")


@pytest.mark.parametrize("bw", [5, 4])
def test_a_setup_that_finds_the_hook_alive_is_no_new_radio(tmp_path: Path, bw: int) -> None:
    """One ping gets lost and the script's own ping is answered: "setup" returns 0 without a reset. At 20 MHz that must
    not end in 10 MHz, or in 4 chains instead of 2, on the running radio. 10 MHz keeps the short way."""
    out = _run(tmp_path, _receiver() + NEW_RADIO + rf'''
int main(void)
{{
    conf_bw = {bw};
    new_radio(ANT_QUAD, 0);
    set_mode_analog(); run_s(20);
    /* 20 MHz has to end with the next reset; the link closes and the next ping gets no answer */
    g_bw5_drop = {bw} == 5; fd = -1; lost_pings = 1;
    printf("%d ", ensure_analog_rf(&fd));
    n3_tune_and_clock(fd, 0x0a14u); run_s(5);
    printf("bw=%d resets=%d kept=%d", shown_bw, resets, no_reset); bad_things();
    /* two chains, then four are wanted and a ping gets lost */
    hook_alive = 0; g_bw5_refused = 0; g_bw_next = {bw}u; cur_mode = 0; new_radio(ANT_DUAL, 0); fd = -1;
    set_mode_analog(); run_s(20); file_off = 0; g_bw5_multi = 1u;
    if ({bw} == 5) printf(" | %u", chains); else printf(" |");
    cur_ant = g_ant_set = ANT_QUAD; fd = -1; lost_pings = 1;
    printf(" %d ", ensure_analog_rf(&fd));
    n3_tune_and_clock(fd, 0x0a14u); run_s(5);
    printf("bw=%d chains=%u kept=%d", shown_bw, chains, no_reset); bad_things();
    return 0;
}}''')
    fine = " live_bw=0 under_ui=0 torn=0 added=0 mask0c=0"
    if bw == 5:
        assert out == "0 bw=4 resets=2 kept=0" + fine + " | 2 0 bw=5 chains=4 kept=0" + fine
    else:
        assert out == "0 bw=4 resets=1 kept=1" + fine + " | 0 bw=4 chains=4 kept=2" + fine


def test_a_scan_before_the_first_tune_does_not_choose_the_chains(tmp_path: Path) -> None:
    """The scan's tunes write no request for 4 chains. If they came first, the tune after the scan would take a radio
    that runs at 20 MHz from 2 to 4 chains. So 20 MHz tunes first; 10 MHz searches as it always did."""
    search = _between(DAEMON, "/* A search can be the way into Analog: it needs the bandwidth of a start. */",
                      "/* Flush stale stick presses queued during scan", keep_end=False)
    after = _between(DAEMON, "g_finetune_nf = 0;\n                                u32 nf = mhz_to_nf(cur_freq);",
                     "n3_tune_and_clock(fd, nf);") + "}"
    out = _run(tmp_path, _receiver() + NEW_RADIO + r'''
static int g_gain_v2;
static void apply_rf_gain_idx_ex(int fd, int i, int q) { (void)fd; (void)i; (void)q; }
static void run_live_scan(int fd, int all, u32 *b, u32 *c, s32 *d)
{
    struct odji_rsp r; u32 rb; (void)all; (void)b; (void)c; (void)d;
    s2_cmd(fd, CMD_SET_BW, g_rf_bw, 0, 0, 0, &r, &rb, 4u, 3000); scan(fd);
}
static void search(const char *line)
{
    s32 cur_dbm = 0;
    if (ensure_analog_rf(&fd) == 0) {
        ''' + search + after + r'''
        cur_mode = 1; last_tuned_nf = nf;
    }
}
static void show(const char *what)
{
    run_s(5);
    printf("%s bw=%d chains=%u first=%d", what, shown_bw, chains, tunes_before_scan); bad_things(); puts("");
    scanned = tunes = 0; fd = -1; hook_alive = 0; cur_mode = 0; g_bw_next = 0u; live_bw = added_live = 0;
}
int main(void)
{
    /* the setup of the start fails, and the next command is a search */
    new_radio(ANT_QUAD, 1); setup_rc = 1; set_mode_analog(); setup_rc = 0; search("search common"); show("search");
    /* a start without a frequency looks for a signal first */
    had_freq = 0; set_mode_analog(); show("start");
    conf_bw = 4; search("search all"); show("10MHz"); set_mode_analog(); show("10MHz start");
    return 0;
}''').replace("\r", "").splitlines()
    fine = " live_bw=0 under_ui=0 torn=0 added=0 mask0c=0"
    assert out == ["search bw=5 chains=4 first=1" + fine, "start bw=5 chains=4 first=1" + fine,
                   "10MHz bw=4 chains=4 first=0" + fine, "10MHz start bw=4 chains=4 first=0" + fine]


def test_the_bandwidth_waits_for_a_reset_that_worked(tmp_path: Path) -> None:
    """Every request is refused and the reset script fails once. 10 MHz comes with the reset that worked. Picking 20 MHz
    again in the menu then lets the next start try it again; without that it stays at 10 MHz."""
    out = _run(tmp_path, _receiver() + NEW_RADIO + _set_antenna() + r'''
int main(void)
{
    new_radio(ANT_QUAD, 1);
    set_mode_analog(); run_s(20);
    refuse_multi = refuse_one = -1; setup_rc = 1;
    while (setups < 2) step();
    printf("bw=%u drop=%d refused=%d | ", g_rf_bw, g_bw5_drop, g_bw5_refused);
    setup_rc = 0; run_s(60);
    printf("bw=%u drop=%d refused=%d live=%d | ", g_rf_bw, g_bw5_drop, g_bw5_refused, live_bw);
    refuse_multi = refuse_one = 0;
    for (int again = 0; again < 2; again++) {
        if (again) command("set-bw 5");
        fd = -1; hook_alive = 0; cur_mode = 0; g_radio_new = 1;
        set_mode_analog(); run_s(20);
        printf("bw=%d %s ", shown_bw, bw_note());
    }
    printf("live=%d\n", live_bw);
    return 0;
}''').replace("\r", "")
    assert out == "bw=5 drop=1 refused=0 | bw=4 drop=0 refused=1 live=0 | bw=4 refused bw=5 ok live=0\n"


def test_a_radio_left_with_four_chains_is_recognised(tmp_path: Path) -> None:
    """The request word is 1 after a 4-chain tune at 10 MHz, 2 after one at 20 MHz. A daemon that starts on such a radio
    keeps the 4 chains, whatever antenna is set: 4 to 2 stops L1C."""
    out = _run(tmp_path, _receiver() + NEW_RADIO + r'''
int main(void)
{
    hook_alive = 1;
    for (int cap = 1; cap >= 0; cap--) for (u32 w = 0u; w < 5u; w++) {
        caps = g_hook_caps = cap ? 0x1ffu : 0xffu; req4r = w; printf("%d", radio_runs_4r(3));
    }
    new_radio(ANT_DUAL, 0); radio_boot(); g_hook_caps = caps; g_rf_hooked = 1;
    req4r = 2u; chains = 4u; run_bw = bw_word = 5u; cur_nf = 0x0a14u; g_rf_bw = 5u; g_bw5_multi = 1u; g_radio_new = 1;
    n3_tune_and_clock(3, 0x0a3cu);
    printf(" chains=%u torn=%d\n", chains, torn_down);
    return 0;
}''').replace("\r", "")
    assert out == "0111000000 chains=4 torn=0\n"


def test_a_good_epoch_withdraws_the_end_of_20_mhz(tmp_path: Path) -> None:
    """20 MHz waits for a reset under a UI that stays, and then it streams again. A reset for another reason, minutes
    later, brings 20 MHz back."""
    out = _run(tmp_path, _receiver() + NEW_RADIO + r'''
int main(void)
{
    new_radio(ANT_QUAD, 1);
    set_mode_analog(); run_s(20);
    g_bw5_drop = 1; run_s(5);
    printf("drop=%d ", g_bw5_drop);
    dead_l1c = 1; run_s(60);
    printf("resets=%d bw=%d refused=%d live=%d\n", resets, shown_bw, g_bw5_refused, live_bw);
    return 0;
}''').replace("\r", "")
    assert out == "drop=0 resets=2 bw=5 refused=0 live=0\n"


def test_refusals_between_good_pictures_do_not_retune_for_ever(tmp_path: Path) -> None:
    """A refusal every 3 s with pictures between them: the ladder still goes on. Refusals 15 s apart are each the first."""
    out = _run(tmp_path, _receiver() + NEW_RADIO + r'''
int main(void)
{
    new_radio(ANT_QUAD, 1);
    set_mode_analog(); run_s(20);
    for (int i = 0; i < 6; i++) { refuse_multi = 1; run_s(15); }
    printf("%d of 6, one antenna: %d | ", refusals, g_dual_fallback);
    refusals = 0;
    for (int i = 0; i < 6 && !g_dual_fallback; i++) { refuse_multi = 1; run_s(3); }
    printf("after %d, one antenna: %d\n", refusals, g_dual_fallback);
    return 0;
}''').replace("\r", "")
    assert out == "6 of 6, one antenna: 0 | after 3, one antenna: 1\n"


def test_one_antenna_gets_its_own_retunes_and_a_new_setting_ends_it(tmp_path: Path) -> None:
    """Three refusals on several antennas, then one or two on one antenna: two more retunes are due, so it stays at
    20 MHz without a reset. Once nothing is refused any more, another antenna setting brings several antennas back."""
    for caps, note in (("0x3ffu", "ok"), ("0x1ffu", "four_antennas")):
        for refused in (1, 2):
            out = _run(tmp_path, _receiver() + NEW_RADIO + _set_antenna() + rf'''
int main(void)
{{
    new_radio(ANT_QUAD, 1); new_caps = {caps};
    set_mode_analog(); run_s(20);
    refuse_multi = 3; refuse_one = {refused}; run_s(30);
    printf("bw=%d resets=%d ant=%x %s | ", shown_bw, resets, shown_ant, bw_note());
    command("set-antenna dual"); run_s(5);
    printf("bw=%d resets=%d ant=%x %s", shown_bw, resets, shown_ant, bw_note()); bad_things();
    return 0;
}}''')
            assert out == (f"bw=5 resets=1 ant=0 ant_refused | bw=5 resets=1 ant=f {note}"
                           " live_bw=0 under_ui=0 torn=0 added=0 mask0c=0"), (caps, refused)


def test_the_status_names_the_antennas_that_run(tmp_path: Path) -> None:
    out = _run(tmp_path, _request_program(r'''
int main(void)
{
    static const u32 set[] = { 0u, 2u, ANT_DUAL, ANT_QUAD };
    fd = 3; hook_alive = 1; caps = 0x1ffu; for (u32 i = 0u; i < 4u; i++) set_chain(i, 2u);
    puts("");
    for (u32 bw = 4u; bw < 6u; bw++) for (u32 multi = 0u; multi < 3u; multi++) for (int i = 0; i < 4; i++) {
        g_rf_bw = bw; g_bw5_multi = multi != 0u; g_hook_caps = multi == 2u ? 0x3ffu : 0x1ffu; g_ant_set = cur_ant = set[i]; g_radio_new = 1; g_tune_quad4r = 0u;
        g_tune_quad4r = quad4r_wanted(); g_radio_new = 0; g_quad_pa_checked = 1;
        request();
        printf("\n=%s\n", ant_chain_name(ran));
    }
    return 0;
}''')).replace("\r", "").splitlines()
    names = [ln[1:] for ln in out if ln.startswith("=")]
    one, other, dual, quad = names[:4]
    assert len({one, other, dual, quad}) == 4 and "DUAL" in dual and "QUAD" in quad
    assert names[:12] == [one, other, dual, quad] * 3
    assert names[12:] == [one, other, one, one, one, other, quad, quad, one, other, dual, quad]
