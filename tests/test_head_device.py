# SPDX-License-Identifier: GPL-3.0-or-later
"""How the app starts and ends the head tracking reader: only through files, because su cannot see the reader.

The commands run in this PC's shell on the fake goggles. The reader, flock and sleep are stand-ins; nothing was tried
on goggles."""

from __future__ import annotations

import subprocess
from pathlib import Path
from typing import Any

import pytest

from fake_goggles import FakeGoggles
from openn3display.analog import MENU_VERIFIED_MARK, AnalogController
from openn3display.device import AdbTimeout, DeviceController

RUN = "/data/local/tmp/odji"
THIS_BOOT, EARLIER_BOOT = "boot-1", "boot-0"
STUCK = "The head tracking stream on the goggles didn't stop. Restart the goggles, then try again."

# $GOGGLES/lock_held: the reader still runs. Each sleep takes no time, is counted, and lets the reader do its part.
_STAND_INS = """
flock() {{
    [ "$*" = "-n 9" ] && (true <&9) 2>/dev/null || {{ echo "$*" >> "$GOGGLES/bad_flock"; return 1; }}
    ! grep -qs "^{boot} " head_on || echo early >> "$GOGGLES/bad_flock"
    [ ! -e "$GOGGLES/lock_held" ]
}}
sleep() {{
    echo "$1" >> "$GOGGLES/naps"
    n=$(grep -c . "$GOGGLES/naps")
    {on_nap}
}}
"""


@pytest.fixture(autouse=True)
def stand_ins(goggles: FakeGoggles) -> None:
    during_wait(goggles, ":")


@pytest.fixture
def dev(ctl: AnalogController) -> DeviceController:
    return ctl.dev


def during_wait(goggles: FakeGoggles, does: str) -> None:
    """``does`` runs in the scratch folder at each sleep; $n is the number of sleeps so far."""
    goggles.tools = goggles.tools.split("\nflock()")[0] + _STAND_INS.format(boot=THIS_BOOT, on_nap=does)


def naps(goggles: FakeGoggles) -> int:
    path = goggles.root / "naps"
    return len(path.read_text().split()) if path.exists() else 0


def put(goggles: FakeGoggles, name: str, text: str = "") -> Path:
    path = goggles.path(f"{RUN}/{name}")
    path.write_bytes(text.encode())
    return path


def install_reader(goggles: FakeGoggles) -> None:
    goggles.path("/vendor/odji_n3_head_rx").write_bytes(b"")


def reader_runs(goggles: FakeGoggles, *, streams: bool = True) -> None:
    install_reader(goggles)
    put(goggles, "head_rx.lock")
    (goggles.root / "lock_held").write_bytes(b"")
    if streams:
        put(goggles, "head_on", f"{THIS_BOOT} 4711\n")


def files(goggles: FakeGoggles) -> dict[str, bytes]:
    return {p.relative_to(goggles.root).as_posix(): p.read_bytes()
            for d in ("data", "vendor") for p in (goggles.root / d).rglob("*") if p.is_file()}


def count_calls(goggles: FakeGoggles) -> list[str]:
    sent: list[str] = []
    goggles.cut_on = lambda cmd: bool(sent.append(cmd))
    return sent


# ------------------------------------------------------------------ start

def test_without_the_reader_file_nothing_is_asked_for(dev: DeviceController, goggles: FakeGoggles) -> None:
    before = files(goggles)
    assert dev.start_head_reader() == "no_reader"
    assert files(goggles) == before and naps(goggles) == 0


def test_a_request_that_is_picked_up_is_ok(dev: DeviceController, goggles: FakeGoggles) -> None:
    install_reader(goggles)
    during_wait(goggles, '[ "$n" -lt 2 ] || rm -f head_start')
    sent = count_calls(goggles)
    assert dev.start_head_reader() == "ok"
    assert naps(goggles) == 2 and len(sent) == 1


