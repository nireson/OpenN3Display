# SPDX-License-Identifier: GPL-3.0-or-later
"""The bench tool n3_lcd_film: its script gives the LCD's 60 Hz and DJI's UI back however the film ends, and nothing of it is in
the bundle. The changes themselves are tested in test_n3_lcd.c. Nothing touches hardware."""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from test_wave4_lifecycle import _read, _run_sh

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = _read("film/n3_lcd_film.sh")
FAKE = """RUN_DIR=.; DISP_PID=./disp.pid; DISP_BIN=./disp; MENU_SESSION=./menu
start_lock_wait() { echo lock; }
start_lock_release() { echo unlock; }
disp_running() { [ -e running ]; }
daemon_running() { return 1; }
mark_is_ours() { [ -e "$1" ]; }
disp_can_restore() { [ ! -e old ]; }
wait_glasses_stopped() { echo "ui stops for $cmd"; [ ! -e stuck ]; }
lcd_restore() { echo restored >> did.txt; echo "restore after $(cat "$DISP_PID")" | sed 's/[0-9][0-9]*/PID/'; }
restore_glasses_ui() { echo ui >> did.txt; echo "ui starts"; }

cmd="$1"
echo "the launcher ran"
"""


def _film(tmp: Path, *files: str, film: str = "exit 0", args: str = "") -> list[str]:
    script = SCRIPT.replace("/data/dji/analog/n3_analog_launcher.sh", "./launcher.sh").replace("/data/local/tmp/odji/", "./")
    (tmp / "film.sh").write_text(script, newline="\n")
    (tmp / "launcher.sh").write_text(FAKE, newline="\n")
    (tmp / "n3_lcd_film").write_text(f'#!/bin/sh\necho "film $*"\n{film}\n', newline="\n")
    for name in files:
        (tmp / name).write_text("x")
    run = _run_sh(f"chmod 755 n3_lcd_film; sh ./film.sh {args}", tmp)
    assert not (tmp / "lcd_film_part.sh").exists()
    return run.stdout.decode().splitlines()


@pytest.mark.parametrize(("film", "said"), [("exit 0", "0"), ("kill -9 $$", "137")])
def test_the_ui_and_60_hz_come_back_after_the_film(tmp_path: Path, film: str, said: str) -> None:
    assert _film(tmp_path, film=film, args="8 4000") == [
        "lock", "ui stops for lcd-film", "film 8 4000", f"LCDFILM exit {said}", "restore after PID", "ui starts", "unlock"]


def test_the_ui_and_60_hz_come_back_when_nobody_reads_any_more(tmp_path: Path) -> None:
    """The PC's end of the ADB connection is gone: the next line would end the film, and then the script, with SIGPIPE."""
    _film(tmp_path, film="sleep 1\necho a line\necho a line\necho the film ends by itself >> did.txt", args="| head -n 1")
    assert (tmp_path / "did.txt").read_text().splitlines() == ["the film ends by itself", "restored", "ui"]


def test_no_film_beside_a_session_or_the_ui(tmp_path: Path) -> None:
    for i, (name, tail) in enumerate({"running": ["ERROR: Analog session already active", "unlock"],
                                      "menu": ["ERROR: Analog session already active", "unlock"],
                                      "old": ["ERROR: ./disp has no --lcd-restore: update Analog first", "unlock"],
                                      "stuck": ["ui stops for lcd-film", "ERROR: dji_glasses did not stop in time", "ui starts", "unlock"]}.items()):
        tmp = tmp_path / str(i)
        tmp.mkdir()
        assert _film(tmp, name) == ["lock", *tail]


def test_the_film_fits_the_launcher_and_is_not_in_the_bundle() -> None:
    launcher = _read("n3_analog_launcher.sh")
    assert len(re.findall(r'^cmd="\$1"$', launcher, re.M)) == 1
    before = launcher[:launcher.index('\ncmd="$1"\n')]
    for name in ("start_lock_wait", "start_lock_release", "disp_running", "daemon_running", "mark_is_ours", "disp_can_restore",
                 "wait_glasses_stopped", "lcd_restore", "restore_glasses_ui"):
        assert f"\n{name}() {{" in before and name in SCRIPT
    assert "\nMENU_SESSION=" in before and "\nDISP_PID=" in before
    assert not list((ROOT / "device/prebuilt").rglob("*lcd_film*"))
    for manifest in (ROOT / "device/prebuilt").rglob("SHA256SUMS.txt"):
        assert "lcd_film" not in manifest.read_text(encoding="utf-8")
    assert "lcd_film" not in (ROOT / "device/analog-sdr/build_userspace.ps1").read_text(encoding="utf-8")
