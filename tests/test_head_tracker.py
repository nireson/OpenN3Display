# SPDX-License-Identifier: GPL-3.0-or-later
"""Head tracking on the PC: angles, center, and the way from the goggles' reader to OpenTrack.

tests/data/head_move.bin holds every 5th orientation message of a recording from an N3 (01.00.0900): the head turns
left and right, looks up and down, and tilts. 50 bytes each, as in device/analog-sdr/n3_head.h.
"""

from __future__ import annotations

import errno
from pathlib import Path
import re
import socket
import struct
import threading
import time
from typing import Callable, Iterator

import pytest

from openn3display import head_tracker
from openn3display.config import StreamConfig
from openn3display.head_tracker import HeadTracker, HeadView, angles

NO_FLIPS = (False, False, False)
READY, BUSY, NO_DATA, REFUSED = range(4)
Quaternion = tuple[float, float, float, float]

_DATA = (Path(__file__).parent / "data" / "head_move.bin").read_bytes()
MOVE: list[Quaternion] = [struct.unpack_from("<4f", _DATA, at + 24) for at in range(0, len(_DATA), 50)]


def turned(yaw: float = 0.0, pitch: float = 0.0, roll: float = 0.0) -> Quaternion:
    """The quaternion of a head that turned, then looked up, then tilted."""
    from math import cos, radians, sin

    cy, cp, cr = (cos(radians(a) / 2) for a in (yaw, pitch, roll))
    sy, sp, sr = (sin(radians(a) / 2) for a in (yaw, pitch, roll))
    return (cr * cp * cy + sr * sp * sy, sr * cp * cy - cr * sp * sy,
            cr * sp * cy + sr * cp * sy, cr * cp * sy - sr * sp * cy)


def wrapped(angle: float) -> float:
    return (angle + 180) % 360 - 180


# ---------------------------------------------------------------- Angles --


@pytest.mark.parametrize("i, want", [(40, (-118.50, -38.57, 4.53)), (290, (-166.27, -6.37, 3.02)),
                                     (430, (-32.09, -3.75, -2.45)), (570, (-107.69, 19.55, -2.12))])
def test_angles_of_the_recording(i: int, want: tuple[float, float, float]) -> None:
    assert len(MOVE) == 1240
    assert angles(*MOVE[i]) == pytest.approx(want, abs=0.01)


def test_turning_right_and_looking_up_are_positive() -> None:
    assert angles(*MOVE[430])[0] - angles(*MOVE[290])[0] > 90
    assert angles(*MOVE[570])[1] - angles(*MOVE[430])[1] > 20


def test_rounding_past_straight_up_is_no_error() -> None:
    assert angles(0.7072, 0.0, 0.7072, 0.0)[1] == pytest.approx(90)


def test_first_pose_is_straight_ahead() -> None:
    view = HeadView(NO_FLIPS)
    assert view.update(*MOVE[40]) == (0, 0, 0)
    assert view.update(*MOVE[290]) == pytest.approx((-47.77, 32.20, -1.51), abs=0.02)


def test_center_across_180_degrees() -> None:
    view = HeadView(NO_FLIPS)
    view.update(*turned(yaw=170))
    assert view.update(*turned(yaw=-170)) == pytest.approx((20, 0, 0), abs=0.001)


def test_center_levels_all_three_angles() -> None:
    view = HeadView(NO_FLIPS)
    view.update(*turned())
    assert view.update(*turned(30, 20, 10)) == pytest.approx((30, 20, 10), abs=0.001)
    view.recenter()
    assert view.update(*turned(30, 20, 10)) == (0, 0, 0)
    assert view.update(*turned(35, 15, 12)) == pytest.approx((5, -5, 2), abs=0.001)


def test_flips_work_while_running() -> None:
    view = HeadView((False, True, False))
    view.update(*turned())
    assert view.update(*turned(30, 20, 10)) == pytest.approx((30, -20, 10), abs=0.001)
    view.flip("yaw", True)
    view.flip("pitch", False)
    view.flip("roll", True)
    assert view.update(*turned(30, 20, 10)) == pytest.approx((-30, 20, -10), abs=0.001)


