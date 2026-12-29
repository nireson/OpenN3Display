# SPDX-License-Identifier: GPL-3.0-or-later
"""In-band receive gain (ODJI_CAP_GAIN_V2): the daemon's two ways of setting a gain, and the hook's side."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
HOOK = (ROOT / "s2_ap_hook.c").read_text(encoding="utf-8")


def _function(src: str, name: str) -> str:
    """Source of the static function `name`, from its return type to the closing brace."""
    m = re.search(rf"^static [^\n;]*\b{name}\([^;{{]*\)\s*\{{", src, re.M)
    assert m, name
    if src[m.end():].split("\n", 1)[0].rstrip().endswith("}"):
        return src[m.start():src.index("\n", m.end())]
    return src[m.start():src.index("\n}\n", m.end()) + 3]


def _run(tmp_path: Path, code: str) -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-Wall", "-Wno-unused-function", "-Werror=implicit-function-declaration",
                    "-I", ROOT, "-I", ROOT / "sdr", src, "-o", exe], check=True, timeout=90)
    return subprocess.run([exe], check=True, timeout=30, capture_output=True, text=True).stdout


def test_daemon_falls_back_to_the_gain_command(tmp_path: Path) -> None:
    funcs = "\n".join(_function(DAEMON, f) for f in ("req_eq", "gain_word", "apply_rf_gain_idx_ex"))
    out = _run(tmp_path, r"""
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include "n3_gain_map.h"
typedef uint32_t u32; typedef int32_t s32; typedef uint64_t u64;
struct odji_req { u32 magic, cmd, a0, a1, a2, a3; };
struct odji_rsp { u32 magic, cmd, status, len; };
#define CMD_SET_RX_GAIN 16u
#define FM_FLG_LSCMA_SHIFT 24u
static int g_gain_v2, g_rfic_gain_unsupported;
static s32 g_rf_gain_idx;
static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
static char *buf_u64(char *p, u64 v) { return p + sprintf(p, "%llu", (unsigned long long)v); }
static char *buf_hex16(char *p, u32 v) { return p + sprintf(p, "%04x", v); }
static void log_write(int fd, const char *b, size_t n) { (void)fd; (void)b; (void)n; }
static u32 cmds, last_a0;
static int s2_cmd(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3, struct odji_rsp *r, void *out, u32 len, u32 tmo)
{
    (void)fd; (void)a1; (void)a2; (void)a3; (void)r; (void)len; (void)tmo;
    if (cmd != CMD_SET_RX_GAIN) return -1;
    cmds++; last_a0 = a0;
    ((u32 *)out)[2] = 1u;
    return 0;
}
""" + funcs + r"""
int main(void)
{
    for (g_gain_v2 = 0; g_gain_v2 < 2; g_gain_v2++) {
        g_rf_gain_idx = 12; cmds = 0;
        const u32 w12 = gain_word();
        struct odji_req queued = { 1, 2, 3, 4, w12, 6 }, want = queued;
        apply_rf_gain_idx_ex(3, 12, 0);                 /* unchanged */
        printf("%u %08x ", cmds, w12);
        apply_rf_gain_idx_ex(3, 10, 0);                 /* a step of the gain loop */
        want.a2 = gain_word();
        printf("%d %u %08x %d ", (int)g_rf_gain_idx, cmds, want.a2, req_eq(&queued, &want));
        apply_rf_gain_idx_ex(3, 10, 1);                 /* after a tune, or before a channel search */
        printf("%u %08x ", cmds, last_a0);
        want.a3 = 6u | 5u << FM_FLG_LSCMA_SHIFT;        /* a restart of the antenna weights: the queued epoch is still the next one */
        printf("%d ", req_eq(&queued, &want));
        want.a3 = 7;                                    /* any other difference still counts */
        printf("%d ", req_eq(&queued, &want));
        want.a3 = 6u | 8u << FM_FLG_LSCMA_SHIFT;        /* also the bit next to the count */
        printf("%d\n", req_eq(&queued, &want));
    }
    return 0;
}
""").splitlines()
    # Without the capability: the index goes out by command and a2 stays 0, as with every earlier hook.
    assert out[0].split() == ["0", "00000000", "10", "1", "00000000", "1", "2", "0000000a", "1", "0", "0"]
    # With it: index 12 is sent too, a step needs no command, and a queued request stays usable.
    assert out[1].split() == ["0", "2047e916", "10", "0", "2047eb14", "1", "1", "80007c14", "1", "0", "0"]


def test_daemon_uses_it_only_with_the_capability() -> None:
    assert ("g_gain_v2 = (g_hook_caps & ODJI_CAP_GAIN_V2) && !path_exists(PATH_NO_GAIN_V2);") in DAEMON
    assert DAEMON.count("g_gain_v2 =") == 1
    # Every stream request carries it, and the queue check compares with the same word.
    assert re.findall(r"CMD_IQ_FIELD_FM, \w+_bytes, asel, ([^,]+),", DAEMON) == ["gain_word()"] * 3
    # A channel search sends no stream requests, so its gain has to go by command.
    search = DAEMON[DAEMON.index('"search "'):]
    assert search.index("apply_rf_gain_idx_ex(fd, 12, g_gain_v2)") < search.index("run_live_scan(")


def _hook_function(name: str) -> str:
    """The same for a function with its attributes in front."""
    m = re.search(rf"^static __attribute__\(\(noinline\)\) \w+ {name}\([^;{{]*\)\n\{{", HOOK, re.M)
    assert m, name
    return HOOK[m.start():HOOK.index("\n}\n", m.end()) + 3]


# L1C's gain rows (17 words, 0x16 down to 0x06) of two channels, one that is none, and the pointer to the row in use
ROWS = r"""
#define RFIC_LUT_PTR 0x71273d84u
#define G3_RFIC_LUT_LEN 17u
#define ROW_5865 0x73002e34u
#define ROW_5220 0x73002c0cu
#define ROW_NONE 0x73004000u
static uint32_t rows[3][17], ptr, strays;
static uint32_t *cell(uint32_t a)
{
    static const uint32_t at[3] = { ROW_5865, ROW_5220, ROW_NONE };
    if (a == RFIC_LUT_PTR) return &ptr;
    for (int i = 0; i < 3; i++) if (a >= at[i] && a < at[i] + 68u && !(a & 3u)) return &rows[i][(a - at[i]) / 4u];
    strays++;
    return &strays;
}
#define REG32(a) (*cell(a))
static uint32_t g_rfic_lut_addr, g_rfic_lut_orig[G3_RFIC_LUT_LEN];
static int g_rfic_lut_saved;
static void rows_init(void) { for (uint32_t i = 0; i < 17u; i++) { rows[0][i] = rows[1][i] = 0x16u - i; rows[2][i] = 100u + i; } ptr = ROW_5865; }
""" + "#define RFIC_ROW_STOCK 0xffu\n" + _hook_function("g3_rfic_row_write") + _hook_function("g3_rfic_follow_lut")


def test_the_gain_row_follows_the_channel(tmp_path: Path) -> None:
    """The hook used to keep the row of its first channel for good: on a channel with another row, L1C's own refresh put
    DJI's gain back (seen at 5220 MHz). The row left behind gets DJI's values, and it can be taken again later."""
    assert "#define RFIC_ROW_STOCK 0xffu\n" in HOOK and "#define RFIC_LUT_PTR     0x71273d84u" in HOOK
    out = _run(tmp_path, r"""
