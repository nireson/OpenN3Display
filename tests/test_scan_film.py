# SPDX-License-Identifier: GPL-3.0-or-later
"""The bench tool n3_scan_film: its plan against a simulated LCD, that it cannot touch the LCD's timing, and its script. No hardware."""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

from test_lcd_film import ROOT, _film
from test_wave4_lifecycle import _read

FILM = ROOT / "device/analog-sdr/film"


def test_plan(tmp_path: Path) -> None:
    cc = shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")
    if not cc:
        pytest.skip("no C compiler")
    exe = tmp_path / "plan.exe"
    subprocess.run([cc, "-O2", "-Wall", "-Wextra", "-Werror", "-o", str(exe), str(FILM / "test_n3_scan_plan.c"), "-lm"], check=True, timeout=120)
    assert subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=60).stdout.strip() == "scan plan: ok"


def test_it_never_touches_the_lcds_timing() -> None:
    """n3_lcd_restore.h brings the code that can: nothing of it may be called but the lock."""
    code = re.sub(r"/\*.*?\*/", "", _read("film/n3_scan_film.c") + _read("film/n3_scan_plan.h"), flags=re.S)
    assert set(re.findall(r"\bn3_\w+", re.sub(r'#include "[^"]*"', "", code))) == {"n3_lcd_lock_file"}
    assert set(re.findall(r"\bN3_\w+", code)) == {"N3_LCD_MARK_PATH", "N3_SCAN_PLAN_H"}
    assert "ioctl" not in code and "/dev/mem" not in code and "timing" not in code


def test_the_script_runs_it_and_gives_the_ui_back(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    script = _read("film/n3_lcd_film.sh")
    assert 'FILM="$(dirname "$0")/${N3_FILM:-n3_lcd_film}"' in script
    (tmp_path / "n3_scan_film").write_text('#!/bin/sh\necho "scan $*"\n', newline="\n")
    (tmp_path / "n3_scan_film").chmod(0o755)
    monkeypatch.setenv("N3_FILM", "n3_scan_film")
    assert _film(tmp_path, args="2 4") == ["lock", "ui stops for lcd-film", "scan 2 4", "LCDFILM exit 0", "restore after PID", "ui starts", "unlock"]


def test_it_is_not_in_the_bundle() -> None:
    assert not list((ROOT / "device/prebuilt").rglob("*scan_film*"))
    assert "scan_film" not in (ROOT / "device/analog-sdr/build_userspace.ps1").read_text(encoding="utf-8")
