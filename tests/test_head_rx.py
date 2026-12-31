# SPDX-License-Identifier: GPL-3.0-or-later
"""The head tracking reader (device/analog-sdr/n3_head_rx.c), run as a program.

It is built for a folder, a port and a bus address of its own, with a script in place of dji_mb_ctrl. What matters
most: whatever happens to the reader, DJI's orientation stream gets its stop. When to start and stop is tested
without a program in test_n3_head.c."""
from __future__ import annotations

from collections.abc import Callable, Iterator
import contextlib
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

import pytest

pytestmark = pytest.mark.skipif(not sys.platform.startswith("linux"), reason="needs fork and abstract sockets")

SOURCE = Path(__file__).resolve().parents[1] / "device" / "analog-sdr" / "n3_head_rx.c"
START, STOP = "0100000000", "0000000000"
POSE, STATUS = 1, 2
READY, BUSY, NO_DATA, REFUSED = 0, 1, 2, 3
RECORD = struct.Struct("<4sHHII4f")
QUAT = (0.5, -0.5, 0.5, -0.5)

# Commands that were not answered: (exit code, first byte of the answer). DJI's program gives 0 for a refused one too.
NOT_ANSWERED = [(1, "none"), (0, "03"), (0, "none"), (1, "00")]

# Stands in for dji_mb_ctrl: notes its last argument, prints what DJI's program prints (as recorded, on both outputs)
# and exits. ctrl.rc holds the exit code and the answer. ctrl.slow holds it up before that, ctrl.hang for good after the
# answer (exec: killing it leaves no sleep behind). With ctrl.many it prints 200 KB before the answer and after it, with
# ctrl.child it leaves a child that keeps its outputs open. Any other call than DJI's goes to ctrl.bad.
# It reads its answer before it notes anything: a test that sees the line may change ctrl.rc for the next call.
CTRL = """#!/bin/sh
cd "{folder}" || exit 9
for last; do :; done
[ "$*" = "-S test -R diag -g 25 -t 2 -s 0x15 -c 0x31 $last" ] || echo "$*" >>ctrl.bad
[ ! -f ctrl.slow ] || sleep 1
read -r rc data <ctrl.rc
echo "$last" >>ctrl.log
line="2026-12-28 11:27:40.826  9088  9088 DUSS44 :dlsym duss_hal_attach_vdec error: undefined symbol: duss_hal_attach_vdec"
i=0
while [ $i -lt 15 ]; do
    echo "$line"
    echo "$line" >&2
    i=$((i + 1))
done
many() {{
    [ ! -f ctrl.many ] || {{ yes "$line" | head -c 200000; echo; }}
}}
many
echo "Send message, from machine 0x900 host 1e07, to machine 0 host 1902, msg_id: 00150031, len: 5, seq_id: 1, data:"
echo "  00 00 00 00 00 "
if [ "$data" != none ]; then
    echo "Resp message, len = 1, data:"
    echo "  $data "
fi
many
if [ -f ctrl.child ]; then
    sleep 5 &
fi
[ ! -f ctrl.hang ] || exec sleep 60
exit "$rc"
"""

# Built into the program: fsync fails while the file fsync.bad is there.
FSYNC = """#include <errno.h>
#include <unistd.h>
static inline int test_fsync(int fd)
{
    if (access(HEAD_DIR "/fsync.bad", F_OK) != 0) return fsync(fd);
    errno = ENOSPC;
    return -1;
}
#define fsync test_fsync
"""


def wait_for(what: Callable[[], object], seconds: float, why: str) -> None:
    end = time.monotonic() + seconds
    while not what():
        assert time.monotonic() < end, f"not within {seconds} s: {why}"
        time.sleep(0.02)


def free_port() -> int:
    # Below the range Linux takes for outgoing connections: one of those could connect to itself.
    first = 20000 + os.getpid() % 5000
    for port in range(first, first + 2000):
        with socket.socket() as s, contextlib.suppress(OSError):
            s.bind(("127.0.0.1", port))
            return port
    pytest.fail("no free port")