#include <stdio.h>
#include <stdint.h>
""" + ROWS + r"""
static void show(int took) { printf("%d", took); for (int i = 0; i < 3; i++) printf(" %u,%u", rows[i][0], rows[i][16]); printf(" %u\n", strays); }
int main(void)
{
    rows_init();
    g3_rfic_row_write(9u); show(0);                                  /* no row yet: nothing is written */
    show(g3_rfic_follow_lut()); g3_rfic_row_write(9u); show(g3_rfic_follow_lut());      /* taken once */
    ptr = ROW_5220; show(g3_rfic_follow_lut()); g3_rfic_row_write(9u); show(g3_rfic_follow_lut());
    ptr = ROW_NONE; show(g3_rfic_follow_lut());                      /* not a gain row: left alone, the old one stays */
    ptr = ROW_5865; show(g3_rfic_follow_lut()); g3_rfic_row_write(7u); show(0);
    ptr = 0x20000000u; show(g3_rfic_follow_lut());                   /* no address of a row: the known one */
    g3_rfic_row_write(RFIC_ROW_STOCK); show(0);
    return 0;
}
""").splitlines()
    stock, none = "22,6", "100,116"
    assert out == [f"0 {stock} {stock} {none} 0", f"1 {stock} {stock} {none} 0", f"0 9,9 {stock} {none} 0",
                   f"1 {stock} {stock} {none} 0", f"0 {stock} 9,9 {none} 0", f"0 {stock} 9,9 {none} 0",
                   f"1 {stock} {stock} {none} 0", f"0 7,7 {stock} {none} 0", f"0 7,7 {stock} {none} 0",
                   f"0 {stock} {stock} {none} 0"]


def test_every_gain_path_looks_for_the_row_first() -> None:
    for name in ("n3_gain_inline", "g3_set_rx_gain"):
        fn = HOOK[HOOK.index(f" {name}(uint32_t"):]
        fn = fn[:fn.index("\n}\n")]
        assert 0 < fn.index("g3_rfic_follow_lut()") < fn.index("g3_rfic_row_write(")
    # with the same gain as before a new row is still a change: the row, the registers and the DC seed all follow
    assert "if (g3_rfic_follow_lut() || code != g_rfic_cur_r25 || !g_rfic_gain_custom) {" in HOOK
    # nothing else writes a row
    assert HOOK.count("REG32(g_rfic_lut_addr + ") == 1


def test_hook_applies_a_gain_once_per_change(tmp_path: Path) -> None:
    out = _run(tmp_path, r"""
