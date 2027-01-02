# SPDX-License-Identifier: GPL-3.0-or-later
"""The bench build of the radio hook for N3 01.00.1000 and 01.00.1300 (-DTARGET_N3_1000).

Its addresses are those of OpenDJI 804ef69 (sdr/s2_ap_hook.c, TARGET_N3_1000), which OpenDJI used on real goggles.
We have not run it: every result here is OFFLINE. What must hold: the shipped hooks do not change by a byte, the
1000 build has no address that is not in OpenDJI's list, and what it cannot do it refuses."""

from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess

import pytest

from test_quad_pi import _arm, _between, _link, _needs_14_2

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "device" / "analog-sdr"
PREBUILT = ROOT / "device" / "prebuilt" / "analog"
HOOK = (SRC / "s2_ap_hook.c").read_text(encoding="utf-8")
N3K = "-DTARGET_N3_1000"
RAM_END = 0x611C0000            # OpenDJI's linker script: 256 KiB from 0x61180000

FUNCS = {0x00022D91, 0x00006409, 0x0001E3D1, 0x00031809, 0x000350ED, 0x0000E311, 0x0000E36D, 0x0000E399, 0x0000E425}
FUNCS_0900 = {0x00028781, 0x0000587D, 0x00023391, 0x0003A7D9, 0x0003F6E9, 0x0000E4CD, 0x0000E529, 0x0000E555, 0x0000E5E1,
              0x000279DF, 0x00027AAF}
L1C = {0x712020E8, 0x71202F9C, 0x7124888C, 0x712863A0, 0x712863A8, 0x712863AC, 0x712863B4, 0x712863B8}
SHARERAM = {0x73000000, 0x73340000}


def _flags() -> list[str]:
    ps = (SRC / "build_hooks.ps1").read_text(encoding="utf-8")
    return re.findall(r"'(-[^']+)'", _between(ps, "$common = @(", "'-I'"))[:-1] + ["-I", "device/analog-sdr/sdr", "-I",
                                                                                 "device/analog-sdr"]