def message(seq: int, us: int = 0) -> bytes:
    """One of DJI's orientation messages, 50 bytes."""
    head = b"\x21\x12\xad\xde" + bytes(8) + struct.pack("<I", seq) + b"\x32\x00\x15\x00" + struct.pack("<I", 26)
    return head + struct.pack("<4f", *QUAT) + struct.pack("<IIH", us, 0, 100)


class Pc:
    """The app's side of the connection."""

    def __init__(self, port: int, room: int | None = None) -> None:
        self.sock = socket.socket()
        if room:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, room)
        self.sock.settimeout(5)
        self.sock.connect(("127.0.0.1", port))
        self._silent = threading.Event()

    def record(self) -> tuple[int, int, int, tuple[float, ...]]:
        """(kind, counter, microseconds, quaternion) of the next record."""
        data = b""
        while len(data) < RECORD.size:
            got = self.sock.recv(RECORD.size - len(data))
            assert got, "the reader closed the connection"
            data += got
        magic, version, kind, counter, us, *q = RECORD.unpack(data)
        assert (magic, version) == (b"N3HT", 1)
        return kind, counter, us, tuple(q)

    def status(self) -> int:
        """The next status, poses in between are skipped."""
        while True:
            kind, counter, us, q = self.record()
            if kind == STATUS:
                assert (us, q) == (0, (0.0, 0.0, 0.0, 0.0))
                return counter

    def keep_alive(self) -> None:
        def beat() -> None:
            with contextlib.suppress(OSError):
                while not self._silent.wait(0.5):
                    self.sock.sendall(b".")
        threading.Thread(target=beat, daemon=True).start()

    def closed_by_reader(self) -> bool:
        """Reads what is left. True once the reader has closed; a timeout raises."""
        try:
            while self.sock.recv(4096):
                pass
        except ConnectionResetError:
            pass
        return True

    def close(self) -> None:
        self._silent.set()
        self.sock.close()


