# SPDX-License-Identifier: GPL-3.0-or-later
"""The goggles' grep (toybox 0.7.6-android) never matches when it gets two -e patterns.

Tried on an N3, 2026-12-30. One -E 'A|B' works there. The PC's grep takes both, so a command with two -e
passes here and waits for nothing on the goggles.
"""

from __future__ import annotations

import ast
import re
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]

_GREP = re.compile(r"\b[ef]?grep(?=[ \t\\])")
_SPACE = re.compile(r"(?:[ \t]|\\\r?\n)+")
_REDIRECT = re.compile(r"\d*[<>]+&?[ \t]*[^\s|;&<>()]+")
_WORD = re.compile(r"""(?:'[^']*'?|"(?:\\.|[^"\\])*"?|\$\([^()]*\)|\\.|[^\s'"\\|;&<>()`])+""", re.S)
_PATTERN_OPTION = re.compile(r"--regexp\b|-(?:(?![efmABC])\w)*e")  # e, f, m, A, B and C take the rest as their value


def _pattern_options(text: str, at: int) -> int:
    """How many -e options the grep whose arguments start at ``at`` gets."""
    count, value_next = 0, False
    while True:
        for skip in (_SPACE, _REDIRECT, _SPACE):
            if m := skip.match(text, at):
                at = m.end()
        m = _WORD.match(text, at)
        if not m:
            return count
        at, word = m.end(), re.sub(r"['\"]", "", m[0])
        if value_next:
            value_next = False
        elif word == "--":
            return count
        elif option := _PATTERN_OPTION.match(word):
            count += 1
            value_next = option.end() == len(word)


def _two_patterns(text: str) -> list[str]:
    return [text[m.start():m.start() + 80] for m in _GREP.finditer(text) if _pattern_options(text, m.end()) > 1]


def _python_text(node: ast.AST) -> str:
    """The string an expression builds; X stands for what only the running program knows."""
    if isinstance(node, ast.Constant):
        return node.value if isinstance(node.value, str) else "X"
    if isinstance(node, ast.JoinedStr):
        return "".join(_python_text(v) for v in node.values)
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
        return _python_text(node.left) + _python_text(node.right)
    return "X"


def _commands(path: Path) -> list[str]:
    source = path.read_text(encoding="utf-8", errors="replace")
    if path.suffix == ".py":
        return [_python_text(n) for n in ast.walk(ast.parse(source))
                if isinstance(n, (ast.Constant, ast.JoinedStr, ast.BinOp))]
    if path.suffix in (".c", ".h", ".inc"):  # neighbouring string literals are one command
        source = re.sub(r'(?<!\\)"\s*(?:\\\r?\n\s*)?"', "", source).replace(r"\n", "\n").replace(r"\"", '"')
    return [source]


def _found_in(path: Path) -> list[str]:
    return sorted({hit for text in _commands(path) for hit in _two_patterns(text)})


def test_no_command_for_the_goggles_gives_grep_two_patterns() -> None:
    files = [p for folder in ("src", "device", "tools") for p in sorted((REPO / folder).rglob("*"))
             if p.suffix in (".py", ".sh", ".c", ".h", ".inc", ".ps1") and "__pycache__" not in p.parts]
    names = {p.name for p in files}
    assert {"analog.py", "device.py", "n3_analog_launcher.sh", "run_pcd_exp.sh", "n3_video0_rx.c"} <= names
    found = {p.relative_to(REPO).as_posix(): hits for p in files if (hits := _found_in(p))}
    assert not found, f"toybox grep never matches with two -e; use one -E 'A|B': {found}"


@pytest.mark.parametrize(("name", "source"), [
    ("a.sh", "grep -q -e BUSY -e FAIL log"),
    ("a.sh", "ps | grep -v -e one -e two | wc -l"),
    ("a.sh", "grep -qe one -ie two log"),
    ("a.sh", "grep -eone -etwo log"),
    ("a.sh", "grep --regexp=one --regexp two log"),
    ("a.sh", "grep -e 'a|b;c' 2>/dev/null \\\n    -e \"$(cat x)\" log"),
    ("a.sh", "grep -e $(cat x) -e two log"),
    ("a.sh", "grep log -e one -e two"),
    ("a.sh", "command grep '-e' one '-e' two log"),
    ("a.py", "x = 'grep -q -e one '\\\n    '-e two log'"),
    ("a.py", "x = f'grep -e {a} -e {b} {log}'"),
    ("a.py", "x = 'grep -e one ' + y + ' -e two log'"),
    ("a.py", "x = r'''\ngrep -e one -e two log\n'''"),
    ("a.c", 'system("grep -e one "\n    "-e \\"two\\" log");'),
    ("a.c", '#define S "echo; grep -e one " \\\n    "-e two log\\n"'),
])
def test_the_search_finds_every_form(tmp_path: Path, name: str, source: str) -> None:
    (tmp_path / name).write_bytes(source.encode())
    assert _found_in(tmp_path / name)


@pytest.mark.parametrize(("name", "source"), [
    ("a.sh", "grep -q -E 'BUSY|FAIL' log"),
    ("a.sh", "grep -e one log | grep -e two"),
    ("a.sh", "grep -e one a; grep -e two b\ngrep -e three c"),
    ("a.sh", "grep -q one a && [ -e b ] && [ -e c ]"),
    ("a.sh", "grep -e -e log"),
    ("a.sh", "grep -q -- -e -e"),
    ("a.sh", "grep '-x -e one -e two' log"),
    ("a.sh", "pgrep -e one -e two; sed -e one -e two log"),
    ("a.py", "x = 'grep -e one a'\ny = 'grep -e two b'"),
])
def test_the_search_leaves_good_commands_alone(tmp_path: Path, name: str, source: str) -> None:
    (tmp_path / name).write_bytes(source.encode())
    assert _found_in(tmp_path / name) == []


def test_the_fake_goggles_have_the_goggles_grep(goggles) -> None:
    goggles.path("/data/log").write_bytes(b"one\ntwo\n")
    for args, want in (("-e one", 0), ("-E 'one|two'", 0), ("-e one -e two", 1), ("-qe one -e two", 1), ("three", 1)):
        assert goggles.shell(f"grep {args} /data/log").returncode == want, args


@pytest.mark.parametrize(("answer", "message"), [
    ("BUSY", "Another /vendor transaction is still active on the goggles."),
    ("FAIL", "Failed remounting /vendor read-write (FAIL)."),
])
def test_a_refused_vendor_window_is_noticed_at_once(ctl, goggles, answer: str, message: str) -> None:
    # nohup starts the guard; here it only gives the guard's answer.
    goggles.tools += f'nohup() {{ echo {answer}; }}\nusleep() {{ echo nap >> "$GOGGLES/naps"; sleep 0.1; }}\n'
    opened, why = ctl._open_vendor_window()
    assert not opened and why.startswith(message)  # after FAIL also that the PC has no /vendor to look at
    naps = goggles.root / "naps"
    assert not naps.exists() or len(naps.read_text().split()) < 25  # of 50


def test_an_open_vendor_window_is_still_reported(ctl, goggles) -> None:
    # nohup sh <guard> <seconds> <token>: the window is open when "ready" has the token of this caller.
    goggles.tools += (f'nohup() {{ mkdir -p "$GOGGLES{_lock()}"; echo "$4" > "$GOGGLES{_lock()}/ready"; }}\n'
                      "usleep() { sleep 0.1; }\n")
    assert ctl._open_vendor_window() == (True, "")


def _lock() -> str:
    from openn3display.analog import VENDOR_TXN_LOCK

    return VENDOR_TXN_LOCK
