# SPDX-License-Identifier: GPL-3.0-or-later
"""exp_di_par: the deinterlacer rows of a strip (cvbs_render_native_rows) go through parfor_dispatch.

render_native_timed and native_slice are compiled verbatim with the real decoder and the signals of
test_cvbs_quality.c. Whatever order and size of row batches the pool uses, the picture must be the one a single
call gives, no row outside the strip may be written, and without the flag file the pool must not be used."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
CVBS = ROOT / "sdr" / "cvbs"
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8").replace("\r\n", "\n")

HARNESS = r'''
#include "quality.c"
typedef unsigned int u32; typedef unsigned long long u64;
#define SHM3_MAX_W ((u32)CVBS_W)
static u64 now_us(void) { return 0; }
static u64 g_di_us_acc;
static const cvbs_t *g_cv;
static int g_di_par, calls, style;
static void parfor_dispatch(int n, cvbs_slice_fn fn, void *ctx)
{
    calls++;
    if (style == 0) { parfor_reversed(n, fn, ctx); return; }          /* fixed thirds (DUAL) */
    for (int y = (n - 1) / 4 * 4; y >= 0; y -= 4)                     /* batches of four, last first (QUAD) */
        fn(y, y + 4 < n ? y + 4 : n, (y / 4) % 3, ctx);
}
@DAEMON@
static uint8_t want[NAT_B + YR], got[NAT_B + YR];
static int fields, bad, wrong_calls;
static void cb(const cvbs_t *d, int idx, void *ctx)
{
    (void)idx; (void)ctx;
    int rows, fh, full;
    g_cv = d;
    cvbs_native_geometry(d, &rows, &fh, &full);
    const int cut[] = { 0, rows / 4 - 1, rows / 2 - 1, rows * 3 / 4 - 1, rows };
    const size_t rb = 2u * CVBS_W;
    if (!cvbs_is_yuv(d) || rows < 200 || (size_t)rows * rb > NAT_B) { bad++; return; }
    memset(want, 0x5a, sizeof want);
    cvbs_render_native_rows(d, (uint32_t *)want, CVBS_W, 0, rows);
    for (int on = 0; on < 2; on++)
        for (style = 0; style < 2; style++) {
            memset(got, 0x5a, sizeof got);
            g_di_par = on;
            calls = 0;
            for (int s = 0; s < 4; s++) {
                render_native_timed((u32 *)got, cut[s], cut[s + 1]);
                for (size_t k = (size_t)cut[s + 1] * rb; k < sizeof got; k++) bad += got[k] != 0x5a;
            }
            render_native_timed((u32 *)got, rows, rows);              /* nothing left: no job */
            bad += memcmp(want, got, sizeof got) != 0;
            wrong_calls += calls != (on ? 4 : 0);
        }
    fields++;
}
int main(void)
{
    for (int i = 0; i < 6; i++) {
        const hcase_t *h = &HCASE[i];
        gen_t g = { q_std(h->pal), 15.36e6, h->cnr, q_att(h->scene), 0, h->scene };
        g_hc = h;
        g_cfg_fix = h_cfg;
        bars = BARS_LOW;
        g_seed = 4242u + (unsigned)h->scene;
        @RUN@
    }
    printf("%d %d %d\n", fields, bad, wrong_calls);
    return 0;
}
'''


def _func(sig: str) -> str:
    a = DAEMON.index(sig)
    return DAEMON[a:DAEMON.index("\n}\n", a) + 3]


def test_any_split_gives_the_same_picture_and_the_flag_is_needed(tmp_path: Path) -> None:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    a = DAEMON.index("typedef struct { u32 *dst; int r0; } native_job_t;")
    daemon = DAEMON[a:DAEMON.index("static void render_native_timed", a)]
    code = HARNESS.replace("@DAEMON@", daemon + _func("static void render_native_timed(u32 *dst, int r0, int r1)"))
    code = code.replace("@RUN@", "run(&g, (long)(0.25 * g.fs), cb, 0);")
    quality = (CVBS / "test_cvbs_quality.c").read_text(encoding="utf-8")
    assert quality.count("int main(int argc, char **argv)") == 1
    (tmp_path / "quality.c").write_text(quality.replace("int main(int argc", "int quality_main(int argc"), encoding="utf-8")
    src, exe = tmp_path / "di_par.c", tmp_path / "di_par.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-w", "-I", str(CVBS), str(src),
                    *[str(CVBS / f"{n}.c") for n in ("cvbs", "cvbs_sync", "cvbs_line", "cvbs_field", "cvbs_yuv")],
                    "-lm", "-o", str(exe)], check=True, timeout=240)
    out = subprocess.run([str(exe)], check=True, timeout=240, capture_output=True, text=True).stdout
    fields, bad, wrong_calls = (int(v) for v in out.split()[-3:])
    assert fields > 40 and bad == 0 and wrong_calls == 0, out


def test_flag_is_off_by_default_and_read_before_the_threads_start() -> None:
    assert '#define PATH_EXP_DI_PAR        ODJI_DIR "/exp_di_par"' in DAEMON
    assert re.search(r"^static int g_di_par\s*= 0;", DAEMON, re.M)
    main = _func("int c_main(")
    assert main.index("g_di_par = path_exists(PATH_EXP_DI_PAR) ? 1 : 0;") < main.index("spawn_worker_thread(par_helper_0")
    assert len(re.findall(r"\bg_di_par = ", DAEMON)) == 1    # fixed for a run: no command changes it
