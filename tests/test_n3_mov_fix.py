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
        assert _fix(tool, other) == "-2"  # no index: not finished, and certainly not saved
        assert other.read_bytes() == data


def test_filler_without_a_picture_is_never_saved(tool: Path, tmp_path: Path) -> None:
    """Independently decode a real MOV before and after replacing only its coded slice."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        pytest.skip("FFmpeg unavailable")
    encoders = subprocess.run([ffmpeg, "-v", "error", "-encoders"], check=True, capture_output=True, timeout=30)
    if b" libx264 " not in encoders.stdout:
        pytest.skip("FFmpeg lacks libx264")
    path = tmp_path / "one.mov"
    subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x120:rate=30",
                    "-frames:v", "1", "-an", "-c:v", "libx264", "-movflags", "+faststart", str(path)],
                   check=True, timeout=30)

    def frames() -> int:
        run = subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-i", str(path), "-map", "0:v:0",
                              "-f", "framemd5", "-"], capture_output=True, timeout=30)
        return sum(bool(row and not row.startswith(b"#")) for row in run.stdout.splitlines())

    assert frames() == 1 and _fix(tool, path) in {"0", "1"}
    data = bytearray(path.read_bytes())
    pos = data.index(b"mdat") + 4
    assert int.from_bytes(data[pos - 8:pos - 4], "big") == len(data) - pos + 8
    replaced = False
    while pos < len(data):
        length = int.from_bytes(data[pos:pos + 4], "big")
        pos += 4
        assert 1 < length <= len(data) - pos
        if data[pos] & 31 in (1, 5):
            data[pos:pos + length] = b"\x0c" + b"\xff" * (length - 2) + b"\x80"
            replaced = True
        pos += length
    assert replaced
    path.write_bytes(data)
    assert frames() == 0
    assert _fix(tool, path) == "-3"
    assert path.read_bytes() == data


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
