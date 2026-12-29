# SPDX-License-Identifier: GPL-3.0-or-later
"""Uninstall Everything leaves nothing of this app on the goggles, except recordings.

The app's own commands run in this PC's shell on the fake goggles."""

from __future__ import annotations

from typing import Any

import pytest

from fake_goggles import FakeGoggles
from openn3display import analog, device
from openn3display.analog import AnalogController

RUN = "/data/local/tmp/odji"
CACHE = "/cache/upgrade_test"
SAVED = "UP_INFO_BLK_UP_TEST_SAVED_CMD"
OUR_SCRIPT = device.PERSIST_SCRIPT.encode()
OUR_COMMAND = b"/system/bin/sh /cache/upgrade_test/persist.sh # upgrade_test"
DJI_FILES = {"/data/dji/time_record": b"dji", "/data/dji/cfg/top.cfg": b"", "/vendor/build.prop": b"dji"}


@pytest.fixture
def app(ctl: AnalogController, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch) -> AnalogController:
    def services(cmd: str, timeout: float = 45.0) -> tuple[int, str]:
        assert len(cmd) <= 250, f"DJI's service takes about 250 characters: {len(cmd)}"
        goggles.shell(cmd)
        return 0, ""  # the answer is about USB only; the command's own exit code never comes back

    monkeypatch.setattr(ctl, "_has_adb", lambda: True)
    monkeypatch.setattr(ctl.dev, "enable_adb_session", lambda: (True, ""))
    goggles.tools += "pkill() { return 1; }\nsync() { :; }\n"
    monkeypatch.setattr(ctl.dev, "run_in_dji_services", services)
    monkeypatch.setattr(ctl.dev, "stop_head_reader", lambda: (True, ""))
    monkeypatch.setattr(ctl.dev, "restore_stock_ui", lambda: (True, "ok"))
    for path, data in DJI_FILES.items():
        put(goggles, path, data)
    goggles.path(CACHE).mkdir(parents=True)
    return ctl


def put(goggles: FakeGoggles, path: str, data: bytes = b"x") -> None:
    goggles.path(path).parent.mkdir(parents=True, exist_ok=True)
    goggles.path(path).write_bytes(data)


def left(goggles: FakeGoggles) -> set[str]:
    """Every file, and every empty folder, that isn't DJI's."""
    found = {"/" + p.relative_to(goggles.root).as_posix() for d in ("data", "vendor", "cache")
             for p in (goggles.root / d).rglob("*") if p.is_file() or not any(p.iterdir())}
    return found - set(DJI_FILES) - {CACHE, "/data/local/tmp"}


def test_an_empty_recordings_folder_goes_too(app: AnalogController, goggles: FakeGoggles) -> None:
    goggles.path(f"{RUN}/dvr").mkdir()
    assert app.uninstall_everything()[0]
    assert left(goggles) == set()
    ok, msg = app.uninstall_everything()
    assert ok and "Nothing of OpenN3Display is left" in msg


def test_recordings_stay_and_are_named(app: AnalogController, goggles: FakeGoggles) -> None:
    clip = f"{RUN}/dvr/N3_0001.MP4"
    put(goggles, clip)
    put(goggles, f"{RUN}/v0.log")
    ok, msg = app.uninstall_everything()
    assert ok and f"{RUN}/dvr" in msg
    assert left(goggles) == {clip}
    ok, msg = app.uninstall_everything()  # only the clip is there now
    assert ok and "Nothing of OpenN3Display is left" in msg and f"{RUN}/dvr" in msg
    assert left(goggles) == {clip}


