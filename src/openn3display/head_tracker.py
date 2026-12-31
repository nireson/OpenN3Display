# SPDX-License-Identifier: GPL-3.0-or-later
"""Head tracking for PC games: the goggles' orientation, sent to OpenTrack over UDP.

The reader on the goggles (device/analog-sdr/n3_head_rx.c) passes on about 100 poses a second over TCP. This has its own
connection and its own thread, so a fault here never touches the video.

The OpenTrack sender, the center, the states and the settings come from Fotograf38/OpenN3Display (GPL-3.0-or-later),
commit c9acc0edc6011c17097af82c0b57f9943d810251, and were changed for this source.
"""

from __future__ import annotations

import math
import socket
import struct
import threading
import time
from typing import Any, Callable, Literal

from .config import StreamConfig
from .device import HEAD_PORT, HEAD_USB_PORT, DeviceController

HeadState = Literal["", "waiting", "on", "lost", "busy", "restart", "no_reader", "no_address"]

# One record from the goggles, as in n3_head.h: magic, version, kind, counter, microseconds, w, x, y, z.
_RECORD = struct.Struct("<4sHHII4f")
_RECORD_START = struct.pack("<4sH", b"N3HT", 1)
_POSE, _STATUS = 1, 2
_BUSY, _NO_DATA, _REFUSED = 1, 2, 3  # in the counter field of a status; 0 only says that the reader is there
_PACKET = struct.Struct("<6d")  # OpenTrack's "UDP over network": x, y, z, yaw, pitch, roll

RETRY_SEC = 1.0
CONNECT_SEC = 2.0
PING_SEC = 1.0  # the goggles count the PC as gone after 3 s of silence
STALE_SEC = 1.0
TICK_SEC = 0.1  # how long a wait for data may delay everything else
STOP_SEC = 1.0
# An open connection on which poses came and then nothing at all: dead, connect again. The goggles restart their stream
# by themselves and report a failure after up to 5 starts of HEAD_RETRY_MS + CMD_MS each and one more HEAD_RETRY_MS, so
# 32 s (HEAD_TRIES is 3; n3_head.h, n3_head_rx.c). A new connection begins that count again, so it must come later.
QUIET_SEC = 40.0

NEEDS_MENU = "Needs the goggles menu. Install or update it on the Analog page."
_NO_READER = f"Head tracking: {NEEDS_MENU}"
_RESTART = "Head tracking: nothing on the goggles started its reader. Restart the goggles."
_START_REFUSED = "Head tracking: the goggles refused to start their orientation stream. Trying again."


def angles(w: float, x: float, y: float, z: float) -> tuple[float, float, float]:
    """Yaw, pitch and roll in degrees. Right, up and the right ear down are positive."""
    return (
        math.degrees(math.atan2(2 * (w * z + x * y), 1 - 2 * (y * y + z * z))),
        math.degrees(math.asin(max(-1.0, min(1.0, 2 * (w * y - z * x))))),
        math.degrees(math.atan2(2 * (w * x + y * z), 1 - 2 * (x * x + y * y))),
    )


def _wrap180(angle: float) -> float:
    return (angle + 180.0) % 360.0 - 180.0


class HeadView:
    """Turns poses into angles from the center. The first pose is the center. Safe to use from two threads."""

    _AXES = ("yaw", "pitch", "roll")

    def __init__(self, flips: tuple[bool, bool, bool]) -> None:
        self._lock = threading.Lock()
        self._flips = list(flips)
        self._center: tuple[float, float, float] | None = None

    def update(self, w: float, x: float, y: float, z: float) -> tuple[float, float, float]:
        raw = angles(w, x, y, z)
        with self._lock:
            if self._center is None:
                self._center = raw
            yaw, pitch, roll = (
                _wrap180(zero - value if flip else value - zero)
                for value, zero, flip in zip(raw, self._center, self._flips)
            )
        return yaw, pitch, roll

    def recenter(self) -> None:
        """The next pose is straight ahead and level."""
        with self._lock:
            self._center = None

    def flip(self, axis: Literal["yaw", "pitch", "roll"], on: bool) -> None:
        with self._lock:
            self._flips[self._AXES.index(axis)] = on


class _OtherReader(Exception):
    """What answers on the port doesn't speak our record version."""