class Reader:
    """The program with its folder, its bus address and the script it calls."""

    def __init__(self, folder: Path) -> None:
        self.dir = folder / "odji"
        self.dir.mkdir()
        self.exe = folder / "n3_head_rx"
        self.port = free_port()
        self.bus = f"/openn3display/test/{os.getpid()}/{self.port}"
        self.on, self.stop_file = self.dir / "head_on", self.dir / "head_stop"
        self.boot = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        ctrl = folder / "ctrl.sh"
        ctrl.write_text(CTRL.format(folder=self.dir))
        ctrl.chmod(0o755)
        (folder / "fsync.h").write_text(FSYNC)
        self.answer(0, "00")
        gcc = shutil.which("gcc") or shutil.which("cc")
        if not gcc:
            pytest.skip("Host C compiler unavailable")
        subprocess.run(
            [gcc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-D_GNU_SOURCE=", "-include", str(folder / "fsync.h"),
             *os.environ.get("N3_TEST_CFLAGS", "").split(),
             f'-DHEAD_DIR="{self.dir}"', f'-DHEAD_CTRL="{ctrl}"', f'-DHEAD_BUS="{self.bus}"', f"-DHEAD_PORT={self.port}",
             str(SOURCE), "-o", str(self.exe)],
            check=True, timeout=120)
        self._pcs: list[Pc] = []
        self._runs: list[subprocess.Popen[bytes]] = []

    def answer(self, rc: int, data: str) -> None:
        """What dji_mb_ctrl exits with from now on, and the first byte of DJI's answer or "none". Renamed into place:
        the script may read it right now."""
        new = self.dir / "ctrl.rc.new"
        new.write_text(f"{rc} {data}\n")
        new.replace(self.dir / "ctrl.rc")

    def run(self, *args: str) -> subprocess.Popen[bytes]:
        p = subprocess.Popen([str(self.exe), *args], stdin=subprocess.DEVNULL)
        self._runs.append(p)
        return p

    def connect(self, room: int | None = None) -> Pc:
        end = time.monotonic() + 5
        while True:
            try:
                pc = Pc(self.port, room)
                break
            except ConnectionRefusedError:
                assert time.monotonic() < end, f"nothing listens; log:\n{self.log()}"
                time.sleep(0.02)
        self._pcs.append(pc)
        return pc

    def sent(self) -> list[str]:
        """The commands that were given, in order."""
        try:
            return (self.dir / "ctrl.log").read_text().split()
        except FileNotFoundError:
            return []

    def log(self) -> str:
        try:
            return (self.dir / "head_rx.log").read_text()
        except FileNotFoundError:
            return ""

    def wait_sent(self, want: list[str], seconds: float) -> None:
        wait_for(lambda: len(self.sent()) >= len(want), seconds, f"{want}, got {self.sent()}; log:\n{self.log()}")
        assert self.sent() == want, self.log()

    def wait_gone(self, seconds: float) -> None:
        wait_for(lambda: not self.pids(), seconds, f"no process left; log:\n{self.log()}")

    def pids(self) -> dict[int, int]:
        """pid -> parent's pid of every process that runs the program. Dead ones have no exe any more."""
        found = {}
        for p in Path("/proc").iterdir():
            if p.name.isdigit():
                with contextlib.suppress(OSError):
                    if os.readlink(p / "exe") == str(self.exe):
                        found[int(p.name)] = int((p / "stat").read_text().rpartition(")")[2].split()[1])
        return found

    def worker(self, parent: subprocess.Popen[bytes]) -> int:
        found: list[int] = []

        def look() -> bool:
            found[:] = [pid for pid, ppid in self.pids().items() if ppid == parent.pid]
            return len(found) == 1
        wait_for(look, 5, "one worker")
        return found[0]

    def bus_socket(self) -> socket.socket:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.settimeout(2)
        return s

    @contextlib.contextmanager
    def poses(self) -> Iterator[None]:
        """100 messages a second for as long as the reader takes them, as DJI's service sends them."""
        done = threading.Event()

        def send() -> None:
            with self.bus_socket() as s:
                seq = 0
                while not done.wait(0.01):
                    with contextlib.suppress(OSError):  # nobody listens (yet, or any more)
                        s.sendto(message(seq), "\0" + self.bus)
                        seq += 1
        t = threading.Thread(target=send, daemon=True)
        t.start()
        try:
            yield
        finally:
            done.set()
            t.join(5)

    def clean_up(self) -> None:
        for pc in self._pcs:
            pc.close()
        end = time.monotonic() + 5
        while self.pids() and time.monotonic() < end:  # again: a parent may have made another child meanwhile
            for pid in self.pids():
                with contextlib.suppress(ProcessLookupError):
                    os.kill(pid, signal.SIGKILL)
            time.sleep(0.02)
        for p in self._runs:
            p.wait(5)


@pytest.fixture
def rx(tmp_path: Path) -> Iterator[Reader]:
    reader = Reader(tmp_path.resolve())
    try:
        yield reader
    finally:
        reader.clean_up()
    bad = reader.dir / "ctrl.bad"
    assert not bad.exists(), bad.read_text()


