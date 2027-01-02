# SPDX-License-Identifier: GPL-3.0-or-later
"""The opt-in file exp_usb_async: the launcher passes --usb-async to the receiver, and nothing a file can hold may stop a
start. The launcher's own functions run in a real POSIX shell; what they pass goes through the receiver's own option
parser (n3_usb_async.h), so the two cannot disagree. No hardware."""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

from test_wave4_lifecycle import ROOT, _func, _read, _run_sh

SRC = _read("n3_analog_launcher.sh")
SDR = ROOT / "sdr"
FUNCS = (_func(SRC, "usb_async_args") if "usb_async_args() {" in SRC else "") + _func(
    SRC, "start_daemon_and_tune").replace("/system/bin/sh", "sh")

START = r"""
set -u
RUN_DIR=.; DAEMON_BIN=./daemon; RX_PID=
daemon_running() { p="$(cat ./sdr_daemon.pid 2>/dev/null)"; [ -n "$p" ] && kill -0 "$p" 2>/dev/null; }
daemon_has_ready_marker() { return 0; }
""" + FUNCS + r"""
start_daemon_and_tune "$1" R 5 5806
i=0; while [ ! -e ./args ] && [ "$i" -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -z "$RX_PID" ] || wait "$RX_PID"
"""

OFF: list[str] = []
PLAIN = ["--usb-async"]
WARNING = "WARN: exp_usb_async"


def _start(tmp: Path, how: str = "fg") -> tuple[list[str], str]:
    """The arguments the receiver was started with, and what the launcher said."""
    (tmp / "daemon").write_bytes(b'#!/bin/sh\nfor a in "$@"; do printf "%s\\n" "$a"; done > ./args.tmp\n'
                                 b": > ./sdr_daemon.ready\nmv ./args.tmp ./args\nsleep 0.3\n")
    (tmp / "daemon").chmod(0o755)
    res = _run_sh(START, tmp, how)
    assert res.returncode == 0, res.stderr
    assert (tmp / "analog.cmd").read_text() == "set-mode analog band R ch 5 freq 5806\n"  # the start went on
    return (tmp / "args").read_text().split("\n")[:-1], (res.stdout + res.stderr).decode(errors="replace")


@pytest.mark.parametrize("how", ["bg", "fg", "again", "resume"])
def test_without_the_file_nothing_changes(tmp_path: Path, how: str) -> None:
    args, said = _start(tmp_path, how)
    assert args == (["--resume"] if how == "resume" else OFF)
    assert "usb" not in said.lower()


@pytest.mark.parametrize("how", ["bg", "fg", "again", "resume"])
def test_every_start_passes_the_option(tmp_path: Path, how: str) -> None:
    (tmp_path / "exp_usb_async").write_bytes(b"chunk=16384 depth=4\n")
    args, said = _start(tmp_path, how)
    assert args == (["--resume"] if how == "resume" else []) + [
        "--usb-async", "--usb-async-chunk", "16384", "--usb-async-depth", "4"]
    assert WARNING not in said and "--usb-async-chunk 16384" in said


GOOD = {
    b"": PLAIN,
    b"\n": PLAIN,
    b" \t\r\n\n": PLAIN,
    b"chunk=1024": ["--usb-async", "--usb-async-chunk", "1024"],
    b"chunk=65536\r\n": ["--usb-async", "--usb-async-chunk", "65536"],
    b"depth=1": ["--usb-async", "--usb-async-depth", "1"],
    b"depth=32\n": ["--usb-async", "--usb-async-depth", "32"],
    b"depth=8\r\nchunk=8192": ["--usb-async", "--usb-async-chunk", "8192", "--usb-async-depth", "8"],
    b"chunk=8192".ljust(128): ["--usb-async", "--usb-async-chunk", "8192"],
}
BAD = [
    b"1", b"on", b"8192 8", b"chunk", b"chunk=", b"chunk= 8192", b"chunk =8192", b"Chunk=8192", b"chunk=8192,depth=4",
    b"chunk=0", b"chunk=1023", b"chunk=1025", b"chunk=512", b"chunk=66560", b"chunk=131072", b"chunk=08192", b"chunk=+8192",
    b"chunk=-8192", b"chunk=0x2000", b"chunk=8k", b"chunk=8192.0", b"chunk=99999999999999999999", b"chunk=4294975488",
    b"chunk=18446744073709559808", b"depth=0", b"depth=00", b"depth=33", b"depth=-1", b"depth=4294967297", b"depth=4 5",
    b"chunk=1024 chunk=65536", b"chunk=8192 chunk=8192", b"depth=4\ndepth=5", b"chunk= chunk=8192", b"chunk=8192 depth=99",
    b"chunk=8192;touch pwned", b"chunk=$(touch pwned)", b"$(touch pwned)", b"`touch pwned`", b"chunk=8192 && touch pwned",
    b"*", b"chunk=*", b"[a-z]*", b"?", b"--usb-async-chunk 8192", b"--help", b"--version", b"--scan-once", b"-n", b"\\",
    b"chunk=81\x0092", b"\x00", b"chunk=8192\x00", b"chunk=81\r92", b"chunk=8192\x0b", b"\xef\xbb\xbfchunk=8192",
    b"\xff\xfec\x00h\x00", "chunk=８192".encode(), "chunk=8192\u00a0".encode(), b"# chunk=8192", b"'chunk=8192'", b"chunk=a[0]",
    b"chunk=8192".ljust(129), b"chunk=8192".ljust(129, b"\n"), b"chunk=8192" + b"\n" * 300 + b"garbage", b"1" * 1_000_000,
]