def test_every_pose_of_the_recording_is_shown_as_it_is() -> None:
    """Also near straight up and down. A rule that held yaw and roll there made jumps of its own when it let go."""
    view = HeadView(NO_FLIPS)
    raw = [angles(*q) for q in MOVE]
    shown = [view.update(*q) for q in MOVE]
    assert sum(abs(pitch) > 80 for _, pitch, _ in raw) == 98
    for now, was in zip(shown, raw):
        assert now == tuple(wrapped(a - center) for a, center in zip(was, raw[0]))
    steps = [abs(wrapped(b[axis] - a[axis])) for a, b in zip(shown, shown[1:]) for axis in (0, 2)]
    assert max(steps) == pytest.approx(65.8, abs=0.1)  # only every 5th message is here; 15.1 in the whole recording


# ------------------------------------------------- Goggles to OpenTrack --


def pose(q: Quaternion, seq: int = 1, us: int = 10_000) -> bytes:
    return struct.pack("<4sHHII4f", b"N3HT", 1, 1, seq, us, *q)


def status(code: int) -> bytes:
    return struct.pack("<4sHHII4f", b"N3HT", 1, 2, code, 0, 0, 0, 0, 0)


def until(check: Callable[[], object], sec: float = 5.0) -> None:
    end = time.monotonic() + sec
    while not check():
        assert time.monotonic() < end, "it didn't happen in time"
        time.sleep(0.005)


class Rig:
    """A tracker between a fake reader on a real local socket and a fake OpenTrack."""

    def __init__(self, monkeypatch: pytest.MonkeyPatch) -> None:
        self.reader = socket.create_server(("127.0.0.1", 0))
        self.reader.settimeout(5)
        self.opentrack = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.opentrack.bind(("127.0.0.1", 0))
        self.opentrack.settimeout(5)
        self.pcs: list[socket.socket] = []
        self.states: list[tuple[str, int]] = []
        self.log: list[str] = []
        self.prepare: Callable[[], str] = lambda: "ok"
        self.asked = 0
        self.cfg = StreamConfig(transport_mode="usb-adb", head_port=self.opentrack.getsockname()[1])
        monkeypatch.setattr(head_tracker, "HEAD_USB_PORT", self.reader.getsockname()[1])
        monkeypatch.setattr(head_tracker, "RETRY_SEC", 0.05)
        self.tracker: HeadTracker | None = None

    def start(self) -> HeadTracker:
        def prepare() -> str:
            self.asked += 1
            return self.prepare()

        self.tracker = HeadTracker(self.cfg, prepare, self.log.append, lambda *state: self.states.append(state))
        self.tracker.start()
        return self.tracker

    def accept(self) -> socket.socket:
        pc = self.reader.accept()[0]
        pc.settimeout(5)
        self.pcs.append(pc)
        return pc

    def packet(self) -> tuple[float, ...]:
        data = self.opentrack.recv(1024)
        assert len(data) == 48
        return struct.unpack("<6d", data)

    def nothing_sent(self, sec: float) -> bool:
        self.opentrack.settimeout(sec)
        try:
            self.opentrack.recv(1024)
            return False
        except TimeoutError:
            return True
        finally:
            self.opentrack.settimeout(5)

    def names(self) -> list[str]:
        """The states without the once-a-second repeats."""
        names = [name for name, _ in self.states]
        return [name for i, name in enumerate(names) if i == 0 or name != names[i - 1]]

    def thread(self) -> threading.Thread:
        assert self.tracker is not None and self.tracker._thread is not None
        return self.tracker._thread

    def close(self) -> None:
        if self.tracker is not None:
            self.tracker.stop()
        for s in (self.reader, self.opentrack, *self.pcs):
            s.close()


@pytest.fixture
def rig(monkeypatch: pytest.MonkeyPatch) -> Iterator[Rig]:
    r = Rig(monkeypatch)
    yield r
    r.close()