def test_a_request_that_nobody_picks_up_is_taken_back_after_5_s(dev: DeviceController, goggles: FakeGoggles) -> None:
    install_reader(goggles)
    assert dev.start_head_reader() == "restart"
    assert not goggles.path(f"{RUN}/head_start").exists()
    assert (goggles.root / "naps").read_text().split() == ["0.2"] * 25


def test_an_old_stop_request_is_gone_before_the_reader_starts(dev: DeviceController, goggles: FakeGoggles) -> None:
    install_reader(goggles)
    put(goggles, "head_stop", "1\n")
    during_wait(goggles, '[ -e head_stop ] || rm -f head_start')
    assert dev.start_head_reader() == "ok"


def test_a_start_that_could_not_be_asked_for_is_none_of_the_answers(dev: DeviceController, goggles: FakeGoggles) -> None:
    install_reader(goggles)
    goggles.online = False
    with pytest.raises(RuntimeError, match="no devices"):
        dev.start_head_reader()
    goggles.online = True
    goggles.path(f"{RUN}/head_start").mkdir()  # cannot be written
    with pytest.raises(RuntimeError):
        dev.start_head_reader()


def test_cancel_takes_the_request_back(dev: DeviceController, goggles: FakeGoggles) -> None:
    request = put(goggles, "head_start", "1\n")
    dev.cancel_head_start()
    assert not request.exists()
    dev.cancel_head_start()  # nothing there: fine


def test_cancel_never_raises(dev: DeviceController, monkeypatch: pytest.MonkeyPatch) -> None:
    def shell(cmd: str, timeout: float = 20.0) -> Any:
        raise AdbTimeout(cmd, timeout)

    monkeypatch.setattr(dev, "shell", shell)
    dev.cancel_head_start()


# ------------------------------------------------------------------ is the stream on?

@pytest.mark.parametrize(
    ("marker", "on"),
    [
        (f"{THIS_BOOT} 4711\n", True),
        (f"{EARLIER_BOOT} 4711\n", False),
        ("", True),  # not whole: it may be of this boot
        (None, False),
    ],
)
def test_the_stream_is_on_with_a_marker_of_this_boot(
    dev: DeviceController, goggles: FakeGoggles, marker: str | None, on: bool
) -> None:
    if marker is not None:
        put(goggles, "head_on", marker)
    assert dev.head_stream_on() is on


# ------------------------------------------------------------------ stop

@pytest.mark.parametrize("left_behind", [
    {},
    {"head_rx.lock": ""},  # the lock file stays after every reader
    {"head_rx.lock": "", "head_on": f"{EARLIER_BOOT} 4711\n"},
    {"head_on": f"{EARLIER_BOOT} 4711\n"},
])
def test_without_a_reader_the_stop_changes_nothing_and_does_not_wait(
    dev: DeviceController, goggles: FakeGoggles, left_behind: dict[str, str]
) -> None:
    for name, text in left_behind.items():
        put(goggles, name, text)
    before, sent = files(goggles), count_calls(goggles)
    during_wait(goggles, ":")
    assert dev.stop_head_reader() is True
    assert files(goggles) == before
    assert naps(goggles) == 0 and len(sent) == 1
    assert not (goggles.root / "bad_flock").exists()


def test_goggles_without_our_folder_count_as_off(dev: DeviceController, goggles: FakeGoggles) -> None:
    goggles.path(RUN).rmdir()
    assert dev.stop_head_reader() is True
    assert dev.head_stream_on() is False
    assert not goggles.path(RUN).exists()


def test_a_stop_waits_for_the_stream_and_for_the_program(dev: DeviceController, goggles: FakeGoggles) -> None:
    reader_runs(goggles)
    during_wait(goggles, '[ ! -e head_stop ] || [ "$n" -lt 3 ] || rm -f head_on\n'
                         '    [ "$n" -lt 6 ] || rm -f "$GOGGLES/lock_held"')
    sent = count_calls(goggles)
    assert dev.stop_head_reader() is True
    assert naps(goggles) == 6 and len(sent) == 1
    assert not goggles.path(f"{RUN}/head_stop").exists()
    # The reader must be able to take the lock at the moment it clears head_on.
    assert not (goggles.root / "bad_flock").exists()


