# SPDX-License-Identifier: GPL-3.0-or-later
"""Weak-signal lock and the real-time limits of the decoder threads (docs/ANALOG_RESEARCH.md §24)."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

SDR = Path(__file__).resolve().parents[1] / "device" / "analog-sdr" / "sdr"
DAEMON = SDR.parent / "s2_sdr_daemon_n3.c"


@pytest.mark.parametrize("suite,sources", [
    ("rt_budget", ["test_n3_rt_budget.c"]),
    ("cvbs_weak", [f"cvbs/{n}.c" for n in ("test_cvbs_weak", "cvbs", "cvbs_line", "cvbs_field", "cvbs_yuv")]),
])
def test_native(tmp_path: Path, suite: str, sources: list[str]) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path / f"{suite}.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    subprocess.run([compiler, "-O3", *extra, *[SDR / s for s in sources], "-lm", "-o", exe], check=True, timeout=90)
    out = subprocess.run([exe], cwd=tmp_path, capture_output=True, text=True, timeout=180)
    assert out.returncode == 0, out.stdout + out.stderr


def _body(src: str, name: str) -> str:
    start = re.search(rf"^static void {name}\([^;]*?\)\n\{{", src, re.M)
    assert start, name
    return src[start.start():src.index("\n}\n", start.start())]


def test_helpers_sleep_between_jobs() -> None:
    """A spinning FIFO 30 thread keeps DJI's services off its core."""
    src = DAEMON.read_text(encoding="utf-8")
    helper = _body(src, "par_helper_loop")
    assert "yield" not in helper and "cntvct" not in helper
    assert "futex_wait(&g_par_kick[id], seen)" in helper
    assert "g_par_hot" not in src


def test_decoder_threads_have_a_real_time_budget() -> None:
    src = DAEMON.read_text(encoding="utf-8")
    for name in ("par_helper_loop", "demod_worker_main"):
        body = _body(src, name)
        loop = body.index("for (;;) {")
        start = {"par_helper_loop": "n3_rt_budget_start(&rb, now_us(), thread_cpu_us());",
                 "demod_worker_main": "else          n3_rt_budget_start_cap(&rb, now_us(), thread_cpu_us(), N3_RT_DEC_DRAIN_PCT, N3_RT_DEC_FULL_US);"}
        assert start[name] in body[:loop], name
        # First thing in the loop, so no `continue` can skip it.
        assert body[loop:].split("\n")[1].strip().startswith("rt_check("), name
    assert " rtdrop=" in src
    # exp_old_rt: the limits of before for a comparison; off unless the file is there, read before the threads start
    assert "if (g_old_rt) n3_rt_budget_start(&rb, now_us(), thread_cpu_us());" in _body(src, "demod_worker_main")
    assert "static int g_old_rt        = 0;" in src and src.count("g_old_rt = path_exists(PATH_EXP_OLD_RT) ? 1 : 0;") == 1
    assert src.index("g_old_rt = path_exists(") < src.index("spawn_worker_thread(par_helper_0")
    # per thread in [perf]: each one has its own slot
    for name, slot in (("demod_worker_main", "N3_RT_DEC"), ("par_helper_loop", "N3_RT_HELP0 + id"), ("iq_demod_main", "N3_RT_IQ")):
        body = _body(src, name)
        assert f"rb.id = {slot};" in body[:body.index("for (;;) {")], name
    check = _body(src, "rt_check")
    assert "g_rt_cpu_us[b->id]" in check and "g_rt_drops_of[b->id]" in check