@pytest.mark.parametrize("path", [
    "/data/dji/analog/n3_analog_disp", "/data/dji/.analog_new/x", "/data/dji/.analog_prev/x", "/data/dji/on_boot.sh",
    "/data/dji/glasses_menu.log", "/data/dji/.n3_menu_stage", "/data/dji/.n3_menu_commit.sh",
    "/data/dji/.n3_menu_verified", "/data/dji/.n3_vendor_guard.sh", "/data/dji/.n3_persist.sha256",
    "/data/local/tmp/die_probe", "/data/local/tmp/s2_usb3_ctl", "/data/local/tmp/run_pcd_exp.sh",
    "/data/local/tmp/pc-display.log", "/data/local/tmp/ui.out", "/data/local/tmp/v0.log",
    "/data/local/tmp/sdr-shm.bin", "/data/local/tmp/s2_ap_hook.bin", "/data/local/tmp/n3_video0_rx",
    f"{RUN}/v0.log", f"{RUN}/.hidden",
])
def test_one_leftover_alone_is_found_and_removed(app: AnalogController, goggles: FakeGoggles, path: str) -> None:
    goggles.path(RUN).rmdir()
    put(goggles, path)
    ok, msg = app.uninstall_everything()
    assert ok and "Nothing of OpenN3Display is left" not in msg
    assert left(goggles) == set()


def test_a_persistent_root_that_is_no_longer_armed_goes_too(app: AnalogController, goggles: FakeGoggles) -> None:
    goggles.path(RUN).rmdir()  # v0.7.0's uninstall was here before
    for name, data in {"persist.sh": OUR_SCRIPT, "persist.log": b"ran\n", "early_boots": b"3\n", SAVED: OUR_COMMAND,
                       "upgrade_info": b""}.items():  # DJI's program has cleared the trigger
        put(goggles, f"{CACHE}/{name}", data)
    ok, msg = app.uninstall_everything()
    assert ok and "Nothing of OpenN3Display is left" in msg
    assert left(goggles) == set()


@pytest.mark.parametrize("armed", [True, False])
def test_a_foreign_script_with_our_file_name_stays_unless_it_is_armed(
    app: AnalogController, goggles: FakeGoggles, armed: bool
) -> None:
    """An armed one was always removed: it holds the only place for a start command."""
    names = {f"{CACHE}/persist.sh": b"# another mod\n", f"{CACHE}/{SAVED}": OUR_COMMAND,
             f"{CACHE}/upgrade_info": b"value:0x3c\n" if armed else b""}
    for path, data in names.items():
        put(goggles, path, data)
    assert app.uninstall_everything()[0]
    assert left(goggles) == (set() if armed else set(names))


@pytest.mark.parametrize("our_script", [True, False])
def test_another_programs_start_command_stays(app: AnalogController, goggles: FakeGoggles, our_script: bool) -> None:
    theirs = {f"{CACHE}/{SAVED}": b"/system/bin/sh /vendor/other.sh", f"{CACHE}/upgrade_info": b"value:0x1f\n"}
    for path, data in theirs.items():
        put(goggles, path, data)
    if our_script:  # it switched itself off before the other program came
        put(goggles, f"{CACHE}/persist.sh", OUR_SCRIPT)
    assert app.uninstall_everything()[0]
    assert left(goggles) == set(theirs)


def test_uninstall_says_when_persistent_root_could_not_be_cleaned(
    app: AnalogController, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(app.dev, "check_persistent_root", lambda: (False, "NOT INSTALLED"))
    monkeypatch.setattr(app.dev, "run_in_dji_services", lambda *_a, **_k: (4, "no USB"))
    ok, msg = app.uninstall_everything()
    assert not ok and "Persistent Root" in msg and "no USB" in msg


def test_the_result_does_not_claim_a_stock_system(app: AnalogController, goggles: FakeGoggles) -> None:
    """Another mod's files are not looked for, so the app can't promise 100 % stock."""
    said: list[Any] = []
    app.on_log = said.append
    put(goggles, f"{RUN}/v0.log")
    for name, data in {"persist.sh": OUR_SCRIPT, SAVED: OUR_COMMAND, "upgrade_info": b"value:0x3c\n"}.items():
        put(goggles, f"{CACHE}/{name}", data)
    for _ in range(2):
        said.append(app.uninstall_everything()[1])
    assert not any("stock" in str(line).lower() for line in said)
    assert analog.DVR_FOLDER == f"{RUN}/dvr"
