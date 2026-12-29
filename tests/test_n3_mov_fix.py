# SPDX-License-Identifier: GPL-3.0-or-later
"""n3_mov_fix.h, which gives a clip of DJI's recorder its right speed, compiled for this host. No hardware."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SDR = ROOT / "device/analog-sdr"


@pytest.fixture(scope="module")
def tool(tmp_path_factory: pytest.TempPathFactory) -> Path:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path_factory.mktemp("mov_fix") / "test_n3_mov_fix.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()  # CI adds ASan + UBSan here
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", *extra, "-I", str(SDR),
                    str(ROOT / "tests/test_n3_mov_fix.c"), "-o", str(exe)], check=True, timeout=120)
    return exe


def _fix(tool: Path, path: Path) -> str:
    return subprocess.run([str(tool), str(path), "1000"], check=True, capture_output=True, text=True, timeout=30).stdout.strip()


def test_clips_built_in_memory(tool: Path) -> None:
    run = subprocess.run([str(tool)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0 and "ALL PASS" in run.stdout, run.stdout + run.stderr


def test_real_files(tool: Path, tmp_path: Path) -> None:
    assert _fix(tool, tmp_path / "missing.mov") == "-1"
    assert _fix(tool, tmp_path) == "-1"
    other = tmp_path / "other.mov"
    for data in (b"", b"x" * 50, b"\0\0\0\x08free" * 100):
        other.write_bytes(data)
        assert _fix(tool, other) == "0"
        assert other.read_bytes() == data


def test_it_says_why_there_is_no_clip(tool: Path, tmp_path: Path) -> None:
    """n3_djirec.h logs errno; closing the file must not wipe it."""
    for path, why in ((tmp_path / "missing.mov", "ENOENT"), (tmp_path, "other")):
        run = subprocess.run([str(tool), str(path), "1000"], check=True, capture_output=True, text=True, timeout=30)
        assert (run.stdout.strip(), run.stderr.strip()) == ("-1", why)


def test_a_link_is_not_followed(tool: Path, tmp_path: Path) -> None:
    (tmp_path / "clip.mov").write_bytes(b"x" * 200)
    try:
        (tmp_path / "link.mov").symlink_to(tmp_path / "clip.mov")
    except OSError:
        pytest.skip("this account cannot create links")
    if os.name == "nt":
        pytest.skip("Windows has no O_NOFOLLOW")
    assert _fix(tool, tmp_path / "link.mov") == "-1"


def test_it_is_our_own_code_only() -> None:
    source = (SDR / "n3_mov_fix.h").read_text(encoding="utf-8")
    assert source.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")
    assert not re.findall(r'#include "', source)