@pytest.mark.parametrize("marker", [None, f"{EARLIER_BOOT} 4711\n"])
def test_an_idle_reader_is_ended_too(dev: DeviceController, goggles: FakeGoggles, marker: str | None) -> None:
    """It runs on from /vendor for up to 10 s after its last PC, and head_on is long gone."""
    reader_runs(goggles, streams=False)
    if marker:
        put(goggles, "head_on", marker)
    during_wait(goggles, '[ ! -e head_stop ] || rm -f "$GOGGLES/lock_held"')
    assert dev.stop_head_reader() is True
    assert naps(goggles) == 1


@pytest.mark.parametrize("ends", ["rm -f head_on", 'rm -f "$GOGGLES/lock_held"'])
def test_half_a_stop_is_not_off(ctl: AnalogController, goggles: FakeGoggles, ends: str) -> None:
    said: list[str] = []
    ctl.dev.on_log = said.append
    reader_runs(goggles)
    during_wait(goggles, ends)
    assert ctl.dev.stop_head_reader() is False
    assert (goggles.root / "naps").read_text().split() == ["0.2"] * 25
    assert not goggles.path(f"{RUN}/head_stop").exists()
    assert len(said) == 1


@pytest.mark.parametrize("answer", ["", "HEAD", "OFF\nON", AdbTimeout("adb", 15.0), 1])
def test_no_clear_answer_is_not_off(
    dev: DeviceController, monkeypatch: pytest.MonkeyPatch, answer: str | int | Exception
) -> None:
    said: list[str] = []

    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        if isinstance(answer, Exception):
            raise answer
        rc = answer if isinstance(answer, int) else 0
        return subprocess.CompletedProcess(cmd, rc, "OFF\n" if rc else str(answer), "device offline" if rc else "")

    monkeypatch.setattr(dev, "shell", shell)
    dev.on_log = said.append
    assert dev.stop_head_reader() is False
    assert len(said) == 1
    assert dev.head_stream_on() is False  # nobody knows: no advice to restart the goggles


# ------------------------------------------------------------------ menu change and uninstall

@pytest.fixture
def ready(ctl: AnalogController, monkeypatch: pytest.MonkeyPatch) -> AnalogController:
    """Everything up to the check passes, and nothing may use the USB helper."""
    monkeypatch.setattr(ctl, "menu_preflight", lambda _remove=False, **_kw: (True, ""))
    monkeypatch.setattr(ctl, "_has_adb", lambda: True)
    monkeypatch.setattr(ctl.dev, "check_persistent_root", lambda: (True, "ARMED"))

    def helper(cmd: str, timeout: float = 45.0) -> tuple[int, str]:
        raise AssertionError(f"sent to the USB helper: {cmd}")

    monkeypatch.setattr(ctl.dev, "run_in_dji_services", helper)
    return ctl


@pytest.mark.parametrize("remove", [False, True])
def test_a_menu_change_does_nothing_when_the_reader_does_not_stop(
    ready: AnalogController, goggles: FakeGoggles, remove: bool
) -> None:
    reader_runs(goggles)
    put(goggles, "menu_helper.pid", "12\n")
    before, sent = files(goggles), count_calls(goggles)
    assert ready._change_menu(remove) == (False, STUCK)
    assert files(goggles) == before
    assert len(sent) == 1


def test_uninstall_removes_nothing_when_the_reader_does_not_stop(
    ready: AnalogController, goggles: FakeGoggles
) -> None:
    reader_runs(goggles)
    goggles.path("/data/dji/analog").mkdir()
    goggles.path("/data/dji/on_boot.sh").write_bytes(b"#\n")
    before, sent = files(goggles), count_calls(goggles)
    assert ready.uninstall_everything() == (False, f"Nothing was removed. {STUCK}")
    assert files(goggles) == before
    assert "head_stop" in sent[-1]