def test_packet_is_what_opentrack_reads(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(status(READY) + pose(turned()))
    assert rig.packet() == (0, 0, 0, 0, 0, 0)
    pc.sendall(pose(turned(30, 20, 10)))
    assert rig.packet() == pytest.approx((0, 0, 0, 30, 20, -10), abs=0.001)


def test_the_flips_of_the_settings_count(rig: Rig) -> None:
    rig.cfg.head_invert_yaw = rig.cfg.head_invert_roll = True
    rig.start()
    pc = rig.accept()
    pc.sendall(pose(turned()))
    rig.packet()
    pc.sendall(pose(turned(30, 20, 10)))
    assert rig.packet() == pytest.approx((0, 0, 0, -30, 20, 10), abs=0.001)


def test_on_comes_with_a_pose_and_then_every_second_with_the_rate(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(status(READY))
    time.sleep(0.3)
    assert rig.names() == ["waiting"]
    began = time.monotonic()
    while time.monotonic() < began + 2.3:
        pc.sendall(pose(MOVE[0]))
        time.sleep(0.02)
    ons = [rate for name, rate in rig.states if name == "on"]
    assert rig.names() == ["waiting", "on"]
    assert len(ons) == 3 and ons[0] == 0  # nothing is counted yet
    assert all(20 <= rate <= 52 for rate in ons[1:])  # 50 a second, less when this PC is busy


def test_a_connection_without_data_is_not_on(rig: Rig) -> None:
    """adb forward takes the connection even when nothing listens on the goggles, then closes it."""
    rig.start()
    for _ in range(4):
        rig.accept().close()
    assert rig.names() == ["waiting"]
    assert rig.asked >= 4  # a request can get lost, so each attempt asks again
    assert len(rig.log) == 1
    rig.accept().sendall(pose(MOVE[0]))
    until(lambda: rig.names() == ["waiting", "on"])


def test_a_problem_is_logged_again_after_it_worked(rig: Rig) -> None:
    rig.start()
    for _ in range(2):
        rig.accept().close()
    pc = rig.accept()
    pc.sendall(pose(MOVE[0]))
    rig.packet()
    pc.close()
    rig.accept().close()
    rig.accept()
    assert len(rig.log) == 2


def test_attempts_are_a_second_apart() -> None:
    assert head_tracker.RETRY_SEC == 1.0


def test_only_the_newest_pose_of_a_burst_is_sent(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(pose(turned()))
    rig.packet()
    pc.sendall(b"".join(pose(turned(yaw=i)) for i in range(1, 41)))
    assert rig.packet()[3] == pytest.approx(40, abs=0.001)
    assert rig.nothing_sent(0.3)


def test_a_record_in_pieces_is_put_together(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    data = pose(turned()) + pose(turned(yaw=12))
    for part in (data[:3], data[3:40], data[40:]):
        pc.sendall(part)
        time.sleep(0.05)
    assert rig.packet()[3] == 0
    assert rig.packet()[3] == pytest.approx(12, abs=0.001)


def test_the_counter_and_clock_may_start_over(rig: Rig) -> None:
    """The microseconds start at 0 again after 71 minutes."""
    rig.start()
    pc = rig.accept()
    for yaw, count in ((0, 0xFFFFFFF0), (5, 5), (9, 10_005)):
        pc.sendall(pose(turned(yaw=yaw), seq=count, us=count))
        assert rig.packet()[3] == pytest.approx(yaw, abs=0.001)


def test_a_reconnect_keeps_the_center(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(pose(turned(yaw=100)))
    assert rig.packet()[3] == 0
    pc.close()
    until(lambda: rig.names()[-1] == "lost")
    rig.accept().sendall(status(READY) + pose(turned(yaw=130)))
    assert rig.packet()[3] == pytest.approx(30, abs=0.001)
    until(lambda: rig.names() == ["waiting", "on", "lost", "on"])


@pytest.mark.parametrize("call", ["recv", "sendall"])
def test_a_connection_that_timed_out_is_replaced(rig: Rig, monkeypatch: pytest.MonkeyPatch, call: str) -> None:
    """The cable is out: the system gives the connection up with a TimeoutError, the same type as a wait without data."""
    tracker = rig.start()
    rig.accept().sendall(pose(turned(yaw=100)))
    rig.packet()
    dead, works = tracker._conn, getattr(socket.socket, call)

    def broken(self: socket.socket, *args: object) -> object:
        if self is dead:
            raise TimeoutError(errno.ETIMEDOUT, "the other side didn't answer")
        return works(self, *args)

    monkeypatch.setattr(socket.socket, call, broken)
    rig.accept().sendall(pose(turned(yaw=130)))
    assert rig.packet()[3] == pytest.approx(30, abs=0.001)
    until(lambda: rig.names() == ["waiting", "on", "lost", "on"])
    assert len(rig.log) == 1


def test_no_pose_for_a_second_is_lost_and_sends_nothing(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(pose(turned()))
    rig.packet()
    until(lambda: rig.names()[-1] == "on")
    began = time.monotonic()
    until(lambda: rig.names()[-1] == "lost")
    assert 0.8 < time.monotonic() - began < 1.8
    assert rig.states[-1] == ("lost", 0)
    assert rig.nothing_sent(0.3)
    pc.sendall(pose(turned(yaw=7)))  # the same connection goes on
    assert rig.packet()[3] == pytest.approx(7, abs=0.001)
    until(lambda: rig.names()[-1] == "on")


def test_the_goggles_hear_from_the_pc_every_second(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    arrived = []
    for _ in range(3):
        assert len(pc.recv(16)) == 1
        arrived.append(time.monotonic())
    gaps = [b - a for a, b in zip(arrived, arrived[1:])]
    assert all(0.7 < gap < 2 for gap in gaps)  # the goggles give up after 3 s


@pytest.mark.parametrize("record", [
    struct.pack("<4sHHII4f", b"N3HT", 2, 1, 1, 1, 1, 0, 0, 0),
    struct.pack("<4sHHI", b"N3HT", 2, 2, 0),  # another version may have another length
    b"HTTP/1.1 400 Bad Request\r\n\r\n" + bytes(8),
], ids=["version 2", "short version 2", "no reader of ours"])
def test_another_version_asks_for_the_goggles_menu(rig: Rig, record: bytes) -> None:
    rig.start()
    rig.accept().sendall(record)
    until(lambda: rig.names() == ["waiting", "no_reader"])
    rig.thread().join(2)
    assert not rig.thread().is_alive()
    assert rig.nothing_sent(0.1)
    assert len(rig.log) == 1


def test_busy_and_no_data_are_told_apart(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(status(READY) + status(BUSY))
    until(lambda: rig.names() == ["waiting", "busy"])
    pc.sendall(status(NO_DATA))
    until(lambda: rig.names() == ["waiting", "busy", "lost"])
    assert rig.log == []
    pc.sendall(status(BUSY))
    until(lambda: rig.names()[-1] == "busy")
    pc.sendall(status(REFUSED))
    until(lambda: rig.names()[-1] == "lost")
    assert len(rig.log) == 1
    pc.sendall(pose(MOVE[0]))
    until(lambda: rig.names()[-1] == "on")


def test_busy_ends_with_its_connection(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(status(BUSY))
    until(lambda: rig.names()[-1] == "busy")
    pc.close()
    until(lambda: rig.names() == ["waiting", "busy", "waiting"])


def test_restart_is_tried_again_and_goes_away(rig: Rig) -> None:
    rig.prepare = lambda: "restart" if rig.asked < 4 else "ok"
    rig.start()
    pc = rig.accept()
    assert rig.asked == 4
    until(lambda: rig.names() == ["waiting", "restart", "waiting"])
    assert len(rig.log) == 1
    pc.sendall(pose(MOVE[0]))
    until(lambda: rig.names()[-1] == "on")


def test_no_reader_ends_the_thread(rig: Rig) -> None:
    rig.prepare = lambda: "no_reader"
    rig.start()
    rig.thread().join(2)
    assert not rig.thread().is_alive()
    assert (rig.asked, rig.names(), len(rig.log)) == (1, ["waiting", "no_reader"], 1)


def test_a_failing_prepare_is_logged_once_and_tried_again(rig: Rig) -> None:
    def prepare() -> str:
        if rig.asked < 4:
            raise RuntimeError("the goggles don't answer")
        return "ok"

    rig.prepare = prepare
    rig.start()
    rig.accept()
    assert rig.names() == ["waiting"]
    assert len(rig.log) == 1 and "the goggles don't answer" in rig.log[0]


def test_an_unknown_opentrack_address_asks_nothing_of_the_goggles(rig: Rig, monkeypatch: pytest.MonkeyPatch) -> None:
    def unknown(*_a: object) -> None:
        raise socket.gaierror(11001, "getaddrinfo failed")

    monkeypatch.setattr(socket, "getaddrinfo", unknown)
    rig.cfg.head_host = "game-pc"
    rig.start()
    time.sleep(0.3)
    assert rig.asked == 0
    assert rig.names() == ["waiting", "no_address"]
    assert len(rig.log) == 1 and "game-pc" in rig.log[0]


def test_an_address_found_later_is_no_problem_any_more(rig: Rig, monkeypatch: pytest.MonkeyPatch) -> None:
    lookup, tries = socket.getaddrinfo, []

    def second_time(host: str, *args: int) -> object:
        tries.append(host)
        if len(tries) == 1:
            raise socket.gaierror(11001, "getaddrinfo failed")
        return lookup("127.0.0.1", *args)

    def prepare() -> str:  # takes up to 5 s on the goggles, and the address is no longer the problem
        assert rig.names() == ["waiting", "no_address", "waiting"]
        return "ok"

    monkeypatch.setattr(socket, "getaddrinfo", second_time)
    rig.cfg.head_host, rig.prepare = "game-pc", prepare
    rig.start()
    rig.accept().sendall(pose(MOVE[0]))
    until(lambda: rig.names() == ["waiting", "no_address", "waiting", "on"])
    assert len(rig.log) == 1


def test_nobody_at_the_opentrack_port_is_no_problem(rig: Rig) -> None:
    rig.start()
    pc = rig.accept()
    rig.opentrack.close()
    for _ in range(20):
        pc.sendall(pose(MOVE[0]))
        time.sleep(0.01)
    until(lambda: rig.names() == ["waiting", "on"])
    assert rig.log == []


def test_stop_ends_the_connection_and_says_nothing(rig: Rig) -> None:
    tracker = rig.start()
    pc = rig.accept()
    pc.sendall(pose(MOVE[0]))
    until(lambda: rig.names()[-1] == "on")
    began = time.monotonic()
    tracker.stop()
    assert time.monotonic() - began < 1
    assert not rig.thread().is_alive()
    try:
        while pc.recv(16):
            pass  # the bytes of each second
    except ConnectionError:
        pass  # closed as well
    assert rig.names() == ["waiting", "on"]
    assert rig.log == []


def test_stop_is_quick_while_prepare_hangs(rig: Rig) -> None:
    go_on = threading.Event()

    def prepare() -> str:
        go_on.wait(10)
        return "ok"

    rig.prepare = prepare
    tracker = rig.start()
    until(lambda: rig.asked == 1)
    began = time.monotonic()
    tracker.stop()
    assert time.monotonic() - began < 2
    assert rig.thread().is_alive()
    states = list(rig.states)
    go_on.set()  # adb answers after all
    rig.thread().join(2)
    assert not rig.thread().is_alive()
    rig.reader.settimeout(0.3)
    with pytest.raises(TimeoutError):
        rig.reader.accept()
    assert rig.states == states
    assert rig.log == []


@pytest.mark.parametrize("found", [True, False])
def test_a_late_lookup_asks_nothing_of_the_goggles(rig: Rig, monkeypatch: pytest.MonkeyPatch, found: bool) -> None:
    """prepare would start a reader and put the ADB forward back after the stream has cleaned both up."""
    looking, go_on, lookup = threading.Event(), threading.Event(), socket.getaddrinfo

    def slow(host: str, *args: int) -> object:
        looking.set()
        go_on.wait(10)
        if not found:
            raise socket.gaierror(11001, "getaddrinfo failed")
        return lookup("127.0.0.1", *args)

    monkeypatch.setattr(socket, "getaddrinfo", slow)
    rig.cfg.head_host = "game-pc"
    tracker = rig.start()
    assert looking.wait(5)
    began = time.monotonic()
    tracker.stop()
    assert time.monotonic() - began < 2
    assert rig.thread().is_alive()
    go_on.set()
    rig.thread().join(2)
    assert not rig.thread().is_alive()
    assert (rig.asked, rig.names(), rig.log) == (0, ["waiting"], [])


@pytest.mark.parametrize("answer", ["restart", "no_reader", "error"])
def test_a_late_answer_is_not_reported(rig: Rig, answer: str) -> None:
    go_on = threading.Event()

    def prepare() -> str:
        go_on.wait(10)
        if answer == "error":
            raise RuntimeError("adb took too long")
        return answer

    rig.prepare = prepare
    tracker = rig.start()
    until(lambda: rig.asked == 1)
    tracker.stop()
    go_on.set()
    rig.thread().join(2)
    assert not rig.thread().is_alive()
    assert (rig.names(), rig.log) == (["waiting"], [])


def test_stop_is_quick_while_connecting(rig: Rig, monkeypatch: pytest.MonkeyPatch) -> None:
    """A full listener doesn't answer on Linux; Windows takes 2 s to give up on it."""
    full = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    full.bind(("127.0.0.1", 0))
    full.listen(0)
    waiting = [socket.socket(socket.AF_INET, socket.SOCK_STREAM) for _ in range(4)]
    try:
        for s in waiting:
            s.setblocking(False)
            s.connect_ex(full.getsockname())
        time.sleep(0.1)
        monkeypatch.setattr(head_tracker, "HEAD_USB_PORT", full.getsockname()[1])
        tracker = rig.start()
        until(lambda: rig.asked == 1)
        time.sleep(0.2)
        assert rig.asked == 1  # still at the first connection
        began = time.monotonic()
        tracker.stop()
        assert time.monotonic() - began < 2
        rig.thread().join(4)
        assert not rig.thread().is_alive()
        assert (rig.names(), rig.log) == (["waiting"], [])
    finally:
        for s in (full, *waiting):
            s.close()


def test_stop_before_start_does_nothing(rig: Rig) -> None:
    HeadTracker(rig.cfg, lambda: "ok", rig.log.append, lambda *_: None).stop()


@pytest.mark.parametrize("before", ["start", "stop"])
def test_a_tracker_runs_only_once(rig: Rig, before: str) -> None:
    tracker = rig.start()
    if before == "stop":
        tracker.stop()
    with pytest.raises(RuntimeError):
        tracker.start()


# ------------------------------------------------- Things that should not happen --


@pytest.mark.parametrize("bad", [
    (float("nan"), 0.0, 0.0, 0.0), (1.0, 0.0, float("inf"), 0.0), (0.0, 0.0, 0.0, 0.0), (0.9, 0.0, 0.0, 0.0),
    (1.1, 0.0, 0.0, 0.0),
], ids=["nan", "inf", "zero", "short", "long"])
def test_a_broken_pose_is_left_out(rig: Rig, bad: Quaternion) -> None:
    rig.start()
    pc = rig.accept()
    pc.sendall(pose(bad))
    assert rig.nothing_sent(0.2)
    assert rig.names() == ["waiting"]
    pc.sendall(pose(turned(yaw=10)))
    assert rig.packet()[3] == 0  # the first good one is the center
    pc.sendall(pose(turned(yaw=15)) + pose(bad))
    assert rig.packet()[3] == pytest.approx(5, abs=0.001)
    assert (rig.asked, rig.log) == (1, [])


def test_an_unexpected_error_is_logged_and_tracking_goes_on(rig: Rig) -> None:
    tracker = rig.start()
    works, calls = tracker.view.update, []

    def fails_once(*q: float) -> tuple[float, float, float]:
        calls.append(q)
        if len(calls) == 1:
            raise ZeroDivisionError("nobody thought of this")
        return works(*q)

    tracker.view.update = fails_once  # type: ignore[method-assign]
    rig.accept().sendall(pose(MOVE[0]))
    pc = rig.accept()
    assert len(rig.log) == 1 and "nobody thought of this" in rig.log[0]
    pc.sendall(pose(MOVE[0]))
    rig.packet()
    until(lambda: rig.names() == ["waiting", "on"])


@pytest.mark.parametrize("broken", ["state", "state and log"])
def test_a_broken_callback_does_not_stop_the_poses(rig: Rig, broken: str) -> None:
    log: list[str] = []

    def on_state(*_a: object) -> None:
        raise OSError("nowhere to print")

    def on_log(text: str) -> None:
        log.append(text)
        if broken == "state and log":
            raise OSError("nowhere to print")

    rig.tracker = HeadTracker(rig.cfg, lambda: "ok", on_log, on_state)
    rig.tracker.start()
    pc = rig.accept()
    for yaw in (0, 5, 9):
        pc.sendall(pose(turned(yaw=yaw)))
        assert rig.packet()[3] == pytest.approx(yaw, abs=0.001)
    assert len(log) == 1 and "nowhere to print" in log[0]  # once, not with every state


def test_a_connection_that_went_quiet_is_replaced_once(rig: Rig, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(head_tracker, "QUIET_SEC", 0.5)
    rig.start()
    pc = rig.accept()
    pc.sendall(status(READY) + pose(turned(yaw=100)))
    rig.packet()
    pc = rig.accept()
    assert len(rig.log) == 1
    pc.sendall(status(READY))
    rig.reader.settimeout(1.2)
    with pytest.raises(TimeoutError):  # no pose came here, so the goggles' own restarts are left alone
        rig.reader.accept()
    pc.sendall(pose(turned(yaw=130)))
    assert rig.packet()[3] == pytest.approx(30, abs=0.001)
    assert rig.asked == 2


@pytest.mark.parametrize("code", [BUSY, NO_DATA, REFUSED])
def test_a_reader_that_said_why_keeps_its_connection(rig: Rig, monkeypatch: pytest.MonkeyPatch, code: int) -> None:
    """The goggles restart their stream themselves and say each of these only once. A new connection would begin their
    count again."""
    monkeypatch.setattr(head_tracker, "QUIET_SEC", 0.6)
    rig.start()
    pc = rig.accept()
    pc.sendall(pose(turned()))
    rig.packet()
    time.sleep(0.3)
    pc.sendall(status(code))
    rig.reader.settimeout(1.5)
    with pytest.raises(TimeoutError):
        rig.reader.accept()
    pc.sendall(pose(turned(yaw=7)))
    assert rig.packet()[3] == pytest.approx(7, abs=0.001)


def test_the_goggles_have_time_to_say_why() -> None:
    """The longest way to "no data": two starts fail, three bring nothing, and each takes as long as it may."""
    source = "".join((Path(__file__).parents[1] / "device" / "analog-sdr" / name).read_text(encoding="utf-8")
                     for name in ("n3_head.h", "n3_head_rx.c"))
    tries, retry, cmd = (int(re.search(rf"#define {name} (\d+)", source)[1])  # type: ignore[index]
                         for name in ("HEAD_TRIES", "HEAD_RETRY_MS", "CMD_MS"))
    assert head_tracker.QUIET_SEC * 1000 > (2 * tries - 1) * (retry + cmd) + retry


@pytest.mark.parametrize("port", [head_tracker.HEAD_PORT, head_tracker.HEAD_USB_PORT])
def test_the_video_port_is_never_taken_for_the_reader(port: int) -> None:
    """The receiver takes the newest connection, so the tracker would push the picture out."""
    with pytest.raises(ValueError, match=str(port)):
        HeadTracker(StreamConfig(port=port), lambda: "ok", print, lambda *_: None)


def test_adb_never_takes_the_forwarded_port_for_an_emulator() -> None:
    """adb connects to every odd port from 5555 to 5585 on the PC by itself. The reader takes each connection for a
    new PC and drops ours: with 5573 there, a third of the poses were lost (seen on the goggles)."""
    usb, fast = (HeadTracker(StreamConfig(transport_mode=mode), lambda: "ok", print, lambda *_: None)._goggles
                 for mode in ("usb-adb", "rndis-tcp"))
    assert usb == ("127.0.0.1", head_tracker.HEAD_USB_PORT)
    assert fast == (StreamConfig().host, head_tracker.HEAD_PORT)
    assert not 5554 <= head_tracker.HEAD_USB_PORT <= 5585
