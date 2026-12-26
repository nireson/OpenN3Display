# SPDX-License-Identifier: GPL-3.0-or-later
"""The renderer's log off its threads (n3_log_pipe.h, docs/ANALOG_RESEARCH.md section 51): DJI's display library writes a line to it from
inside the push, on the thread that draws ahead of the LCD's scan, and a write to /data can wait for the disk."""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _text(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8").replace("\r\n", "\n")


DISP, PIPE = _text("n3_analog_disp.c"), _text("n3_log_pipe.h")


@pytest.mark.skipif(sys.platform != "linux", reason="pipe2 and posix_spawn")
def test_a_slow_disk_holds_nobody_up(tmp_path: Path) -> None:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path / "t"
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Werror", str(ROOT / "test_n3_log_pipe.c"), "-lpthread", "-o", str(exe)], check=True, timeout=60)
    for way in ([], ["exit"]):
        log = tmp_path / f"log{len(way)}"
        done = subprocess.run([str(exe), str(log), *way], capture_output=True, text=True, timeout=60)
        assert done.returncode == 0, done.stdout + done.stderr
        time.sleep(1.5)
        lines = log.read_text().splitlines()
        assert lines[-2:] == ["the last line", "from the child"]
        assert [int(x.split()[1]) for x in lines if x.startswith("line ")] == list(range(200))
        full = [int(x.split()[1]) for x in lines if x.startswith("full ")]
        assert 1000 < len(full) < 9000 and full == list(range(len(full)))   # what did not fit is gone, nothing else


def test_the_library_starts_after_the_pipe() -> None:
    """Its threads print from hal_init on. Every way out has to write the last lines, and every process gets the file."""
    main = DISP[DISP.index("\nint main("):]
    assert main.index("setvbuf(stdout") < main.index("log_pipe_start();") < main.index("hal_init(devs)")
    assert "#define _exit(code) (log_pipe_end(), _exit(code))" in PIPE
    assert DISP.index('#include "n3_log_pipe.h"') < DISP.index("_exit(") and DISP.index('#include "n3_log_pipe.h"') < DISP.index('#include "n3_shm.h"')
    after = main[main.index("hal_init(devs)"):]
    after = after[:after.index("\n}\n")]
    assert not re.search(r"^\s*return|[^_]exit\(", after, re.M)
    for name in ("n3_buzzer.h", "n3_dvr.h", "n3_vdec.h"):
        assert re.findall(r"posix_spawn\([^,]+,[^,]+, ([A-Z_]+), NULL", _text(name)) == ["SPAWN_ACTIONS"], name
    assert "posix_spawn(" not in DISP
    assert "pipe2(ends, O_CLOEXEC | O_NONBLOCK)" in PIPE and "atexit(log_pipe_end)" in PIPE
    thread = PIPE[PIPE.index("static void *log_pipe_thread("):]
    assert thread.index("sched_setscheduler(0, SCHED_OTHER") < thread.index("c < 3") < thread.index("sched_setaffinity(0,") < thread.index("for (;;)")


def test_the_report_says_where_it_stood_still() -> None:
    out = _text("n3_scan_out.h")
    assert "slow_us=%u/%u/%u/%u" in out
    assert out.count("scan_took(&o->count, SCAN_IN_") == 5
    assert '" log_us=%u"' in DISP