@pytest.mark.parametrize("remove", [False, True])
def test_a_menu_change_goes_on_at_once_without_a_reader(
    ready: AnalogController, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch, remove: bool
) -> None:
    monkeypatch.setattr(ready, "_recover_menu_transaction", lambda: (False, "the next step"))
    before = files(goggles)
    sent = count_calls(goggles)
    assert ready._change_menu(remove) == (False, "the next step")
    assert files(goggles) == before
    assert naps(goggles) == 0 and len(sent) == 1


def test_uninstall_goes_on_at_once_without_a_reader(
    ready: AnalogController, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(ready.dev, "uninstall_persistent_root", lambda: (True, "ok"))
    monkeypatch.setattr(ready.dev, "restore_stock_ui", lambda: (True, "ok"))
    goggles.path("/data/dji/on_boot.sh").write_bytes(b"#\n")
    goggles.tools += "pkill() { return 1; }\n"
    ok, msg = ready.uninstall_everything()
    assert ok, msg
    assert not goggles.path("/data/dji/on_boot.sh").exists()
    assert naps(goggles) == 0


def test_a_menu_change_looks_for_a_reader_only_after_its_other_checks(
    ready: AnalogController, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch
) -> None:
    reader_runs(goggles)
    monkeypatch.setattr(ready, "menu_preflight", lambda _remove=False: (False, "Menu changes require a charge"))
    sent = count_calls(goggles)
    assert ready._change_menu(True) == (False, "Menu changes require a charge")
    assert sent == []


# ------------------------------------------------------------------ a menu change that was cut off

def cut_off(goggles: FakeGoggles, phase: str) -> None:
    """The new reader is in /vendor and the old one still lies next to it."""
    install_reader(goggles)
    goggles.path("/vendor/.odji_prev_odji_n3_head_rx").write_bytes(b"old")
    if phase == "finish":
        goggles.path(MENU_VERIFIED_MARK).write_bytes(b"")


@pytest.mark.parametrize("phase", ["rollback", "finish"])
@pytest.mark.parametrize("entry", ["undo_unfinished_install", "recover_menu_transaction"])
def test_a_cut_off_menu_change_waits_until_the_reader_stops(
    ready: AnalogController, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch, entry: str, phase: str
) -> None:
    """Both ways to end it delete a file the reader may run from."""
    def never(*_a: Any) -> Any:
        raise AssertionError("the goggles were changed")

    monkeypatch.setattr(ready, "_vendor_is_ro", lambda: True)
    monkeypatch.setattr(ready, "_stop_glasses_clean", never)
    monkeypatch.setattr(ready, "_open_vendor_window", never)
    reader_runs(goggles)
    cut_off(goggles, phase)
    before = files(goggles)
    assert getattr(ready, entry)() == (False, STUCK)
    assert files(goggles) == before


@pytest.mark.parametrize("phase", ["rollback", "finish"])
def test_the_reader_has_ended_before_a_cut_off_menu_change_goes_on(
    ready: AnalogController, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch, phase: str
) -> None:
    steps: list[str] = []

    def step(name: str) -> tuple[bool, str]:
        assert not (goggles.root / "lock_held").exists()
        steps.append(name)
        return True, ""

    monkeypatch.setattr(ready, "_stop_glasses_clean", lambda: step("stop UI"))
    monkeypatch.setattr(ready, "_menu_phase", step)
    monkeypatch.setattr(ready.dev, "restore_stock_ui", lambda: step("start UI"))
    reader_runs(goggles, streams=False)
    cut_off(goggles, phase)
    during_wait(goggles, '[ ! -e head_stop ] || rm -f "$GOGGLES/lock_held"')
    assert ready.undo_unfinished_install() == (True, "")
    assert steps == (["stop UI", "rollback", "start UI"] if phase == "rollback" else ["finish"])
    assert naps(goggles) == 1


def test_without_a_cut_off_menu_change_the_reader_is_left_alone(
    ready: AnalogController, goggles: FakeGoggles
) -> None:
    reader_runs(goggles)
    before = files(goggles)
    assert ready.undo_unfinished_install() == (True, "")
    assert files(goggles) == before and naps(goggles) == 0