def test_the_stand_in_knows_its_answer_before_it_shows_its_line(rx: Reader) -> None:
    rc = rx.dir / "ctrl.rc"
    rc.unlink()
    os.mkfifo(rc)
    p = subprocess.Popen([str(rx.dir.parent / "ctrl.sh"), *"-S test -R diag -g 25 -t 2 -s 0x15 -c 0x31".split(), STOP],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    with rc.open("w") as f:  # waits until the script opens it too
        assert rx.sent() == []
        f.write("1 03\n")
    out, _ = p.communicate(timeout=5)
    assert p.returncode == 1 and rx.sent() == [STOP]
    assert out.endswith("data:\n  00 00 00 00 00 \nResp message, len = 1, data:\n  03 \n") and len(out.splitlines()) == 34


def test_poses_arrive_and_the_stream_stops_when_the_pc_leaves(rx: Reader) -> None:
    parent = rx.run()
    pc = rx.connect()
    assert pc.status() == READY
    rx.wait_sent([START], 2)
    assert rx.on.read_text() == f"{rx.boot} {parent.pid}\n"
    with rx.bus_socket() as s:
        for i in range(50):  # each one is read before the next: the reader drops poses when the socket is full
            s.sendto(message(1)[:-1], "\0" + rx.bus)  # too short: must not become a pose
            s.sendto(message(1000 + i, us=10000 * i), "\0" + rx.bus)
            assert pc.record() == (POSE, 1000 + i, 10000 * i, QUAT)
        pc.close()
        rx.wait_sent([START, STOP], 2)
        wait_for(lambda: not rx.on.exists(), 2, "head_on gone")
        time.sleep(0.2)
        with pytest.raises(ConnectionRefusedError):  # the address is free again
            s.sendto(message(1), "\0" + rx.bus)
    assert parent.poll() is None  # it waits 10 s for the PC to come back


def test_nothing_is_started_without_a_pc(rx: Reader) -> None:
    parent = rx.run()
    begin = time.monotonic()
    wait_for(lambda: parent.poll() is not None, 14, "the end after 10 s")
    assert time.monotonic() - begin > 9
    assert parent.returncode == 0
    assert rx.sent() == [] and not rx.on.exists() and not rx.pids()


def test_a_silent_pc_counts_as_gone_after_3_s(rx: Reader) -> None:
    rx.run()
    with rx.poses():
        begin = time.monotonic()
        pc = rx.connect()
        assert pc.closed_by_reader()
        assert 2.5 < time.monotonic() - begin < 4.5
        rx.wait_sent([START, STOP], 2)
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone")


def test_a_new_pc_replaces_the_old_one(rx: Reader) -> None:
    rx.run()
    with rx.poses():
        old = rx.connect()
        assert old.status() == READY
        rx.wait_sent([START], 2)
        new = rx.connect()
        assert old.closed_by_reader()
        assert new.status() == READY
        assert new.record()[0] == POSE
        time.sleep(0.5)
        assert rx.sent() == [START]  # it went on, no stop and no second start
        new.close()
        rx.wait_sent([START, STOP], 2)


def test_an_address_in_use_is_reported_as_busy(rx: Reader) -> None:
    with rx.bus_socket() as player:
        player.bind("\0" + rx.bus)
        rx.run()
        for _ in range(2):  # every PC is told, and none that leaves ends the stream of the other program
            pc = rx.connect()
            assert [pc.status(), pc.status()] == [READY, BUSY]
            pc.close()
            time.sleep(0.5)
            assert rx.sent() == [] and not rx.on.exists()
        pc = rx.connect()
        pc.keep_alive()
        assert [pc.status(), pc.status()] == [READY, BUSY]
        with pytest.raises(TimeoutError):  # after three tries it still says busy, not refused
            pc.record()
    rx.wait_sent([START], 11)  # the address is free: the next try works


@pytest.mark.parametrize(("rc", "data"), NOT_ANSWERED)
def test_a_refused_start_is_told_and_still_gets_its_stop(rx: Reader, rc: int, data: str) -> None:
    """A start without an answer may have worked all the same."""
    rx.answer(rc, data)
    rx.run()
    pc = rx.connect()
    pc.keep_alive()
    pc.sock.settimeout(10)
    assert [pc.status(), pc.status()] == [READY, REFUSED]
    rx.wait_sent([START] * 3, 1)
    assert rx.log().count(f"start: exit {rc}, answer {data}\n") == 3
    rx.answer(0, "00")
    pc.close()
    rx.wait_sent([START] * 3 + [STOP], 2)
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone")


def test_a_command_that_hangs_holds_no_pose_up_and_is_killed(rx: Reader) -> None:
    (rx.dir / "ctrl.hang").touch()
    rx.run()
    with rx.poses():
        begin = time.monotonic()
        pc = rx.connect()
        pc.keep_alive()
        assert pc.status() == READY
        for _ in range(50):
            assert pc.record()[0] == POSE
        assert time.monotonic() - begin < 3
        pc.close()
        (rx.dir / "ctrl.hang").unlink()
        rx.wait_sent([START, STOP], 6)  # the stop waits until the start is dead
        assert time.monotonic() - begin > 3.5
    assert "start: exit 137, answer 00\n" in rx.log()  # the answer alone doesn't count
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone")


@pytest.mark.parametrize("what", ["ctrl.many", "ctrl.child"])
def test_a_command_may_print_a_lot_or_leave_a_child(rx: Reader, what: str) -> None:
    """200 KB are more than a pipe holds; a child keeps the pipe open after the command's end. Neither holds it up."""
    (rx.dir / what).touch()
    parent = rx.run()
    rx.connect()
    wait_for(lambda: "start: exit 0, answer 00\n" in rx.log(), 3, "the answer to the start")
    parent.terminate()
    assert parent.wait(3) == 0
    assert "stop: exit 0, answer 00, " in rx.log() and not rx.on.exists()
    rx.on.write_text(f"{rx.boot} 1\n")
    assert rx.run("--stop").wait(3) == 0
    assert rx.sent() == [START, STOP, STOP] and not rx.on.exists()


def test_a_killed_worker_is_followed_by_a_stop(rx: Reader) -> None:
    parent = rx.run()
    rx.connect()
    rx.wait_sent([START], 5)
    os.kill(rx.worker(parent), signal.SIGKILL)
    rx.wait_sent([START, STOP], 3)
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone")
    rx.wait_gone(2)


def test_a_start_under_way_never_lands_after_the_stop(rx: Reader) -> None:
    (rx.dir / "ctrl.slow").touch()
    parent = rx.run()
    rx.connect()
    wait_for(rx.on.exists, 5, "head_on, written just before the start")
    time.sleep(0.2)
    os.kill(rx.worker(parent), signal.SIGKILL)
    wait_for(lambda: not rx.on.exists(), 6, "head_on gone")
    time.sleep(1.5)
    assert rx.sent() == [STOP]  # the start died with its worker


def test_a_killed_parent_is_followed_by_a_stop(rx: Reader) -> None:
    parent = rx.run()
    rx.connect()
    rx.wait_sent([START], 5)
    parent.kill()
    rx.wait_sent([START, STOP], 3)
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone")
    rx.wait_gone(2)


def test_sigterm_ends_it_with_a_stop(rx: Reader) -> None:
    parent = rx.run()
    rx.connect()
    rx.wait_sent([START], 5)
    parent.terminate()
    assert parent.wait(3) == 0
    assert rx.sent() == [START, STOP] and not rx.on.exists() and not rx.pids()


def test_head_stop_ends_it(rx: Reader) -> None:
    parent = rx.run()
    pc = rx.connect()
    rx.wait_sent([START], 5)
    rx.stop_file.touch()
    assert parent.wait(2) == 0
    assert rx.sent() == [START, STOP]
    assert not rx.on.exists() and not rx.stop_file.exists() and not rx.pids()
    assert pc.closed_by_reader()


def _reader_that_cannot_stop(rx: Reader) -> subprocess.Popen[bytes]:
    """Its worker has given up after three stops, its parent waits 10 s for the next one."""
    parent = rx.run()
    pc = rx.connect()
    rx.wait_sent([START], 5)
    wait_for(lambda: "start: exit 0" in rx.log(), 2, "the answer to the start")
    rx.answer(0, "03")
    pc.close()
    rx.wait_sent([START] + [STOP] * 3, 5)
    wait_for(lambda: list(rx.pids()) == [parent.pid], 2, "the worker's end")
    return parent


def test_an_unanswered_stop_is_repeated_and_leaves_the_marker(rx: Reader) -> None:
    parent = _reader_that_cannot_stop(rx)
    time.sleep(2)
    assert rx.sent() == [START] + [STOP] * 3
    assert rx.on.read_text() == f"{rx.boot} {parent.pid}\n"
    parent.terminate()  # ignored: only an answer ends it
    rx.answer(0, "00")
    rx.wait_sent([START] + [STOP] * 4, 12)
    assert parent.wait(2) == 0
    assert not rx.on.exists()


def test_head_stop_ends_the_pause_between_two_stops(rx: Reader) -> None:
    parent = _reader_that_cannot_stop(rx)
    rx.answer(0, "00")
    rx.stop_file.touch()
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone, long before the 10 s are over")
    assert parent.wait(2) == 0
    assert rx.sent() == [START] + [STOP] * 4
    assert not rx.stop_file.exists()


@pytest.mark.parametrize(("rc", "data"), NOT_ANSWERED)
def test_head_stop_brings_the_parents_stop_forward(rx: Reader, rc: int, data: str) -> None:
    """The worker ends without an answer. head_stop stays for the parent, which would else wait 10 s."""
    parent = rx.run()
    rx.connect()
    rx.wait_sent([START], 5)
    wait_for(lambda: "start: exit 0" in rx.log(), 2, "the answer to the start")
    rx.answer(rc, data)
    rx.stop_file.touch()
    rx.wait_sent([START] + [STOP] * 4, 6)  # three from the worker within 3 s, then one from the parent
    wait_for(lambda: rx.log().count(f"stop: exit {rc}, answer {data}") == 4, 2, "four stops in the log")
    time.sleep(0.5)
    assert parent.poll() is None and rx.stop_file.exists()
    assert rx.on.read_text() == f"{rx.boot} {parent.pid}\n"
    rx.answer(0, "00")
    rx.stop_file.unlink()
    rx.stop_file.touch()
    assert parent.wait(2) == 0
    assert not rx.on.exists() and not rx.stop_file.exists()


def test_one_head_stop_file_causes_one_early_stop(rx: Reader) -> None:
    _reader_that_cannot_stop(rx)
    rx.stop_file.touch()
    rx.wait_sent([START] + [STOP] * 4, 2)
    time.sleep(2)
    assert rx.sent() == [START] + [STOP] * 4  # then the pause again, although the file is still there
    assert rx.on.exists() and rx.stop_file.exists()
    rx.stop_file.unlink()
    rx.stop_file.touch()  # somebody else asks, sooner than the reader looks
    rx.wait_sent([START] + [STOP] * 5, 2)


def test_a_new_reader_takes_over_from_one_that_still_waits_for_its_stop(rx: Reader) -> None:
    old = _reader_that_cannot_stop(rx)
    rx.answer(0, "00")
    new = rx.run()
    assert old.wait(3) == 0
    rx.wait_sent([START] + [STOP] * 4, 2)  # the new one sent the stop that was owed
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone")
    pc = rx.connect()
    rx.wait_sent([START] + [STOP] * 4 + [START], 2)
    assert rx.on.read_text() == f"{rx.boot} {new.pid}\n"
    pc.close()
    rx.wait_sent([START] + [STOP] * 4 + [START, STOP], 2)


def test_a_second_reader_leaves_at_once(rx: Reader) -> None:
    first = rx.run()
    pc = rx.connect()
    pc.keep_alive()
    rx.wait_sent([START], 5)
    with rx.poses():
        for args in ((), ("--stop",)):  # a stop from outside must not end a stream that has a reader
            assert rx.run(*args).wait(2) == 3
        assert rx.sent() == [START]
        assert rx.on.read_text() == f"{rx.boot} {first.pid}\n"
        assert first.poll() is None


@pytest.mark.parametrize("marker", ["{boot} {pid}\n", "5a0f9c1e-0000-4000-8000-000000000000 {pid}\n", ""])
def test_stop_mode_clears_a_marker_nobody_owns(rx: Reader, marker: str) -> None:
    gone = subprocess.Popen(["true"])
    gone.wait()
    rx.on.write_text(marker.format(boot=rx.boot, pid=gone.pid))
    assert rx.run("--stop").wait(3) == 0
    assert rx.sent() == [STOP] and not rx.on.exists()


@pytest.mark.parametrize(("rc", "data"), NOT_ANSWERED)
def test_stop_mode_repeats_and_shows_that_it_is_there(rx: Reader, rc: int, data: str) -> None:
    """Its own pid in head_on keeps the supervisor from starting another one four times a second."""
    rx.on.write_text(f"{rx.boot} 1\n")
    rx.answer(rc, data)
    p = rx.run("--stop")
    rx.wait_sent([STOP] * 2, 4)
    assert rx.on.read_text() == f"{rx.boot} {p.pid}\n"
    assert f"stop: exit {rc}, answer {data}\n" in rx.log()
    rx.answer(0, "00")
    assert p.wait(4) == 0
    assert rx.sent()[-1] == STOP and not rx.on.exists()


def test_head_stop_ends_the_pause_of_stop_mode_too(rx: Reader) -> None:
    rx.on.write_text(f"{rx.boot} 1\n")
    rx.answer(0, "03")
    p = rx.run("--stop")
    wait_for(lambda: rx.log().count("stop: exit 0, answer 03\n") == 3, 5, "three stops, the next one is 10 s away")
    links = [os.readlink(f) for f in Path(f"/proc/{p.pid}/fd").iterdir() if int(f.name) > 2]
    assert not [link for link in links if link.startswith("pipe:")]  # none left behind by a command
    rx.answer(0, "00")
    rx.stop_file.touch()
    assert p.wait(2) == 0
    assert rx.sent() == [STOP] * 4 and not rx.on.exists() and not rx.stop_file.exists()


@pytest.mark.parametrize("fails", ["open", "fsync"])
def test_stop_mode_goes_on_when_head_on_cannot_be_written(rx: Reader, fails: str) -> None:
    """As with a full /data. The marker still names the reader that is gone, so the lock keeps others out."""
    marker = f"{rx.boot} 1\n"
    rx.on.write_text(marker)
    if fails == "open":
        (rx.dir / "head_on.new").mkdir()
    else:
        (rx.dir / "fsync.bad").touch()  # not safe on the disk: it could be empty after a power cut
    rx.answer(0, "03")
    p = rx.run("--stop")
    rx.wait_sent([STOP] * 2, 4)
    assert rx.run("--stop").wait(2) == 3
    assert p.poll() is None and rx.on.read_text() == marker
    rx.answer(0, "00")
    assert p.wait(12) == 0
    assert rx.sent()[-1] == STOP and not rx.on.exists()


def test_stop_mode_goes_on_as_normal_once_head_on_can_be_written(rx: Reader) -> None:
    rx.on.write_text(f"{rx.boot} 1\n")
    (rx.dir / "fsync.bad").touch()
    rx.answer(0, "03")
    old = rx.run("--stop")
    rx.wait_sent([STOP], 2)
    (rx.dir / "fsync.bad").unlink()
    wait_for(lambda: rx.on.read_text() == f"{rx.boot} {old.pid}\n", 3, "its own number in head_on")
    rx.wait_sent([STOP] * 3, 3)
    rx.answer(0, "00")
    new = rx.run()  # the lock is free: a new reader takes over
    assert old.wait(3) == 0
    rx.wait_sent([STOP] * 4, 2)
    wait_for(lambda: not rx.on.exists(), 2, "head_on gone")
    assert new.poll() is None


def test_stop_mode_without_a_marker_sends_nothing(rx: Reader) -> None:
    assert rx.run("--stop").wait(2) == 0
    assert rx.sent() == []


def test_a_pc_that_does_not_read_gets_new_poses_not_old_ones(rx: Reader) -> None:
    rx.run()
    pc = rx.connect(room=2048)
    pc.keep_alive()
    rx.wait_sent([START], 2)
    newest = 4000
    with rx.bus_socket() as s:
        for i in range(newest):  # as fast as the reader takes them: more than 5 s of poses
            s.sendto(message(i), "\0" + rx.bus)
        assert pc.status() == READY
        got = []
        for i in range(newest, newest + 100):  # the PC reads again
            s.sendto(message(i), "\0" + rx.bus)
            while select.select([pc.sock], [], [], 0.01)[0]:
                got.append(pc.record())
    while select.select([pc.sock], [], [], 0.5)[0]:
        got.append(pc.record())
    counters = [c for _, c, _, _ in got]
    assert all(kind == POSE and q == QUAT for kind, _, _, q in got)  # whole records, none cut
    assert counters == sorted(set(counters))
    assert len([c for c in counters if c < newest]) < 1000  # what waited in the two sockets, not all of it
    assert counters[-1] > newest + 100 - 50
    pc.close()
    rx.wait_sent([START, STOP], 2)
    wait_for(lambda: "stop: exit 0" in rx.log(), 2, "the stop in the log")
    total = newest + 100
    assert f"stop: exit 0, answer 00, {total} messages, 0 ignored, {total - len(got)} not passed on\n" in rx.log()


def test_the_log_has_no_line_for_a_pose(rx: Reader) -> None:
    rx.run()
    pc = rx.connect()
    with rx.poses():
        for _ in range(100):
            pc.record()
    pc.close()
    rx.wait_sent([START, STOP], 2)
    assert len(rx.log().splitlines()) < 10
