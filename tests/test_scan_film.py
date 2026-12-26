# SPDX-License-Identifier: GPL-3.0-or-later
"""The bench tool n3_scan_film: its plan against a simulated LCD, that it cannot touch the LCD's timing, and its script. No hardware."""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

from test_wave4_lifecycle import _read, _run_sh

ROOT = Path(__file__).resolve().parents[1]
FILM = ROOT / "device/analog-sdr/film"
SCRIPT = _read("film/n3_scan_film.sh")
FAKE = """RUN_DIR=.; DISP_PID=./disp.pid; MENU_SESSION=./menu
start_lock_wait() { echo lock; }
start_lock_release() { echo unlock; }
disp_running() { [ -e running ]; }
daemon_running() { return 1; }
mark_is_ours() { [ -e "$1" ]; }
wait_glasses_stopped() { echo "ui stops for $cmd"; [ ! -e stuck ]; }
restore_glasses_ui() { echo ui >> did.txt; echo "ui starts"; }

cmd="$1"
echo "the launcher ran"
"""


def _film(tmp: Path, *files: str, film: str = "exit 0", args: str = "") -> list[str]:
    script = SCRIPT.replace("/data/dji/analog/n3_analog_launcher.sh", "./launcher.sh").replace("/data/local/tmp/odji/", "./")
    (tmp / "film.sh").write_text(script, newline="\n")
    (tmp / "launcher.sh").write_text(FAKE, newline="\n")
    (tmp / "n3_scan_film").write_text(f'#!/bin/sh\necho "film $*"\n{film}\n', newline="\n")
    for name in files:
        (tmp / name).write_text("x")
    run = _run_sh(f"chmod 755 n3_scan_film; sh ./film.sh {args}", tmp)
    assert not (tmp / "scan_film_part.sh").exists() and not (tmp / "disp.pid").exists()
    return run.stdout.decode().splitlines()


def test_plan(tmp_path: Path) -> None:
    cc = shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")
    if not cc:
        pytest.skip("no C compiler")
    exe = tmp_path / "plan.exe"
    subprocess.run([cc, "-O2", "-Wall", "-Wextra", "-Werror", "-o", str(exe), str(FILM / "test_n3_scan_plan.c"), "-lm"], check=True, timeout=120)
    assert subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=60).stdout.strip() == "scan plan: ok"


def test_it_never_touches_the_lcds_timing() -> None:
    code = re.sub(r"/\*.*?\*/", "", _read("film/n3_scan_film.c") + _read("film/n3_scan_plan.h"), flags=re.S)
    assert not re.findall(r"\bn3_\w+", re.sub(r'#include "[^"]*"', "", code))
    assert "ioctl" not in code and "/dev/mem" not in code and "timing" not in code


@pytest.mark.parametrize(("film", "said"), [("exit 0", "0"), ("kill -9 $$", "137")])
def test_the_ui_comes_back_after_the_film(tmp_path: Path, film: str, said: str) -> None:
    assert _film(tmp_path, film=film, args="2 4") == [
        "lock", "ui stops for scan-film", "film 2 4", f"SCANFILM exit {said}", "ui starts", "unlock"]


def test_the_ui_comes_back_when_nobody_reads_any_more(tmp_path: Path) -> None:
    """The PC's end of the ADB connection is gone: the next line would end the film, and then the script, with SIGPIPE."""
    _film(tmp_path, film="sleep 1\necho a line\necho a line\necho the film ends by itself >> did.txt", args="| head -n 1")
    assert (tmp_path / "did.txt").read_text().splitlines() == ["the film ends by itself", "ui"]


def test_no_film_beside_a_session_or_the_ui(tmp_path: Path) -> None:
    for i, (name, tail) in enumerate({"running": ["ERROR: Analog session already active", "unlock"],
                                      "menu": ["ERROR: Analog session already active", "unlock"],
                                      "stuck": ["ui stops for scan-film", "ERROR: dji_glasses did not stop in time", "ui starts", "unlock"]}.items()):
        tmp = tmp_path / str(i)
        tmp.mkdir()
        assert _film(tmp, name) == ["lock", *tail]


def test_the_script_fits_the_launcher() -> None:
    launcher = _read("n3_analog_launcher.sh")
    assert len(re.findall(r'^cmd="\$1"$', launcher, re.M)) == 1
    before = launcher[:launcher.index('\ncmd="$1"\n')]
    for name in ("start_lock_wait", "start_lock_release", "disp_running", "daemon_running", "mark_is_ours",
                 "wait_glasses_stopped", "restore_glasses_ui"):
        assert f"\n{name}() {{" in before and name in SCRIPT
    assert "\nMENU_SESSION=" in before and "\nDISP_PID=" in before


def test_it_is_not_in_the_bundle() -> None:
    assert not list((ROOT / "device/prebuilt").rglob("*scan_film*"))
    assert "scan_film" not in (ROOT / "device/analog-sdr/build_userspace.ps1").read_text(encoding="utf-8")
