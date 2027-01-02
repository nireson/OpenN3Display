# SPDX-License-Identifier: GPL-3.0-or-later
"""CMD_BENCH_TX of the AP hook reads the capture ring and nothing outside the memory window the hook has mapped.

The command exists in bench builds only (ODJI_BENCH_CMDS). Its code is compiled here from s2_ap_hook.c. Host only."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

HOOK = (Path(__file__).resolve().parents[1] / "device" / "analog-sdr" / "s2_ap_hook.c").read_text(encoding="utf-8")


def _define(name: str, last: bool = False) -> str:
    found = re.findall(rf"^#define {name}\s+.*$", HOOK, re.M)
    assert found, name
    return found[-1 if last else 0]


def _case() -> str:
    at = HOOK.index("        case CMD_BENCH_TX: {")
    return HOOK[at:HOOK.index("        case CMD_IQ_ARM_ONLY: {", at)]


HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(c) do { if (!(c)) { printf("ring %d, src 0x%08x total 0x%08x, line %d: %s\n", ring, a1, a0, __LINE__, #c); exit(1); } } while (0)
@DEFINES@
struct req { uint32_t a0, a1; };
static int ring, headers, errors, sends;
static uint32_t a0, a1, said_status, said_len, from, sent;
static const uint32_t DST[4] = { IQ_DUMP_DST, IQ_BW5_DST, IQ_BW5X4_DST, 0x733f0000u }, MAX[4] = { IQ_DUMP_MAX, IQ_BW5_MAX, IQ_BW5X4_MAX, 0x20000u };
static uint32_t iq_ring_base(void) { return DST[ring]; }
static uint32_t iq_ring_max(void) { return MAX[ring]; }
static uint32_t XTASK_GET_TICK(void) { return 1234u; }
static int send_rsp(void *dev, uint32_t cmd, uint32_t status, const void *payload, uint32_t len)
{
    CHECK(dev && cmd == CMD_BENCH_TX);
    said_status = status; said_len = len;
    if (payload) { CHECK(len == 4u && *(const uint32_t *)payload == status); errors++; } else headers++;
    return 0;
}
static int usb_send_all(void *dev, const uint8_t *src, uint32_t len)
{
    CHECK(dev);
    if (!sends++) from = (uint32_t)(uintptr_t)src;
    else CHECK((uint32_t)(uintptr_t)src == from + sent);      /* goes on where it stopped */
    sent += len;
    return 0;
}
static void run(uint32_t total, uint32_t src)
{
    struct req r = { total, src }, *req = &r;
    void *opened = &r;
    a0 = total; a1 = src;
    headers = errors = sends = 0; from = sent = 0u;
    switch (CMD_BENCH_TX) {
@CASE@
    }
}
int main(void)
{
    for (ring = 0; ring < 4; ring++) {
        const uint32_t lo = DST[ring];                         /* ring 3 does not exist: it leaves the window */
        const uint32_t hi = lo + MAX[ring] > 0x73400000u ? 0x73400000u : lo + MAX[ring];
        const uint32_t srcs[] = { 0u, 1u, lo - 4096u, lo - 1u, lo, lo + 1u, lo + 4096u, hi - 4096u, hi - 1u, hi, hi + 1u, 0x73000000u,
                                  0x733fffffu, 0x73400000u, 0x73400001u, 0x7fffffffu, 0x80000000u, 0xfffffff0u, 0xffffffffu };
        const uint32_t lens[] = { 0u, 1u, 16u, 4095u, 4096u, 4097u, hi - lo - 1u, hi - lo, hi - lo + 1u, 0x00100000u, 0x00400000u,
                                  0x7fffffffu, 0x80000000u, 0u - lo, 0u - hi, 0xfffff000u, 0xffffffffu };
        for (unsigned s = 0; s < sizeof srcs / sizeof *srcs; s++) for (unsigned l = 0; l < sizeof lens / sizeof *lens; l++) {
            const uint64_t src = srcs[s] ? srcs[s] : lo;
            const int inside = src >= lo && src < hi;
            const uint64_t total = lens[l] ? lens[l] : (inside ? hi - src : 1u);   /* 0: all there is */
            run(lens[l], srcs[s]);
            if (inside && src + total <= hi) {
                CHECK(headers == 1 && !errors && said_status == 1234u && said_len == total);
                CHECK(from == src && sent == total);
            } else {
                CHECK(errors == 1 && !headers && !sends && said_status == 0xe0000002u);
            }
        }
    }
    puts("bench reads ok");
    return 0;
}
"""


def test_reads_stay_inside_the_ring_and_the_window(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    names = ("CMD_BENCH_TX", "IQ_BW5_DST", "IQ_BW5_MAX", "IQ_BW5X4_DST", "IQ_BW5X4_MAX", "SHARERAM_MPU_BASE", "SHARERAM_MPU_END")
    defines = "\n".join([_define(n) for n in names] + [_define(n, last=True) for n in ("IQ_DUMP_DST", "IQ_DUMP_MAX")])
    source, exe = tmp_path / "bench.c", tmp_path / "bench.exe"
    source.write_text(HARNESS.replace("@DEFINES@", defines).replace("@CASE@", _case()), encoding="utf-8")
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", *os.environ.get("N3_TEST_CFLAGS", "").split(), str(source), "-o", str(exe)],
                   check=True, timeout=120)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0 and "bench reads ok" in run.stdout, run.stdout + run.stderr


def test_the_window_is_the_one_the_hook_maps() -> None:
    mapper = HOOK[HOOK.index("static void map_shareram_mpu_r12(void)"):]
    mapper = mapper[:mapper.index("\n}\n")]
    assert "REG32(MPU_RBAR) = SHARERAM_MPU_BASE | 0x10u | 12u;" in mapper
    size = (int(re.search(r"MPU_RASR\) = (0x[0-9a-f]+)u", mapper)[1], 16) >> 1) & 31
    assert 2 ** (size + 1) == 0x00400000
    assert _define("SHARERAM_MPU_BASE").split()[2] == "0x73000000u"
    assert "(SHARERAM_MPU_BASE + 0x00400000u)" in _define("SHARERAM_MPU_END")


def test_the_shipped_hook_has_no_bench_commands() -> None:
    at = HOOK.index("#define ODJI_BENCH_CMDS")
    guard = HOOK.rindex("#if", 0, at)
    assert HOOK[guard:].startswith("#if !defined(ENABLE_CP_OFFLOAD) || defined(TARGET_G3_1400)\n") and "#endif" not in HOOK[guard:at]
    before = HOOK[:HOOK.index("case CMD_BENCH_TX: {")].rstrip().splitlines()[-1]
    assert before == "#ifdef ODJI_BENCH_CMDS"