def _gcc(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([_arm("gcc"), *_flags(), *args, "device/analog-sdr/s2_ap_hook.c"], cwd=ROOT, capture_output=True,
                          text=True)


@pytest.fixture(scope="module")
def built(tmp_path_factory: pytest.TempPathFactory) -> tuple[bytes, dict[str, int]]:
    tmp = tmp_path_factory.mktemp("n3k")
    elf, out = tmp / "h.elf", tmp / "h.bin"
    # The naked asm functions do not use their parameters; any other warning would be new.
    res = _gcc(N3K, "-Wno-unused-parameter", "-Werror", "-T", "device/analog-sdr/s2_ap_hook.ld", "-o", str(elf))
    assert res.returncode == 0, res.stderr
    subprocess.run([_arm("objcopy"), "-O", "binary", str(elf), str(out)], check=True)
    nm = subprocess.run([_arm("nm"), str(elf)], check=True, capture_output=True, text=True).stdout
    return out.read_bytes(), {p[-1]: int(p[0], 16) for p in map(str.split, nm.splitlines()) if len(p) == 3}


def _numbers(*flags: str) -> set[int]:
    """Every number in the code the compiler really sees."""
    res = _gcc(*flags, "-E", "-P")
    assert res.returncode == 0, res.stderr
    return {int(x, 16) for x in re.findall(r"\b0x([0-9a-fA-F]+)u?\b", res.stdout)}


def _loaded(blob: bytes) -> set[int]:
    """Every constant the finished code can load: 32-bit words, and movw/movt pairs (Thumb-2 T3, T1)."""
    out = {int.from_bytes(blob[i:i + 4], "little") for i in range(0, len(blob) - 3, 4)}
    low: dict[int, int] = {}
    for i in range(0, len(blob) - 3, 2):
        a, b = int.from_bytes(blob[i:i + 2], "little"), int.from_bytes(blob[i + 2:i + 4], "little")
        if b & 0x8000 or a & 0xFB70 != 0xF240:
            continue
        imm, rd = (a & 15) << 12 | (a >> 10 & 1) << 11 | (b >> 12 & 7) << 8 | b & 0xFF, b >> 8 & 15
        if a & 0x80:
            out.add(imm << 16 | low.get(rd, 0))
        else:
            low[rd] = imm
            out.add(imm)
    return out


def test_the_shipped_hooks_do_not_change(tmp_path: Path) -> None:
    _needs_14_2()
    blob, _ = _link(tmp_path)
    assert blob == (PREBUILT / "s2_ap_hook.bin").read_bytes() and len(blob) == 24549
    elf, out = tmp_path / "cp.elf", tmp_path / "cp.bin"
    subprocess.run([_arm("gcc"), *_flags(), "-T", "device/analog-sdr/s2_cp_hook_n3.ld", "device/analog-sdr/s2_cp_hook_n3.c",
                    "-o", str(elf)], check=True, capture_output=True, cwd=ROOT)
    subprocess.run([_arm("objcopy"), "-O", "binary", str(elf), str(out)], check=True)
    assert out.read_bytes() == (PREBUILT / "s2_cp_hook_n3.bin").read_bytes() and out.stat().st_size == 6828


def test_1000_build_fits_and_needs_no_helpers(built: tuple[bytes, dict[str, int]]) -> None:
    blob, syms = built
    assert 4096 < len(blob) <= 24 * 1024
    assert syms["odji_omc_hook"] & ~1 == 0x51000          # OpenDJI's s2_ap_bringup.py enters there
    assert not [s for s in syms if s.startswith("__aeabi_") or s in ("memcpy", "memset", "memmove")]
    assert syms["__bss_start"] == syms["g_diag"] == 0x61180000 and syms["__bss_end"] <= RAM_END


def test_1000_build_has_only_opendjis_addresses(built: tuple[bytes, dict[str, int]]) -> None:
    seen, old = _numbers(N3K), _numbers("-DENABLE_CP_OFFLOAD")
    assert {n for n in seen if 0x70000000 <= n < 0x73000000} == L1C
    assert {n for n in seen if 0x73000000 <= n < 0x74000000} == SHARERAM
    assert FUNCS <= seen and not FUNCS_0900 & seen
    assert FUNCS_0900 <= old and not FUNCS & old

    # The same for the finished binary: what only 0900 has must be gone, and the search must be able to see it.
    only_old = FUNCS_0900 | {n for n in old - seen if 0x70000000 <= n < 0x74000000}
    assert len(only_old) > 25
    old_blob = _loaded((PREBUILT / "s2_ap_hook.bin").read_bytes())
    found = only_old & old_blob
    assert FUNCS_0900 <= found and len(found) > 15      # the others are a base register and an offset
    loaded = _loaded(built[0])
    assert not only_old & loaded
    assert FUNCS <= loaded and 0x73340000 in loaded
    # A radio address can also be a base register and an offset (12 bits): every base must lead to an allowed address.
    bases = [n for n in loaded if n >> 16 in range(0x7100, 0x7130)]
    assert len(bases) >= 3
    for n in bases:
        assert any(-0x40 < a - n < 0x1000 for a in L1C), hex(n)


@pytest.mark.parametrize(("flags", "why"), [
    ((N3K, "-DENABLE_CP_OFFLOAD"), "no CP hook"), ((N3K, "-DTARGET_G3_1400"), "one target"),
    ((N3K, "-DODJI_QUAD_OLD_WEIGHTS"), "QUAD"), ((N3K, "-DODJI_QUAD_POWER_WEIGHTS"), "QUAD"),
])
def test_what_has_no_address_on_1000_does_not_compile(flags: tuple[str, ...], why: str) -> None:
    res = _gcc(*flags, "-fsyntax-only")
    assert res.returncode != 0 and re.search(rf"#error .*{why}", res.stderr), res.stderr[:400]


# ------------------------------------------------------------------ build_hooks.ps1


def test_script_builds_the_1000_hook_apart() -> None:
    ps = (SRC / "build_hooks.ps1").read_text(encoding="utf-8")
    assert "[switch]$TargetN3_1000" in ps and "[ValidateSet('s2_ap_hook', 's2_cp_hook_n3')]" in ps
    block = ps[ps.index("if ($TargetN3_1000) {\n        $hooks"):]
    entry = block[:block.index("}\n    foreach")]
    assert "Name = 's2_ap_hook_n3_1000'" in entry and "'-DTARGET_N3_1000'" in entry and "ENABLE_CP_OFFLOAD" not in entry
    assert "0x611c0000" in ps


def _ps(*args: str) -> subprocess.CompletedProcess[str]:
    shell = shutil.which("powershell") or shutil.which("pwsh")
    if not shell or not shutil.which("arm-none-eabi-gcc.exe"):
        pytest.skip("needs PowerShell and arm-none-eabi-gcc.exe")
    return subprocess.run([shell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(SRC / "build_hooks.ps1"), *args],
                          capture_output=True, text=True, timeout=300)


@pytest.mark.parametrize("other", [("-Install", "s2_ap_hook"), ("-OldQuad",), ("-PowerQuad",)])
def test_script_refuses_to_mix_it(other: tuple[str, ...]) -> None:
    res = _ps("-TargetN3_1000", *other)
    assert res.returncode != 0 and "-TargetN3_1000" in " ".join((res.stderr + res.stdout).split())


def test_script_run(built: tuple[bytes, dict[str, int]]) -> None:
    before = {p.name: p.read_bytes() for p in PREBUILT.iterdir() if p.is_file()}
    res = _ps("-TargetN3_1000")
    assert res.returncode == 0, res.stderr
    assert (ROOT / "build" / "hooks" / "s2_ap_hook_n3_1000.bin").read_bytes() == built[0]
    assert {p.name: p.read_bytes() for p in PREBUILT.iterdir() if p.is_file()} == before


def test_nothing_of_ours_loads_it() -> None:
    """The loader and the scripts know 0900 only; the 1000 hook is for OpenDJI's bring-up tool."""
    for folder in (SRC, ROOT / "src", ROOT / "device" / "prebuilt"):
        for p in folder.rglob("*"):
            if p.is_file() and p.suffix in (".c", ".h", ".sh", ".py", ".txt") and p.name != "s2_ap_hook.c":
                assert b"s2_ap_hook_n3_1000" not in p.read_bytes(), p


# ------------------------------------------------------------------ the commands, on fake registers


def _fn(name: str) -> str:
    m = re.search(rf"^(?:static|int|HOOK_SLOW)[^\n;]*\b{name}\((?:[^;{{}}]*)\)\n\{{.*?^\}}\n", HOOK, re.S | re.M)
    assert m, name
    return m[0]


def _host(tmp: Path, code: str) -> str:
    gcc = shutil.which("gcc") or shutil.which("clang")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    code = re.sub(r"__asm__ volatile\([^;]*\);", ";", code)
    (tmp / "t.c").write_text(code, encoding="utf-8")
    res = subprocess.run([gcc, "-std=gnu11", "-O1", "-Wall", "-Wno-unused-function", "-Wno-unused-variable", "-I", str(SRC),
                          "-I", str(SRC / "sdr"), N3K, str(tmp / "t.c"), "-o", str(tmp / "t.exe")], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    run = subprocess.run([str(tmp / "t.exe")], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
    return run.stdout


RETUNE = r"""
#include <stdint.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define HOOK_SLOW
@DEFS@
static uint32_t slot[6], cur_nf, other;     /* the scan record, 0x712863a0.. in steps of 4 with two gaps */
static uint32_t *reg(uint32_t a)
{
    switch (a) {
    case 0x712863a0: return &slot[0]; case 0x712863a8: return &slot[1]; case 0x712863ac: return &slot[2];
    case 0x712863b4: return &slot[3]; case 0x712863b8: return &slot[4]; case 0x7124888c: return &cur_nf;
    }
    other = a;
    return &slot[5];
}
#define REG32(a) (*reg(a))
static uint32_t ms, switch_at;
static void VTASK_DELAY(uint32_t n)
{
    ms += n;
    if (switch_at && ms >= switch_at) { cur_nf = 0x00070000u | (slot[4] & 0xffffu); switch_at = 0; }
}
static int stopped;
static void stop_warm_dma_if_active(void) { stopped++; }
@CODE@
static void stock(void) { slot[0] = 0x00040a00; slot[1] = 0x08560001; slot[2] = 5; slot[3] = 0x00040a00; slot[4] = 0x00050856; }
#define SLOTS(a, b, c, d, e) (slot[0] == (a) && slot[1] == (b) && slot[2] == (c) && slot[3] == (d) && slot[4] == (e))
int main(void)
{
    uint32_t took = 99;
    stock();
    CHECK(iq_bw5());                                   /* DJI's slot 1 is 20 MHz */
    CHECK(set_bw_code(5) == 0x00040a00 && SLOTS(0x00040a00, 0x08560001, 5, 0x00040a00, 0x00050856));
    CHECK(set_bw_code(3) == 0x00040a00 && set_bw_code(0) == 0x00040a00 && SLOTS(0x00040a00, 0x08560001, 5, 0x00040a00, 0x00050856));
    CHECK(set_bw_code(4) == 0x00040a00 && SLOTS(0x00040a00, 0x08560001, 4, 0x00040a00, 0x00040856) && !iq_bw5());

    cur_nf = 0x00050a00; ms = 0; switch_at = 120;      /* the high half is not a bandwidth we may trust */
    CHECK(tune_5g_sync(0xa5a, &took) == 0xa5a && took == 120 && ms == 155);
    CHECK(SLOTS(0x00040a5a, 0x0a5a0001, 4, 0x00040a5a, 0x00040a5a));
    ms = 0;
    CHECK(tune_5g_sync(0xa5a, &took) == 0xa5a && took == 0 && ms == 0);          /* there already */
    CHECK(tune_5g_sync(0xa60, &took) == 0xa5a && took == 800 && ms == 800);      /* never switches: no endless wait */

    restore_digital_stock();
    CHECK(SLOTS(0x00040a00, 0x08560001, 5, 0x00040a00, 0x00050856));
    CHECK(stopped >= 8);
    for (uint32_t nf = 0; nf < 0x10000; nf++)          /* where our 0900 list and OpenDJI's 1000 list agree */
        CHECK(is_valid_n3_5g_nf(nf) == ((nf >= 0x824 && nf <= 0x887) || (nf >= 0x8ec && nf <= 0xadf)));
    CHECK(!other && !slot[5]);
    printf("ok\n");
    return 0;
}
"""


def _defs() -> str:
    """The #define lines with an address of L1C or a limit, as the 1000 build has them."""
    res = _gcc(N3K, "-E", "-dD")
    assert res.returncode == 0, res.stderr
    want = r"^#define ((?:L1C|N3K|IQ_DUMP|IQ_RING|ODJI|CMD|FM|TX|RXDFE|HOOK_N3|DWT)_\w+(?:\(\w*\))?) .*$"
    return "\n".join(m[0] for m in re.finditer(want, res.stdout, re.M))


def test_tune_bandwidth_and_restore_words(tmp_path: Path) -> None:
    bw5 = re.search(r"^static int +iq_bw5\(void\) +\{ return REG32\(N3K_.*$", HOOK, re.M)
    assert bw5
    code = bw5[0] + "\n" + "".join(_fn(f) for f in ("is_valid_n3_5g_nf", "tune_5g_sync", "set_bw_code", "restore_digital_stock"))
    assert _host(tmp_path, RETUNE.replace("@DEFS@", _defs()).replace("@CODE@", code)).split() == ["ok"]


def test_gain_command_and_caps_are_left_out() -> None:
    res = _gcc(N3K, "-E", "-P")
    text = res.stdout
    loop = text[text.index("odji_sdr_task"):]
    assert "case 16u:" not in loop and "0xdead0001u" in loop          # CMD_SET_RX_GAIN
    caps = text[text.index("static uint32_t hook_caps(void)"):]
    assert re.sub(r"\s", "", caps[:caps.index("}") + 1]) == "staticuint32_thook_caps(void){return0u;}"
    assert "if (bw != 4u)" in " ".join(loop.split())                   # CMD_SET_BW


# ------------------------------------------------------------------ the FM stream on a model of the capture ring


STREAM = r"""
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define HOOK_SLOW
#include "s2_ring_snap.h"
#include "s2_bw5_v2.h"
#include "s2_rate.h"
#define HOOK_N3_1000 1
@DEFS@
#undef DWT_CYCCNT_REG
#define DWT_CYCCNT_REG REG32(0xE0001004u)
struct odji_rsp { uint32_t magic, cmd, status, len; };
typedef void (*ap_log_fn)(int level, const char *fmt, ...);
@STATE@

/* The radio: a 624 MHz clock, a DMA that writes numbered samples, and a USB task that empties the TX ring. */
#define BASE 0x50020000u
static uint64_t cyc = 1000000, dma_from;
static uint32_t bytes_per_ms, layout, dma_on, slot1_bw = 4, ctl, cyc_reg, wr_reg, dummy, pointer = BASE, arms, dead;
static uint64_t written;           /* ring bytes since the arm */
static uint64_t usb_next;
#define RING ((uint32_t *)(uintptr_t)IQ_DUMP_DST)
enum { ONE, DUAL, DUAL_TWICE };
/* Word i of the stream. A sample is its number (15 bits, never 0), antenna B has bit 15 set. */
static uint32_t word_at(uint64_t i)
{
    const uint32_t a = (uint32_t)(i / 2 % 32767u) + 1u;
    if (layout == ONE) return i & 1 ? 0u : a;
    if (layout == DUAL) return i & 1 ? a | 0x8000u : a;
    const uint32_t n = (uint32_t)(i / 4 % 32767u) + 1u;        /* [A(k), B(k-1), A(k), B(k)] */
    const uint32_t before = (uint32_t)((i / 4 + 32766u) % 32767u) + 1u;
    return !(i & 1) ? n : (i & 2 ? n | 0x8000u : before | 0x8000u);
}
static void run(uint64_t c)
{
    cyc += c;
    if (dma_on && !dead) {
        const uint64_t to = (cyc - dma_from) * bytes_per_ms / 624000u & ~31ull;
        for (; written < to; written += 4) RING[written % IQ_DUMP_MAX / 4] = word_at(written / 4);
    }
    if (g_tx_rd == g_tx_wr) usb_next = cyc + 156000ull;
    for (; g_tx_rd != g_tx_wr && cyc >= usb_next; usb_next += 156000ull) g_tx_rd++;      /* 32 MB/s */
}
static uint32_t *reg(uint32_t a)
{
    run(150);
    switch (a) {
    case 0xE0001004u: cyc_reg = (uint32_t)cyc; return &cyc_reg;
    case BASE + 0x5cu: wr_reg = IQ_DUMP_DST + (uint32_t)(written % IQ_DUMP_MAX); return &wr_reg;
    case L1C_DUMP_BASE_PTR: return &pointer;
    case L1C_RXDFE_DUMP_CTL: return &ctl;
    case 0x712863acu: return &slot1_bw;
    }
    return &dummy;
}
#define REG32(a) (*reg(a))
static uint32_t XTASK_GET_TICK(void) { run(20); return (uint32_t)(cyc / 624000u); }
static void VTASK_DELAY(uint32_t n) { while (n--) run(624000u - cyc % 624000u); }
static void rxdfe_stop_dma(uint32_t base) { CHECK(base == BASE); dma_on = 0; ctl = 0; }
static int rxdfe_arm_dma_wait(uint32_t base, uint32_t rb, uint32_t rl, uint32_t cfg, uint32_t want, uint32_t span, uint32_t *wr)
{
    CHECK(rb == IQ_DUMP_DST && rl == IQ_DUMP_MAX && cfg == 0x00103100u && span <= rl);
    arms++; ctl = want; written = 0; dma_from = cyc; dma_on = 1;
    VTASK_DELAY(1);
    *wr = REG32(base + 0x5cu);
    return !dead;
}
static uint32_t bw_set, refused, rsps;
static uint32_t set_bw_code(uint32_t bw) { bw_set = bw; if (bw == 4u) slot1_bw = 4; return 0; }
static int send_rsp(void *dev, uint32_t cmd, uint32_t status, const void *p, uint32_t len)
{
    CHECK((cmd == CMD_IQ_FIELD_FM && !len) || cmd == CMD_IQ_STREAM_RAW);
    rsps++; refused = cmd == CMD_IQ_STREAM_RAW && !(status >> 28 == 0xeu) ? 0u : status;
    return 0;
}
static void path_align_arm(void *p) { CHECK(0); }
static uint32_t probe_end;

/* The packers' place: every sample they get must be the one after the last, on every antenna. */
static uint32_t want_next, jumps, packed, work = 12, saw_dup, saw_n, taken_max;
static uint32_t slow_every, slow_for, chunk_no;
static void took(const uint32_t *src, void *dst, uint32_t samples, uint32_t ws, uint32_t b_off, int dual, uint32_t out)
{
    const uint32_t *end = RING + IQ_DUMP_MAX / 4;
    CHECK(src >= RING && src + (uint64_t)samples * ws <= end);
    CHECK((uint8_t *)dst >= g_fm_field && (uint8_t *)dst + out <= g_fm_field + sizeof(g_fm_field));
    if (samples > taken_max) taken_max = samples;
    for (uint32_t k = 0; k < samples; k++) {
        const uint32_t v = src[k * ws];
        if (want_next && v != want_next) jumps++;
        want_next = v % 32767u + 1u;
        if (dual) CHECK(src[k * ws + b_off] == (v | 0x8000u));
        if ((k & 63) == 0) run(64 * work);         /* the writer goes on while we read */
    }
    memset(dst, 1, out);
    packed += out; saw_n++;
    if (slow_every && ++chunk_no % slow_every == 0) run(slow_for);
}
static void burst_pack_fm_dual(const uint32_t *src, void *dst, uint32_t n, uint32_t st[5], int32_t dc[4], uint32_t ma[2],
                               uint32_t *live, int d2, int dup2)
{
    saw_dup |= dup2 ? 2 : 1;
    took(src, dst, d2 ? n * 4 : n * 3, dup2 ? 4 : 2, dup2 ? 3 : 1, 1, n * 2);
    *live = 100;
}
static void burst_pack_fm_i8_dc(const uint32_t *src, void *dst, uint32_t n, uint32_t st[5], int32_t *di, int32_t *dq,
                                uint32_t *live, int d2)
{
    took(src, dst, d2 ? n * 4 : n * 3, 2, 0, 0, n * 2);
    *live = 100;
}
static uint32_t fm_seed_dc_env(const uint32_t *s, uint32_t ws, int32_t *i, int32_t *q) { *i = *q = 0; return 100; }
static uint32_t get_live_dump_base(void) { return REG32(L1C_DUMP_BASE_PTR); }
static void wait_g3_rx_active(uint32_t m) { (void)m; }
static uint8_t g_stream_buf[65536];
static void dcache_invalidate_range(uint32_t a, uint32_t n) { CHECK(a >= IQ_DUMP_DST && a + n <= IQ_DUMP_DST + IQ_DUMP_MAX); }
static void dcache_invalidate_ring(uint32_t b, uint32_t l, uint32_t o, uint32_t n) { CHECK(b == IQ_DUMP_DST && o < l && n <= l); }
static uint32_t raw_bytes, raw_bad;
static int usb_send_all(void *dev, const uint8_t *src, uint32_t len)
{
    for (uint32_t k = 0; k < len / 4; k++, raw_bytes += 4) {           /* one antenna: a clean run of samples */
        const uint32_t v = ((const uint32_t *)src)[k];
        if (want_next && v != want_next) raw_bad++;
        want_next = v % 32767u + 1u;
    }
    return (int)len;
}
@CODE@

static void radio(uint32_t how, uint32_t per_ms)
{
    layout = how; bytes_per_ms = per_ms; want_next = jumps = packed = rsps = refused = arms = saw_dup = bw_set = dead = 0;
    slow_every = chunk_no = taken_max = 0; slot1_bw = 4;
    stop_warm_dma_if_active();
    VTASK_DELAY(40);
    CHECK(g_tx_rd == g_tx_wr);
}
static int refuses(uint32_t ant, uint32_t a2, uint32_t flags, uint32_t arm_count)
{
    run_iq_field_fm(NULL, 65536u, ant, a2, flags);
    return rsps == 1 && refused == 0xe0000006u && !packed && arms == arm_count && !dma_on && !g_warm_ctl;
}
#define WARM 8u
#define FILL 8192u
int main(void)
{
#ifdef _WIN32
    CHECK(VirtualAlloc((void *)(uintptr_t)IQ_DUMP_DST, IQ_DUMP_MAX, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    CHECK(mmap((void *)(uintptr_t)IQ_DUMP_DST, IQ_DUMP_MAX, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
               -1, 0) != MAP_FAILED);
#endif
    CHECK(sizeof(g_fm_field) == TX_RING_SLOTS * TX_SLOT_BYTES);
    /* What this build has no code for: refused, and the radio is not even armed. */
    for (uint32_t a = 0; a < 32; a++) {
        const uint32_t m = ant_sel_to_mask(a), n = popcount4(m);
        radio(n == 1 ? ONE : DUAL, 122880u);
        if (n == 1 || n == 2) { run_iq_field_fm(NULL, 65536u, a, 0u, 0u); CHECK(!rsps && packed == 65536u); }
        else CHECK(refuses(a, 0u, 0u, 0));
    }
    radio(ONE, 122880u); CHECK(refuses(0, 5u, 0u, 0) && bw_set == 0);                 /* 20 MHz in a2 */
    radio(ONE, 122880u); CHECK(refuses(0, 3u, 0u, 0));
    radio(ONE, 122880u); CHECK(refuses(0, 0x80000016u, 0u, 0));                       /* a gain in a2 */
    radio(ONE, 122880u); CHECK(refuses(0, 0u, FM_FLG_IQ_OUT, 0));
    radio(ONE, 122880u); slot1_bw = 5; CHECK(refuses(0, 0u, 0u, 0));                  /* the scan word says 20 MHz */
    radio(ONE, 122880u); slot1_bw = 5; run_iq_field_fm(NULL, 65536u, 0u, 4u, 0u); CHECK(bw_set == 4 && packed == 65536u);
    radio(ONE, 122880u); slot1_bw = 5; CHECK(refuses(15, 4u, 0u, 0) && bw_set == 0 && slot1_bw == 5);
    /* The word says 10 MHz, but the ring runs at 20, or at a rate that is none, or stands still. */
    radio(ONE, 245760u); CHECK(refuses(0, 0u, 0u, 1));
    radio(DUAL, 245760u); CHECK(refuses(4, 0u, 0u, 1));
    radio(ONE, 61440u); CHECK(refuses(0, 0u, 0u, 1));
    radio(DUAL, 180000u); CHECK(refuses(4, 0u, 0u, 1));
    /* A warm stream does not cover a later bad request. */
    radio(ONE, 122880u);
    run_iq_field_fm(NULL, 65536u, 0u, 0u, WARM); CHECK(g_warm_ctl && dma_on);
    packed = 0; CHECK(refuses(15, 0u, WARM, 1));

    /* Good streams: one antenna, two, and two with every beat twice (2 ms of ring), colour and black and white. */
    for (uint32_t how = ONE; how <= DUAL_TWICE; how++)
        for (uint32_t bw = 0; bw < 2; bw++) {
            radio(how, how == DUAL_TWICE ? 245760u : 122880u);
            const uint32_t fl = WARM | FILL | (bw ? 2u : 0u);
            uint32_t bytes = 0;
            for (int e = 0; e < 60; e++) {
                run_iq_field_fm(NULL, 163840u, how == ONE ? 1u : 4u, 0u, fl);
                bytes += 163840u;
                run(200000);                       /* the next request comes 0.3 ms later */
            }
            CHECK(!rsps && packed == bytes && arms == 1 && !jumps && g_warm_ctl);
            CHECK(how == ONE || saw_dup == (how == DUAL ? 1u : 2u));
            CHECK(taken_max <= (how == DUAL_TWICE ? 4096u : 8192u));
            /* The next request comes 3 ms late. The ring holds 4 ms at most, 2 with repeated beats: go on at the newest
             * sample and count it, never read on where the writer has been. */
            run(3 * 624000u);
            for (uint32_t late = 0; late < 12; late++) {
            if (late) run(3 * 624000u + late * 5003u);
            jumps = 0;
            run_iq_field_fm(NULL, 163840u, how == ONE ? 1u : 4u, 0u, fl);
            CHECK(jumps == 1 && (g_last_stream_overruns & 0x3fu) == 1u && arms == 1);
            }

            /* The reader is held up now and then, for less than a lap: each time it skips once, counts it, and fills the
             * hole with markers. The number of bytes stays exact. */
            run_iq_field_fm(NULL, 163840u, how == ONE ? 1u : 4u, 0u, fl);
            packed = jumps = 0; slow_every = 9; slow_for = how == DUAL_TWICE ? 624000u : 624000u * 5 / 2;
            run_iq_field_fm(NULL, 163840u * 4, how == ONE ? 1u : 4u, 0u, fl);
            /* the counter has 6 bits, and the last skip may show in the next request only */
            CHECK(jumps > 3 && ((g_last_stream_overruns - jumps) & 0x3fu) <= 1u && packed < 163840u * 4 && !rsps && arms == 1 && g_warm_ctl);
            slow_every = 0;
        }

    /* L1C goes to 20 MHz under a warm stream: that request ends the stream, and the next one is refused. */
    for (uint32_t how = ONE; how <= DUAL; how++) {
        radio(how, 122880u);
        run_iq_field_fm(NULL, 163840u, how ? 4u : 0u, 0u, WARM);
        CHECK(g_warm_ctl);
        dma_from = cyc; written = 0; bytes_per_ms = 245760u; want_next = 0;
        run_iq_field_fm(NULL, 327680u, how ? 4u : 0u, 0u, WARM);
        CHECK(!g_warm_ctl && !dma_on);
        rsps = 0; packed = 0;
        CHECK(refuses(how ? 4u : 0u, 0u, WARM, 2));
    }

    /* Repeated beats, wherever the write pointer is after the probe, also right at the start of the ring. */
    uint32_t low = 0;
    for (uint32_t k = 0; k < 48; k++) {
        radio(DUAL_TWICE, 243200u + k * 64u);
        run_iq_field_fm(NULL, 65536u, 4u, 0u, 0u);
        /* Right at the start the first tick is more than the ring may hold: one skip, and it is counted. */
        const uint32_t skips = g_last_stream_overruns & 0x3fu;
        CHECK(!rsps && saw_dup == 2u && jumps <= skips && skips <= (probe_end < 4096u) && (packed == 65536u || skips));
        low += probe_end < 4096u;
    }
    CHECK(low);

    /* The daemon's flag for the 20 MHz loop rules changes nothing here, also for a reader that only just keeps up:
     * there those rules would force their yields. */
    radio(DUAL_TWICE, 245760u); work = 42;
    run_iq_field_fm(NULL, 163840u * 4, 4u, 0u, WARM | FILL | BW5V2_FM_FLAG);
    CHECK(!rsps && packed && !g_bw5v2_diag[2] && !g_bw5v2_diag[3]);
    work = 12;

    /* Raw samples: 10 MHz, never as the answer to a request for 20. */
    radio(ONE, 122880u); raw_bytes = 0;
    run_iq_stream_raw(NULL, 65536u, 4u, 5u, 1u);
    CHECK(rsps == 1 && refused == 0xe0000004u && !raw_bytes && !arms && !bw_set);
    radio(ONE, 122880u);
    run_iq_stream_raw(NULL, 65536u, 4u, 4u, 1u);
    CHECK(rsps == 1 && !refused && raw_bytes == 65536u && !raw_bad && arms == 1 && bw_set == 4u && !dma_on);

    /* No DMA at all: an answer, no endless loop. */
    radio(ONE, 122880u); dead = 1;
    run_iq_field_fm(NULL, 65536u, 0u, 0u, 0u);
    CHECK(rsps == 1 && refused == 0xe0000005u && !packed);
    printf("ok\n");
    return 0;
}
"""


def _state() -> str:
    """The static variables between the TX ring and the CP part, as the 1000 build has them."""
    text = HOOK[HOOK.index("static uint32_t g_diag["):HOOK.index("#if defined(TARGET_G3_1400) || defined(ENABLE_CP_OFFLOAD)\n"
                                                                 "static uint8_t  g_cp_need_reseed;")]
    return text.replace('__attribute__((section(".bss.odji_diag")))', "") + "#define iq_q20_state\n" + "\n".join(
        re.findall(r"^static uint32_t g_(?:rate_q20|bw5v2_diag)\[\d\].*;", HOOK, re.M))


def test_stream_refuses_and_never_reads_out_of_order(tmp_path: Path) -> None:
    ring = "\n".join(re.findall(r"^static (?:int|inline uint32_t) +iq_(?:bw5|ring_base|ring_max)\(void\) +\{ return (?:REG32\(N3K|IQ_DUMP).*$",
                                HOOK[HOOK.index("#elif defined(TARGET_N3_1000)\nstatic int"):], re.M))
    code = ring + "\n" + "".join(_fn(f) for f in ("popcount4", "hook_caps", "stop_warm_dma_if_active", "detect_dual_dup2",
                                                 "ant_sel_to_mask", "dwt_enable", "iq_probe_rate", "run_iq_field_fm"))
    code = code.replace("    *io_wr_off = prev;\n", "    *io_wr_off = probe_end = prev;\n")          # look at it, change nothing
    raw = HOOK[HOOK.index("#ifdef TARGET_G3_1400\nstatic __attribute__((noinline)) void run_iq_stream_raw"):]
    code += raw[:raw.index("#endif /* ODJI_IQ_STREAM_RAW */")]
    src = STREAM.replace("@DEFS@", _defs()).replace("@STATE@", _state()).replace("@CODE@", code)
    src = re.sub(r"#define (ODJI_\w+|RATE_\w+|BW5V2_\w+|RING_\w+) .*\n", lambda m: m[0] if "ODJI" in m[1] else "", src)
    assert _host(tmp_path, src).split() == ["ok"]