class HeadTracker:
    """Gets the poses from the goggles and passes each one on at once, until stop().

    ``prepare`` runs before each connection attempt and gets the reader on the goggles going. ``on_state`` gets the
    state and the poses of the last second, once a second while it is "on"; 0 when it has just begun. All three
    callbacks run on the tracker's thread, and none of them starts after stop() has returned. A tracker runs once.
    """

    def __init__(self, cfg: StreamConfig, prepare: Callable[[], str],
                 on_log: Callable[[str], None], on_state: Callable[[HeadState, int], None]) -> None:
        if cfg.port in (HEAD_PORT, HEAD_USB_PORT):  # its receiver would take us for a new PC and drop the picture
            raise ValueError(f"port {cfg.port} belongs to head tracking, but the settings use it for the picture")
        self.view = HeadView((cfg.head_invert_yaw, cfg.head_invert_pitch, cfg.head_invert_roll))
        self._goggles = (cfg.effective_host(), HEAD_USB_PORT if cfg.transport_mode == "usb-adb" else HEAD_PORT)
        self._opentrack = (cfg.head_host, cfg.head_port)
        self._target: Any = None  # the same as an address, looked up once and not for every pose
        self._prepare = prepare
        self._on_log = on_log
        self._on_state = on_state
        self._thread: threading.Thread | None = None
        self._stop = threading.Event()
        self._lock = threading.Lock()  # so that no connection is made after stop() has looked for one
        self._conn: socket.socket | None = None
        self._state: HeadState = ""
        self._told: set[str] = set()  # problems logged since the last pose
        self._send_failed = self._show_failed = False
        self._flowing = False  # poses came on this connection, and no reason why they stopped
        self._last_pose = 0.0
        self._count, self._count_from = 0, 0.0  # poses since then

    @property
    def stopped(self) -> bool:
        return self._stop.is_set()

    def start(self) -> None:
        if self._thread is not None or self.stopped:
            raise RuntimeError("this head tracker has already run")
        self._thread = threading.Thread(target=self._run, name="head-tracker", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        with self._lock:
            self._stop.set()
            if self._conn is not None:
                self._conn.close()  # ends a connection attempt and a wait for data
        # prepare may hang in adb for much longer. Such a thread is left alone: it only ends once adb answers.
        if self._thread is not None and self._thread is not threading.current_thread():
            self._thread.join(STOP_SEC)

    # ------------------------------------------------------------ State --

    def _set(self, state: HeadState, rate: int = 0) -> None:
        if self._stop.is_set() or (state == self._state and state != "on"):
            return
        self._state = state
        try:
            self._on_state(state, rate)
            self._show_failed = False
        except Exception as exc:  # the poses matter more than the display
            if not self._show_failed:
                self._log(f"Head tracking: couldn't show its state ({exc}).")
            self._show_failed = True

    def _trying(self) -> None:
        """No connection now: what "on", "busy" or "restart" said is over."""
        self._set("lost" if self._state in ("on", "lost") else "waiting")

    def _problem(self, text: str) -> None:
        if text not in self._told and not self._stop.is_set():
            self._told.add(text)
            self._log(text)

    def _log(self, text: str) -> None:
        try:
            self._on_log(text)
        except Exception:
            pass  # there is nobody left to tell

    # ----------------------------------------------------------- Thread --

    def _run(self) -> None:
        self._set("waiting")
        again = True
        while again and not self._stop.is_set():
            try:
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as out:
                    again = self._attempt(out)
            except Exception as exc:  # nobody thought of this one, but it must not end the thread without a word
                self._trying()
                self._problem(f"Head tracking: {type(exc).__name__}: {exc}. Trying again.")
            if again:
                self._stop.wait(RETRY_SEC)

    def _attempt(self, out: socket.socket) -> bool:
        """Prepare, connect and pass poses on until the connection ends. False: trying again can't help."""
        if self._target is None:
            try:
                self._target = socket.getaddrinfo(*self._opentrack, socket.AF_INET, socket.SOCK_DGRAM)[0][4]
            except (OSError, UnicodeError) as exc:  # UnicodeError: a name such as "a..b"
                self._set("no_address")
                self._problem(f"Head tracking: can't find OpenTrack's address {self._opentrack[0]} ({exc}). Trying again.")
                return True
            self._trying()  # the goggles may take seconds to answer, and the address is fine now
        if self._stop.is_set():  # the lookup can take longer than stop() waits
            return False
        try:
            answer = self._prepare()
        except Exception as exc:  # whatever adb runs into, the next attempt may work
            self._trying()
            self._problem(f"Head tracking: {str(exc).rstrip('.')}. Trying again.")
            return True
        if answer == "no_reader":
            self._set("no_reader")
            self._problem(_NO_READER)
            return False
        if answer == "restart":
            self._set("restart")
            self._problem(_RESTART)
            return True
        self._trying()
        try:
            self._follow(out)
            why = "the goggles closed the connection"
        except _OtherReader:
            self._set("no_reader")
            self._problem(_NO_READER)
            return False
        except (OSError, UnicodeError) as exc:
            why = f"no connection to the goggles ({exc})"
        self._trying()
        self._problem(f"Head tracking: {why}. Trying again.")
        return True

    def _follow(self, out: socket.socket) -> None:
        """Pass poses on until the goggles close the connection."""
        with self._lock:
            if self._stop.is_set():
                return
            conn = self._conn = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        with conn:
            conn.settimeout(CONNECT_SEC)
            conn.connect(self._goggles)
            conn.settimeout(TICK_SEC)
            rest, ping_at, heard = b"", 0.0, time.monotonic()
            self._flowing = False
            while not self._stop.is_set():
                now = time.monotonic()
                self._check_rate(now)
                if self._flowing and now - heard >= QUIET_SEC:
                    raise TimeoutError(f"nothing came for {QUIET_SEC:.0f} s")
                try:
                    if now >= ping_at:
                        conn.sendall(b"\0")
                        ping_at = now + PING_SEC
                    data = conn.recv(65536)
                except TimeoutError as exc:
                    if exc.errno is None:  # only our own tick
                        continue
                    raise  # the system gave the connection up, and every further call would fail at once
                except ConnectionError:  # Windows reports the same end in several ways, and it is one problem
                    return
                if not data:
                    return
                heard = now
                rest = self._take(out, rest + data)

    def _take(self, out: socket.socket, data: bytes) -> bytes:
        """Handle every whole record. Returns the rest."""
        poses = []
        while data:
            # Before the length: another version may have shorter records.
            if data[:len(_RECORD_START)] != _RECORD_START[:len(data)]:
                raise _OtherReader
            if len(data) < _RECORD.size:
                break
            _, _, kind, counter, _, *quaternion = _RECORD.unpack_from(data)
            data = data[_RECORD.size:]
            if kind == _POSE:
                if 0.98 <= sum(v * v for v in quaternion) <= 1.02:  # as head_parse in n3_head.h; NaN fails as well
                    poses.append(quaternion)
                    self._flowing = True
            elif kind == _STATUS:
                self._status(counter)
        if poses:
            self._pose(out, poses[-1], len(poses))  # the older ones would only make the view late
        return data

    def _status(self, code: int) -> None:
        if code in (_BUSY, _NO_DATA, _REFUSED):
            self._flowing = False  # each is said once, and then silence is normal
        if code == _BUSY:
            self._set("busy")
        elif code in (_NO_DATA, _REFUSED):
            self._set("lost")
            if code == _REFUSED:
                self._problem(_START_REFUSED)

    def _pose(self, out: socket.socket, quaternion: list[float], count: int) -> None:
        yaw, pitch, roll = self.view.update(*quaternion)
        if self._stop.is_set():
            return
        try:
            # OpenTrack counts roll to the left as positive.
            out.sendto(_PACKET.pack(0.0, 0.0, 0.0, yaw, pitch, -roll), self._target)
            self._send_failed = False
        except OSError as exc:
            if not self._send_failed:
                self._log(f"Head tracking: couldn't send to OpenTrack at {self._opentrack[0]}:{self._opentrack[1]} ({exc}).")
            self._send_failed = True
        self._told.clear()
        self._last_pose = now = time.monotonic()
        self._count += count
        if self._state != "on":
            self._count, self._count_from = count, now
            self._set("on")

    def _check_rate(self, now: float) -> None:
        if self._state != "on":
            return
        if now - self._last_pose >= STALE_SEC:
            self._set("lost")
        elif now - self._count_from >= 1.0:
            rate = round(self._count / (now - self._count_from))
            self._count, self._count_from = 0, now
            self._set("on", rate)


def prepare_reader(dev: DeviceController, stopped: Callable[[], bool]) -> str:
    """A HeadTracker's ``prepare``: start the reader and, for "Plug and play", open the way to it."""
    answer = dev.start_head_reader()
    # The goggles take up to 5 s for their answer, and stop() doesn't wait for that long.
    if answer == "ok" and dev.cfg.transport_mode == "usb-adb" and not stopped():
        try:
            ok, msg = dev.setup_usb_forward(HEAD_USB_PORT, HEAD_PORT)
        finally:  # also when adb took too long: it may have done it all the same
            if stopped():
                dev.remove_usb_forward(HEAD_USB_PORT)  # end_tracking may have looked before it was there
        if not ok and not stopped():
            raise RuntimeError(msg)
    return answer


def end_tracking(tracker: HeadTracker, dev: DeviceController, on_log: Callable[[str], None]) -> None:
    """Stop the tracker and take back what prepare_reader did. Never raises: the DJI screen comes back after this."""
    steps: list[Callable[[], object]] = [tracker.stop, dev.cancel_head_start]
    if dev.cfg.transport_mode == "usb-adb":
        steps.append(lambda: dev.remove_usb_forward(HEAD_USB_PORT))
    for step in steps:
        for _ in range(2):
            try:
                step()
            except KeyboardInterrupt:  # a second Ctrl+C on the command line cut this step off, so do it once more
                continue
            except Exception as exc:
                on_log(f"Head tracking didn't stop cleanly: {exc}")
            break