@pytest.mark.parametrize("text", GOOD, ids=repr)
def test_values_that_are_understood(tmp_path: Path, text: bytes) -> None:
    (tmp_path / "exp_usb_async").write_bytes(text)
    args, said = _start(tmp_path)
    assert args == GOOD[text] and WARNING not in said


def test_whatever_is_not_understood_gives_the_defaults(tmp_path: Path) -> None:
    """One shell for all of them: the function itself, as start_daemon_and_tune calls it."""
    for i, text in enumerate(BAD):
        (tmp_path / f"{i}").mkdir()
        (tmp_path / f"{i}" / "exp_usb_async").write_bytes(text)
    res = _run_sh("set -u\n" + FUNCS + r"""
i=0
while [ -d "./$i" ]; do
    RUN_DIR="./$i"
    out="$(usb_async_args 2>"./$i/err")"
    printf '%s|%s|%s\n' "$?" "$out" "$(grep -c '^WARN: exp_usb_async' "./$i/err")"
    i=$((i + 1))
done
""", tmp_path)
    got = res.stdout.decode().splitlines()
    assert len(got) == len(BAD), res.stderr
    assert [(BAD[i][:60], line) for i, line in enumerate(got) if line != "0|--usb-async|1"] == []
    assert list(tmp_path.rglob("pwned")) == []


@pytest.mark.parametrize("text", [b"chunk=8192;touch pwned", b"*", b"--help"], ids=repr)
def test_a_start_with_a_hostile_file_goes_on(tmp_path: Path, text: bytes) -> None:
    (tmp_path / "exp_usb_async").write_bytes(text)
    for how in ("fg", "bg"):
        (tmp_path / "args").unlink(missing_ok=True)
        (tmp_path / "analog.cmd").unlink(missing_ok=True)
        args, said = _start(tmp_path, how)
        assert args == PLAIN and said.count(WARNING) == 1 and "ERROR" not in said
    assert not (tmp_path / "pwned").exists()


def test_a_folder_in_place_of_the_file(tmp_path: Path) -> None:
    (tmp_path / "exp_usb_async").mkdir()
    args, said = _start(tmp_path)
    assert args == PLAIN and WARNING in said


def test_a_file_that_cannot_be_read(tmp_path: Path) -> None:
    """SELinux can refuse the read although the file is seen: dd fails then."""
    (tmp_path / "exp_usb_async").write_bytes(b"chunk=16384")
    res = _run_sh("set -u\nRUN_DIR=.\ndd() { return 1; }\n" + _func(SRC, "usb_async_args") + "usb_async_args\n", tmp_path)
    assert res.stdout == b"--usb-async\n" and WARNING.encode() in res.stderr


def test_the_shell_keeps_its_file_name_patterns(tmp_path: Path) -> None:
    (tmp_path / "exp_usb_async").write_bytes(b"chunk=8192")
    res = _run_sh("set -u\nRUN_DIR=.\n" + FUNCS + 'x="$(usb_async_args)"\nset -- ./exp_*\necho "$1"\n', tmp_path)
    assert res.stdout == b"./exp_usb_async\n", res.stderr


PARSER = r"""
#include <stdio.h>
#include "n3_usb_async.h"
int main(int argc, char **argv)
{
    struct usb_async_config c; const char *why = "";
    usb_async_config_init(&c);
    const int n = n3_ua_options(argc, argv, &c, &why);
    printf("%d %u %u %u\n", n, c.enabled, c.chunk, c.depth);
    return 0;
}
"""


def test_the_receiver_takes_what_the_launcher_passes(tmp_path: Path) -> None:
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        pytest.skip("Host C compiler unavailable")
    (tmp_path / "p.c").write_text(PARSER, encoding="utf-8")
    exe = tmp_path / "p.exe"
    subprocess.run([cc, "-Wall", "-I", str(SDR), str(tmp_path / "p.c"), str(SDR / "usb_async.c"), str(SDR / "usb_bulk.c"),
                    "-o", str(exe)], check=True, timeout=90)
    chunks = [0, 1, 1023, 1024, 1025, 2048, 8192, 16384, 65535, 65536, 65537, 66560, 99999]
    depths = [0, 1, 2, 8, 31, 32, 33, 99]
    texts = [f"chunk={c} depth={d}" for c in chunks for d in depths]
    for i, t in enumerate(texts):
        (tmp_path / f"{i}").mkdir()
        (tmp_path / f"{i}" / "exp_usb_async").write_text(t)
    res = _run_sh("set -u\n" + FUNCS + r"""
i=0
while [ -d "./$i" ]; do
    RUN_DIR="./$i"
    ./p.exe $(usb_async_args 2>/dev/null)
    i=$((i + 1))
done
""", tmp_path)
    got = res.stdout.decode().split("\n")[:-1]
    assert len(got) == len(texts), res.stderr
    for t, line in zip(texts, (g.strip() for g in got)):
        c, d = (int(w.split("=")[1]) for w in t.split())
        ok = 1024 <= c <= 65536 and c % 1024 == 0 and 1 <= d <= 32
        assert line == (f"3 1 {c} {d}" if ok else "1 1 8192 8"), t


def test_the_limits_are_the_receivers() -> None:
    header = (SDR / "usb_async.h").read_text(encoding="utf-8")
    for name in ("MIN_CHUNK     1024u", "MAX_CHUNK     65536u", "MIN_DEPTH     1u", "MAX_DEPTH     32u"):
        assert name in header
    assert "#define N3_UA_PACKET    1024u" in (SDR / "n3_usb_async.h").read_text(encoding="utf-8")


def test_only_the_goggles_folder_is_looked_at() -> None:
    assert '"$RUN_DIR/exp_usb_async"' in _func(SRC, "usb_async_args")
    assert SRC.count("exp_usb_async") >= 2 and SRC.count("$(usb_async_args)") == 1