#include <stdio.h>
#include <stdint.h>
#include "n3_gain_map.h"
""" + ROWS + r"""
static uint32_t g_rfic_cur_r21, g_rfic_cur_r25, g_warm_mean_abs, g_gain_steps;
static int g_rfic_gain_custom;
static uint8_t g_cp_need_reseed;
static n3_gain_tpl_t g_gain_tpl;
static uint32_t mem[64];
#define GAIN_TPL_MEM mem
#define GAIN_TPL_WORDS 64u
static int writes;
static void g3_rfic_scan_templates_once(void) { }
static uint32_t live21, live25;
#define HOOK_SLOW                 /* size options of the hook build */
static void g3_rfic_apply_live_spi(uint32_t r21, uint32_t r25, uint32_t mask) { (void)mask; live21 = r21; live25 = r25; writes++; }
""" + re.sub(r"__asm__ volatile[^;]*;", "", _function(HOOK, "n3_gain_sweep") + _hook_function("n3_gain_inline")) + r"""
static void show(void)
{
    printf("%d %02x %02x %02x %u %d\n", writes, live21, live25, *cell(ROW_5865 + 64u), g_warm_mean_abs, g_cp_need_reseed);
    g_warm_mean_abs = 500u; g_cp_need_reseed = 0u; writes = 0;
}
int main(void)
{
    rows_init();
    g_warm_mean_abs = 500u;
    n3_gain_inline(0x16u, 1); show();   /* the first request, even at the stock index */
    n3_gain_inline(0x16u, 1); show();   /* unchanged: no register write, envelope kept */
    n3_gain_inline(0x12u, 0); show();   /* sweep left to the request (s2_bw5_v2.h): the step itself is the same */
    g_rfic_gain_custom = 0;             /* after a restore */
    n3_gain_inline(0x12u, 1); show();
    ptr = ROW_5220;                     /* another channel, the same gain */
    n3_gain_inline(0x12u, 1); printf("%02x ", rows[1][16]); show();
    n3_gain_inline(0x12u, 1); show();
    return 0;
}
""").splitlines()
    # Every change goes through the routine that also pulses r21/r29, as CMD_SET_RX_GAIN and DJI's own sequences do:
    # without the pulse, half of the starts near a transmitter stayed noisy at low gain.
    assert out == ["1 7c 16 16 0 1", "0 7c 16 16 500 0", "1 7c 12 12 0 1", "1 7c 12 12 0 1",
                   "12 1 7c 12 06 0 1", "0 7c 12 06 500 0"]


def test_hook_takes_the_gain_before_the_epoch_starts() -> None:
    fn = HOOK[HOOK.rindex("run_iq_field_fm(void *dev"):]
    take, apply = fn.index("n3_gain_unpack(bw_code)"), fn.index("n3_gain_inline(gain, !v2_req)")
    # A gain must never reach the bandwidth write, and it resets the envelope before the epoch reads it.
    assert take < apply < fn.index("bw_code = 0u;") < fn.index("set_bw_code(bw_code)", take)
    assert apply < fn.index("g_warm_mean_abs")
    # A tune rewrites a gain that came either way.
    tune = _function(HOOK, "tune_5g_sync")
    assert tune.count("g3_rfic_apply_live_spi(g_rfic_cur_r21, g_rfic_cur_r25, 0u)") == 2


def test_20mhz_tune_can_only_lock_the_wide_slot() -> None:
    tune = _function(HOOK, "tune_5g_sync")
    n3 = tune[tune.index("n3_set_seize_suppress(0)"):]
    park, wait = n3.index("REG32(L1C_SCAN_SLOT0) = w0;"), n3.index("cur == nf) break;")
    back, hold = n3.index("(w0 & 0x0000ffffu) | (nf << 16)"), n3.rindex("= 0x7320e040u;")
    assert n3.index("n3_slot0_nf(") < park < wait < back < hold
