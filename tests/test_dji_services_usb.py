# SPDX-License-Identifier: GPL-3.0-or-later
"""run_in_dji_services: which USB device a command goes to, and commands DJI's service cannot take. No hardware."""

from __future__ import annotations

import ast
import subprocess
import sys
import types
from pathlib import Path

import pytest

from openn3display import analog, device
from openn3display.config import OmxConfig, StreamConfig
from openn3display.device import DeviceController

SRC = Path(device.__file__).parent


class Usb:
    """One entry of pyusb's list. ``product=OSError()``: the string cannot be read."""

    def __init__(self, bus: int | None, address: int | None, product: object = "DJI Goggles N3") -> None:
        self.bus, self.address, self._product = bus, address, product

    @property
    def product(self) -> object:
        if isinstance(self._product, Exception):
            raise self._product
        return self._product


class Rig:
    def __init__(self, devices: list[Usb]) -> None:
        self.devices = devices
        self.sent: list[tuple[str, Usb]] = []      # (command, the device OpenDJI's helper took)
        self.finds: list[dict[str, object]] = []
        self.adb: list[str] = []


@pytest.fixture
def rig(monkeypatch, tmp_path: Path):
    r = Rig([Usb(1, 5)])
    core, usb, lib, vp = (types.ModuleType(n) for n in ("usb.core", "usb", "libusb_package", "vendor_push"))

    def find(find_all: bool = False, backend: object = None, idVendor: int | None = None, **kw: object) -> object:
        r.finds.append({"find_all": find_all, "backend": backend, "idVendor": idVendor, **kw})
        return iter(r.devices) if find_all else (r.devices[0] if r.devices else None)

    def rce_cmd(command: str, serial: object = None, timeout: float = 60) -> tuple[int, str, str]:
        # OpenDJI 804ef69 and df73290: UsbTransport.find() without arguments, and each error becomes code 4.
        try:
            devs = list(core.find(find_all=True, idVendor=0x2CA3) or [])
            if not devs:
                raise RuntimeError("no DJI device 2ca3 on USB")
        except Exception as exc:
            return 4, "", str(exc)
        r.sent.append((command, devs[0]))
        return 0, "", ""

    core.find, usb.core, lib.get_libusb1_backend, vp.rce_cmd = find, core, lambda: "libusb", rce_cmd
    for m in (core, usb, lib, vp):
        monkeypatch.setitem(sys.modules, m.__name__, m)
    monkeypatch.setattr(device, "find_opendji_root", lambda _p="": tmp_path)
    monkeypatch.setattr(device.package_check, "complete", lambda _root: True)
    dev = DeviceController(StreamConfig())

    def adb(*args: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        r.adb.append(args[0])
        return subprocess.CompletedProcess(["adb"], 0, "", "")

    dev.adb = adb  # type: ignore[method-assign]
    r.run = dev.run_in_dji_services
    r.core_find = lambda: core.find is find
    return r


GOGGLES, REMOTE = Usb(1, 5, "DJI Goggles N3"), Usb(1, 9, "DJI RC 2")


def test_without_a_choice_nothing_changes(rig) -> None:
    rig.devices = [REMOTE, GOGGLES]
    assert rig.run("id") == (0, "")
    assert rig.sent == [("id", REMOTE)]
    assert rig.finds == [{"find_all": True, "backend": "libusb", "idVendor": 0x2CA3}]
    assert rig.adb == ["get-state", "kill-server", "start-server"] and rig.core_find()


@pytest.mark.parametrize("choice", [{"product_prefix": "DJI Goggles"}, {"address": 5}, {"bus": 1, "address": 5},
                                    {"product_prefix": "DJI", "bus": 1, "address": 5}])
def test_the_command_goes_to_the_named_device(rig, choice) -> None:
    rig.devices = [REMOTE, GOGGLES, Usb(2, 7, OSError("no driver"))]
    assert rig.run("id", **choice) == (0, "")
    assert rig.sent == [("id", GOGGLES)] and rig.finds[0]["backend"] == "libusb"
    assert rig.adb[-1] == "start-server" and rig.core_find()


@pytest.mark.parametrize("devices, choice, said", [
    ([REMOTE, GOGGLES], {"product_prefix": "DJI"}, "2 DJI devices"),
    ([REMOTE, GOGGLES], {"bus": 1}, "2 DJI devices"),
    ([GOGGLES, Usb(1, 5, "DJI Goggles N3"), Usb(2, 5, "DJI Goggles N3")], {"product_prefix": "DJI Goggles"}, "2 DJI devices"),
    ([Usb(None, None), Usb(None, None)], {"product_prefix": "DJI"}, "2 DJI devices"),     # a backend without positions
    ([REMOTE, GOGGLES], {"product_prefix": "O4"}, "No DJI device"),
    ([REMOTE, GOGGLES], {"product_prefix": "dji goggles"}, "No DJI device"),
    ([REMOTE, GOGGLES], {"product_prefix": "Goggles"}, "No DJI device"),
    ([REMOTE, GOGGLES], {"product_prefix": "DJI Goggles", "address": 9}, "No DJI device"),
    ([REMOTE, GOGGLES], {"bus": 2, "address": 5}, "No DJI device"),
    ([REMOTE, GOGGLES], {"address": 0}, "No DJI device"),
    ([], {"address": 5}, "No DJI device"),
    ([Usb(1, 5, OSError("no driver"))], {"product_prefix": "DJI"}, "No DJI device"),
    ([Usb(1, 5, ValueError("no langid"))], {"product_prefix": "DJI"}, "No DJI device"),
    ([Usb(1, 5, None), Usb(1, 6, "")], {"product_prefix": "DJI"}, "No DJI device"),
])
def test_no_command_without_exactly_one_device(rig, devices, choice, said) -> None:
    rig.devices = devices
    rc, err = rig.run("id", **choice)
    assert rc == 4 and said in err and rig.sent == []
    assert rig.adb[-1] == "start-server" and rig.core_find()


def test_a_helper_that_lets_the_error_through_changes_nothing(rig, monkeypatch) -> None:
    rig.devices = [REMOTE, GOGGLES]
    core = sys.modules["usb.core"]
    monkeypatch.setattr(sys.modules["vendor_push"], "rce_cmd", lambda *_a, **_k: rig.sent.append(core.find(find_all=True)))
    rc, err = rig.run("id", product_prefix="DJI")
    assert rc == 4 and "2 DJI devices" in err and rig.sent == []
    assert rig.adb[-1] == "start-server" and rig.core_find()


def test_one_device_that_windows_lists_twice_is_one(rig) -> None:
    rig.devices = [REMOTE, GOGGLES, Usb(1, 5, "DJI Goggles N3")]     # one entry for each interface
    assert rig.run("id", product_prefix="DJI Goggles") == (0, "")
    assert len(rig.sent) == 1 and rig.sent[0][1] is GOGGLES


@pytest.mark.parametrize("choice", [{"product_prefix": ""}, {"product_prefix": b"DJI"}, {"product_prefix": 5}, {"bus": True}, {"bus": -1},
                                    {"bus": 256}, {"address": "5"}, {"address": 5.0}, {"address": False}])
def test_a_wrong_choice_never_becomes_no_choice(rig, choice) -> None:
    rc, err = rig.run("id", **choice)
    assert rc == 2 and next(iter(choice)) in err
    assert rig.sent == rig.adb == rig.finds == []


@pytest.mark.parametrize("command, fits", [
    ("x" * 250, True), ("x" * 251, False), ("x" * 300, False), ("é" * 125, True), ("é" * 126, False), ("x" * 249 + "é", False),
    ("a\0b", False), ("\ud800", False), ("", False), ("   ", False),
])
def test_commands_that_do_not_fit_are_refused_before_adb_stops(rig, command: str, fits: bool) -> None:
    rc, err = rig.run(command)
    if fits:
        assert rc == 0 and [c for c, _ in rig.sent] == [command]
    else:
        assert rc == 2 and err and rig.sent == rig.adb == rig.finds == []


# What the variables of the longest version of each command hold.
WORST = {
    "token": "f" * 16,
    "env_args": " ".join(OmxConfig(disable_reorder=True, tcp_nodelay=True, in_buf=16, main_buf=16, skip_sub=True, ts_mode="real").to_env_args()),
}


def _texts(node: ast.expr, local: dict[str, list[ast.expr]], names: dict[str, object]) -> list[str]:
    """What the expression can be, with the longest value for what only a running app knows."""
    if isinstance(node, ast.Name) and node.id in local:
        return [t for value in local[node.id] for t in _texts(value, local, names)]
    known = dict(names)
    for used in {n.id for n in ast.walk(node) if isinstance(n, ast.Name)} & local.keys() - WORST.keys():
        known[used] = eval(compile(ast.Expression(local[used][-1]), used, "eval"), dict(known))  # noqa: S307 - our own source
    return [eval(compile(ast.Expression(node), "command", "eval"), known)]  # noqa: S307


def _commands(method: str, **more: object) -> dict[str, list[str]]:
    found: dict[str, list[str]] = {}
    for module in (device, analog):
        for fn in ast.walk(ast.parse(Path(module.__file__).read_text(encoding="utf-8"))):
            if not isinstance(fn, ast.FunctionDef):
                continue
            local: dict[str, list[ast.expr]] = {}
            for n in ast.walk(fn):
                if isinstance(n, ast.Assign) and isinstance(n.targets[0], ast.Name) and n.targets[0].id not in WORST:
                    local.setdefault(n.targets[0].id, []).append(n.value)
            for n in ast.walk(fn):
                if isinstance(n, ast.Call) and getattr(n.func, "attr", "") == method:
                    found.setdefault(fn.name, []).extend(_texts(n.args[0], local, {**vars(module), **WORST, **more}))
    return found


def test_every_command_of_the_app_fits() -> None:
    writes = _commands("_write_vendor", phase="rollback")
    assert sorted(writes) == ["_menu_phase", "uninstall_everything"]
    longest = max((t for texts in writes.values() for t in texts), key=len)
    commands = _commands("run_in_dji_services", command=longest)
    # Every caller of the app is here: a new file or function that calls it has to be looked at.
    calls = sum(f.read_text(encoding="utf-8").count(".run_in_dji_services(") for f in SRC.rglob("*.py"))
    assert sum(len(t) for t in commands.values()) == calls + 1   # the start of the OMX receiver has two forms
    sizes = {name: max(len(f"foo;{t}".encode()) for t in texts) for name, texts in commands.items()}
    assert {n: s for n, s in sizes.items() if s > 254} == {}
    assert sizes["clear_persistent_root_leftovers"] > 200 and sizes["_write_vendor"] > 150   # the search saw the real texts
