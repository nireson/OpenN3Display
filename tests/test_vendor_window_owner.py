# SPDX-License-Identifier: GPL-3.0-or-later
"""Two apps and one /vendor: only the caller whose own guard opened the window may write there or close it,
and /vendor always ends read-only.

The guard and every command are the real ones, in a POSIX shell. Stand-ins: mount (it writes a mounts file and
notes who called), the paths, and DJI's service, which like the real one never gives back an exit code.
"""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import subprocess
import time
from typing import Any, Callable, Iterator

import pytest

from fake_goggles import posix_shell
from openn3display import analog as analog_mod
from openn3display.analog import MENU_COMMIT_SCRIPT, VENDOR_TXN_LOCK, AnalogController
from openn3display.config import StreamConfig

RUN = "/data/local/tmp/odji"
BUSY = "Another /vendor transaction is still active on the goggles."

# Programs, not functions: the guard is a process of its own.
# A guard never gives up while /vendor is writable. One left by a test run that was cut off ends here after 5 minutes.
_MOUNT = """#!/bin/sh
old() { [ $(( $(date +%s) - $(cat "$ROOT/born" 2>/dev/null || echo 0) )) -gt 300 ]; }
! old || kill -9 $PPID
echo "$2" >> "$ROOT/mount.log"
case "$2" in
*,ro) [ ! -e "$ROOT/vendor_busy" ] || { echo "mount: Device or resource busy" >&2; exit 1; } ;;
*,rw) [ ! -e "$ROOT/no_rw" ] || { echo "mount: Permission denied" >&2; exit 1; }
      while [ -e "$ROOT/slow_rw" ] && ! old; do sleep 0.1; done ;;
esac
echo "/dev/x /vendor ext4 ${2#remount,},seclabel,relatime 0 0" > "$ROOT/mounts"
"""


class Bench:
    """One pair of goggles for several apps."""

    def __init__(self, root: Path) -> None:
        self.root = root
        for d in ("data/dji", "data/local/tmp/odji", "vendor", "bin"):
            (root / d).mkdir(parents=True)
        self.put("bin/mount", _MOUNT)
        self.put("bin/usleep", "#!/bin/sh\nexec sleep 0.1\n")
        self.put("bin/sync", "#!/bin/sh\n")
        self.put("boot_id", "boot-1\n")
        self.put("born", f"{int(time.time())}\n")
        self.mounted("ro")
        self.max_sec = 60
        self.before: Callable[[str], None] = lambda _c: None  # another app's step just before a command

    def put(self, name: str, text: str) -> Path:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode())
        path.chmod(0o755)
        return path

    def mounted(self, mode: str) -> None:
        self.put("mounts", f"/dev/x /vendor ext4 {mode},seclabel,relatime 0 0\n")

    def is_ro(self) -> bool:
        return " ro," in (self.root / "mounts").read_text()

    def mounts(self) -> list[str]:
        log = self.root / "mount.log"
        return [m.split(",")[1] for m in log.read_text().split()] if log.exists() else []

    def path(self, device_path: str) -> Path:
        return self.root / device_path.lstrip("/")

    @property
    def lock(self) -> Path:
        return self.path(VENDOR_TXN_LOCK)

    def sh(self, cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        base = self.root.as_posix()
        text = cmd.replace("/proc/sys/kernel/random/boot_id", f"{base}/boot_id").replace("/proc/mounts", f"{base}/mounts")
        text = re.sub(r"(?<![\w.])/(data/|vendor/)", rf"{base}/\1", text)  # "/vendor " is the mount point
        text = text.replace("/system/bin/sh", "sh")
        # The deadline is the first argument of the guard.
        text = text.replace(f" {analog_mod.VENDOR_RW_MAX_SEC} ", f" {self.max_sec} ")
        script = f"ROOT='{base}'; export ROOT; PATH=\"$(cd '{base}/bin' && pwd):$PATH\"; export PATH\n{text}"
        r = subprocess.run([posix_shell(), "-s"], input=script.encode(), capture_output=True, timeout=60)
        return subprocess.CompletedProcess(cmd, r.returncode, r.stdout.decode().replace(base, ""), r.stderr.decode())

    def app(self) -> Any:
        """One running app (window or command line)."""
        ctl: Any = AnalogController(StreamConfig(), on_log=lambda _m: None)

        def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
            self.before(cmd)
            return self.sh(cmd, timeout)

        def services(cmd: str, timeout: float = 45.0) -> tuple[int, str]:
            assert len(cmd) <= 250, f"DJI's service takes about 250 characters: {len(cmd)}"
            self.before(cmd)
            self.sh(cmd, timeout)
            return 0, ""  # about USB only

        ctl.dev.shell = shell
        ctl.dev.run_in_dji_services = services
        ctl.dev.ensure_scratch = lambda: (True, "")
        ctl.dev.stop_head_reader = lambda: (True, "")
        return ctl

    def commit_script(self, body: str) -> None:
        self.put(MENU_COMMIT_SCRIPT.lstrip("/"), body.replace("/vendor/", f"{self.root.as_posix()}/vendor/"))

    def until(self, what: Callable[[], bool], seconds: float = 15.0) -> bool:
        end = time.monotonic() + seconds
        while not what():
            if time.monotonic() > end:
                return False
            time.sleep(0.05)
        return True

    def kill_guard(self) -> None:
        self.sh(f"kill -9 $(cat {VENDOR_TXN_LOCK}/pid)")

    def finish(self) -> None:
        """No guard may outlive its test."""
        for name in ("vendor_busy", "no_rw", "slow_rw"):
            (self.root / name).unlink(missing_ok=True)
        self.sh(f"p=$(cat {VENDOR_TXN_LOCK}/pid 2>/dev/null) && kill $p 2>/dev/null; rm -rf {VENDOR_TXN_LOCK}; true")


@pytest.fixture
def bench(tmp_path: Path) -> Iterator[Bench]:
    b = Bench(tmp_path / "goggles")
    yield b
    b.finish()


# ------------------------------------------------------------------ the two reported faults

def test_the_window_of_another_app_is_not_mine(bench: Bench) -> None:
    a, b = bench.app(), bench.app()
    assert a._open_vendor_window() == (True, "")
    assert b._open_vendor_window() == (False, BUSY)
    assert not bench.is_ro() and bench.mounts() == ["rw"]
    assert a._close_vendor_window() is True
    assert bench.is_ro() and not bench.lock.exists() and bench.mounts() == ["rw", "ro"]


def test_a_refused_menu_change_leaves_the_other_window_open(bench: Bench) -> None:
    a, b = bench.app(), bench.app()
    bench.commit_script("echo $1 >> /vendor/written\n")
    # a opens after b looked at the mount and before b's own guard starts.
    b._vendor_is_ro = lambda: True
    assert a._open_vendor_window() == (True, "")
    ok, why = b._menu_phase("apply")
    assert not ok and why == BUSY
    time.sleep(1.5)  # a guard looks for its end once a second
    assert not bench.is_ro() and bench.mounts() == ["rw"]
    assert not bench.path("/vendor/written").exists()
    assert a._write_vendor("true") == (0, "")
    assert a._close_vendor_window() is True and bench.is_ro()


def test_a_refused_uninstall_step_leaves_the_other_window_open(bench: Bench, monkeypatch: pytest.MonkeyPatch) -> None:
    """The legacy mod: the other app opens after Uninstall looked for a window and before its own guard starts."""
    a, b = bench.app(), bench.app()
    mod = bench.put("vendor/mod_pc_display_exp.so", "x")
    real = b._open_vendor_window

    def opened() -> tuple[bool, str]:
        assert a._open_vendor_window() == (True, "")
        return real()

    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        if "echo RUN=0" in cmd or "echo EXP=0" in cmd:
            return subprocess.CompletedProcess(cmd, 0, "RUN=0\nEXP=1\n", "")
        if "for f in ./*" in cmd:  # the folder with the lock goes at the end; not part of this test
            return subprocess.CompletedProcess(cmd, 0, "", "")
        return bench.sh(cmd, timeout) if VENDOR_TXN_LOCK in cmd or "/vendor" in cmd else \
            subprocess.CompletedProcess(cmd, 0, "", "")

    monkeypatch.setattr(b, "_open_vendor_window", opened)
    monkeypatch.setattr(b, "_has_adb", lambda: True)
    monkeypatch.setattr(b, "_stop_glasses_clean", lambda: None)
    monkeypatch.setattr(b.dev, "shell", shell)
    monkeypatch.setattr(b.dev, "check_persistent_root", lambda: (False, "NOT INSTALLED"))
    monkeypatch.setattr(b.dev, "restore_stock_ui", lambda: (True, ""))
    ok, msg = b.uninstall_everything()
    assert not ok and BUSY in msg
    time.sleep(1.5)
    assert not bench.is_ro() and bench.mounts() == ["rw"] and mod.exists()
    assert a._close_vendor_window() is True and bench.is_ro()


# ------------------------------------------------------------------ writing only in one's own window

def test_an_app_that_slept_past_its_deadline_cannot_write_in_the_next_window(bench: Bench) -> None:
    a, b = bench.app(), bench.app()
    bench.max_sec = 1
    assert a._open_vendor_window() == (True, "")
    assert bench.until(lambda: not bench.lock.exists()) and bench.is_ro()
    bench.max_sec = 60
    assert a._write_vendor("echo a > /vendor/written")[0] != 0  # nobody's window
    assert b._open_vendor_window() == (True, "")
    assert a._write_vendor("echo a > /vendor/written")[0] != 0  # b's window
    assert not bench.path("/vendor/written").exists()
    assert a._close_vendor_window() is True  # its own is long closed
    assert not bench.is_ro()
    assert b._write_vendor("echo b > /vendor/written") == (0, "")
    assert bench.path("/vendor/written").read_text().strip() == "b"
    assert b._close_vendor_window() is True and bench.is_ro()


def test_the_exit_code_comes_back(bench: Bench) -> None:
    a = bench.app()
    for code in (0, 1, 7):
        bench.commit_script(f"exit {code}\n")
        ok, why = a._menu_phase("finish")
        assert (ok, f"rc={code}" in why) == (code == 0, code != 0), why
        assert bench.is_ro() and not bench.lock.exists()


def test_a_command_that_runs_twice_writes_once(bench: Bench) -> None:
    """DJI's service started one command twice within 1 ms on 2026-12-13."""
    a = bench.app()
    once = a.dev.run_in_dji_services
    bench.commit_script("echo $1 >> /vendor/written; sleep 1; [ $(wc -l < /vendor/written) = 1 ]\n")

    def twice(cmd: str, timeout: float = 45.0) -> tuple[int, str]:
        with ThreadPoolExecutor(2) as pool:
            return [f.result() for f in [pool.submit(once, cmd), pool.submit(once, cmd)]][0]

    a.dev.run_in_dji_services = twice
    assert a._menu_phase("apply") == (True, "")
    assert bench.path("/vendor/written").read_text().split() == ["apply"]


def test_a_reply_before_the_command_is_done_is_waited_for(bench: Bench) -> None:
    a = bench.app()
    late: list[Any] = []
    once = a.dev.run_in_dji_services
    bench.commit_script("sleep 1; echo $1 >> /vendor/written\n")

    with ThreadPoolExecutor(1) as pool:
        def early(cmd: str, timeout: float = 45.0) -> tuple[int, str]:
            late.append(pool.submit(once, cmd))
            assert bench.until(lambda: (bench.lock / "run").exists())
            return 0, ""

        a.dev.run_in_dji_services = early
        assert a._menu_phase("apply") == (True, "")
    assert bench.path("/vendor/written").read_text().split() == ["apply"]


# ------------------------------------------------------------------ an older app next to this one

def test_an_older_app_cannot_end_the_window_with_an_empty_done(bench: Bench) -> None:
    a = bench.app()
    assert a._open_vendor_window() == (True, "")
    (bench.lock / "done").write_bytes(b"")
    time.sleep(1.5)
    assert not bench.is_ro() and bench.lock.exists()
    assert (bench.lock / "boot_id").read_text().strip() == "boot-1"  # where it looks for a live owner
    assert bench.sh(f"kill -0 $(cat {VENDOR_TXN_LOCK}/pid)").returncode == 0
    assert a._close_vendor_window() is True and bench.is_ro()


def test_the_window_of_an_older_app_is_left_alone(bench: Bench) -> None:
    b = bench.app()
    bench.mounted("rw")
    live = f"mkdir {VENDOR_TXN_LOCK}; sleep 20 >/dev/null 2>&1 & echo $! > {VENDOR_TXN_LOCK}/pid; "
    bench.sh(live + f"echo boot-1 > {VENDOR_TXN_LOCK}/boot_id; : > {VENDOR_TXN_LOCK}/ready")
    assert b._open_vendor_window() == (False, BUSY)
    assert b._close_vendor_window() is True
    assert b._heal_vendor_window() is False
    assert not bench.is_ro() and bench.mounts() == [] and not (bench.lock / "done").exists()


def test_a_running_guard_never_reads_another_apps_script(bench: Bench, monkeypatch: pytest.MonkeyPatch) -> None:
    """Older versions write the file in place, also while our guard still waits for its mount."""
    # A shell reads a script block by block. The PC's blocks are larger than the guard, so make it longer.
    long = analog_mod._VENDOR_GUARD.replace("mount -o remount,rw", "# more\n" * 20000 + "mount -o remount,rw", 1)
    monkeypatch.setattr(analog_mod, "_VENDOR_GUARD", long.replace("exit 1; }\necho", "exit 1; }\n" + "# more\n" * 20000 + "echo", 1))
    a = bench.app()
    hangs = bench.put("slow_rw", "")
    with ThreadPoolExecutor(1) as pool:
        opening = pool.submit(a._open_vendor_window)
        assert bench.until(lambda: bench.mounts() == ["rw"])
        with bench.path(analog_mod.VENDOR_GUARD_SCRIPT).open("r+b") as f:
            f.write(b'echo x >> "$ROOT/foreign"\n' * 20000)
        hangs.unlink()
        assert opening.result() == (True, "")
    assert not bench.is_ro()
    assert a._close_vendor_window() is True
    assert bench.is_ro() and not bench.lock.exists() and not (bench.root / "foreign").exists()


# ------------------------------------------------------------------ /vendor ends read-only

def test_a_killed_guard_is_closed_by_its_own_app(bench: Bench) -> None:
    a = bench.app()
    assert a._open_vendor_window() == (True, "")
    bench.kill_guard()
    assert a._close_vendor_window() is True
    assert bench.is_ro() and not bench.lock.exists()


def test_a_killed_guard_of_a_crashed_app_is_closed_by_the_next(bench: Bench) -> None:
    a, b = bench.app(), bench.app()
    assert a._open_vendor_window() == (True, "")
    bench.kill_guard()
    assert not bench.is_ro()
    assert b._heal_vendor_window() is True
    assert bench.is_ro() and not bench.lock.exists()


def test_a_writable_vendor_without_a_lock_is_not_ours_to_close(bench: Bench) -> None:
    b = bench.app()
    bench.mounted("rw")
    assert b._heal_vendor_window() is False
    assert bench.mounts() == []


def test_looking_for_a_dead_guard_leaves_a_live_window_alone(bench: Bench) -> None:
    a, b = bench.app(), bench.app()
    assert a._open_vendor_window() == (True, "")
    assert b._heal_vendor_window() is False
    assert not bench.is_ro() and bench.mounts() == ["rw"]
    assert a._write_vendor("true") == (0, "") and a._close_vendor_window() is True


def test_a_deleted_lock_ends_the_window(bench: Bench) -> None:
    """Uninstall in an older app deletes the whole folder of the lock."""
    a = bench.app()
    assert a._open_vendor_window() == (True, "")
    bench.sh(f"rm -rf {VENDOR_TXN_LOCK}")
    assert bench.until(bench.is_ro) and bench.until(lambda: not bench.lock.exists())
    assert a._write_vendor("echo a > /vendor/written")[0] != 0
    assert a._close_vendor_window() is True and not bench.path("/vendor/written").exists()


@pytest.mark.parametrize("step", ["owner first", "a folder without files", "a dead owner"])
def test_a_half_deleted_lock_ends_the_window_too(bench: Bench, step: str) -> None:
    """rm -rf deletes file by file. The guard must not take what is left for the lock of another guard."""
    a = bench.app()
    assert a._open_vendor_window() == (True, "")
    lock = VENDOR_TXN_LOCK
    bench.sh({"owner first": f"rm -f {lock}/owner",
              "a folder without files": f"rm -f {lock}/*; touch -d '1 minute ago' {lock}",
              "a dead owner": f"echo x > {lock}/owner; sh -c 'echo $$' > {lock}/pid"}[step])
    assert bench.until(bench.is_ro)
    assert a._close_vendor_window() is True


def test_a_guard_that_lost_its_lock_to_another_leaves_the_mount_alone(bench: Bench) -> None:
    a, b = bench.app(), bench.app()
    assert a._open_vendor_window() == (True, "")
    pid = (bench.lock / "pid").read_text().strip()
    bench.sh(f"kill -STOP {pid}; rm -rf {VENDOR_TXN_LOCK}")
    assert b._open_vendor_window() == (True, "")
    bench.sh(f"kill -CONT {pid}")
    assert bench.until(lambda: bench.sh(f"kill -0 {pid}").returncode != 0)
    assert not bench.is_ro() and bench.mounts() == ["rw", "rw"]
    assert a._close_vendor_window() is True and not bench.is_ro()
    assert b._close_vendor_window() is True and bench.is_ro()


def test_a_busy_vendor_is_closed_as_soon_as_it_can_be(bench: Bench) -> None:
    a, b = bench.app(), bench.app()
    assert a._open_vendor_window() == (True, "")
    busy = bench.put("vendor_busy", "")
    assert a._close_vendor_window() is False  # and says so
    assert b._open_vendor_window() == (False, BUSY)
    pid = (bench.lock / "pid").read_text().strip()
    bench.sh(f"kill -TERM {pid}")  # not even then
    time.sleep(1.5)
    assert bench.sh(f"kill -0 {pid}").returncode == 0 and not bench.is_ro()
    busy.unlink()
    assert bench.until(bench.is_ro) and bench.until(lambda: not bench.lock.exists())


def test_a_mount_that_fails_opens_nothing(bench: Bench) -> None:
    a = bench.app()
    refuse = bench.put("no_rw", "")
    ok, why = a._open_vendor_window()
    assert not ok and why.startswith("Failed remounting /vendor read-write (") and "FAIL" in why
    assert bench.is_ro() and bench.until(lambda: not bench.lock.exists())
    refuse.unlink()
    assert a._open_vendor_window() == (True, "") and a._close_vendor_window() is True


def test_a_lock_that_cannot_be_written_opens_nothing(bench: Bench) -> None:
    """/data is full: the folder can be made, its files can't."""
    a = bench.app()
    full = bench.put("bin/mkdir", f'#!/bin/sh\nPATH=/usr/bin:/bin\ncase "$1" in */vendor_txn) mkdir "$1" && mkdir "$1/owner" ;; '
                                  '*) mkdir "$@" ;; esac\n')
    ok, why = a._open_vendor_window()
    assert not ok and "FAIL no lock" in why
    assert bench.mounts() == [] and not bench.lock.exists()
    full.unlink()


def test_an_opening_that_takes_too_long_does_not_stay_open(bench: Bench) -> None:
    a = bench.app()
    hangs = bench.put("slow_rw", "")
    ok, why = a._open_vendor_window()
    assert not ok and "TIMEOUT" in why and "Could not verify /vendor read-only" in why
    hangs.unlink()  # the mount goes through after all
    assert bench.until(lambda: bench.mounts()[-1:] == ["ro"]) and bench.is_ro()
    assert bench.until(lambda: not bench.lock.exists())


def test_a_cable_pulled_while_opening_closes_again(bench: Bench) -> None:
    a = bench.app()
    real = a.dev.shell

    def cut(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        r = real(cmd, timeout)
        if "nohup" in cmd:
            raise subprocess.TimeoutExpired("adb", timeout)
        return r

    a.dev.shell = cut
    ok, why = a._menu_phase("finish")
    assert not ok and "interrupted" in why
    assert bench.is_ro() and not bench.lock.exists()


def test_a_cable_pulled_for_good_ends_at_the_deadline(bench: Bench) -> None:
    a = bench.app()
    bench.max_sec = 2
    assert a._open_vendor_window() == (True, "")
    a.dev.shell = lambda cmd, timeout=20.0: subprocess.CompletedProcess(cmd, 1, "", "error: no devices")
    assert a._close_vendor_window() is False
    assert bench.until(bench.is_ro) and bench.until(lambda: not bench.lock.exists())


# ------------------------------------------------------------------ several at once

@pytest.mark.parametrize("left", ["nothing", "other boot", "dead guard", "no pid for 30 s"])
def test_of_several_apps_one_gets_the_window(bench: Bench, left: str) -> None:
    lock = VENDOR_TXN_LOCK
    old = {"nothing": "true", "other boot": f"mkdir {lock}; echo boot-0 > {lock}/boot_id; echo $$ > {lock}/pid",
           "dead guard": f"mkdir {lock}; echo boot-1 > {lock}/boot_id; sh -c 'echo $$' > {lock}/pid; echo x > {lock}/owner",
           "no pid for 30 s": f"mkdir {lock}; echo boot-1 > {lock}/boot_id; touch -d '1 minute ago' {lock}"}[left]
    bench.sh(old)
    apps = [bench.app() for _ in range(4)]
    with ThreadPoolExecutor(4) as pool:
        answers = list(pool.map(lambda app: app._open_vendor_window(), apps))
    assert sorted(answers) == [(False, BUSY)] * 3 + [(True, "")]
    assert bench.mounts() == ["rw"]
    owner = apps[answers.index((True, ""))]
    for app in apps:
        if app is not owner:
            assert app._write_vendor("echo x > /vendor/written")[0] != 0
            assert app._close_vendor_window() is True
    assert not bench.is_ro() and not bench.path("/vendor/written").exists()
    assert owner._write_vendor("true") == (0, "") and owner._close_vendor_window() is True
    assert bench.is_ro() and not bench.lock.exists() and bench.mounts() == ["rw", "ro"]


def test_a_slow_guard_cannot_take_a_fresh_lock_for_the_stale_one(bench: Bench) -> None:
    """Both find the same stale lock. The slow one moves it away only after the fast one has put its own there."""
    lock = VENDOR_TXN_LOCK
    bench.sh(f"mkdir {lock}; echo boot-0 > {lock}/boot_id; echo 1 > {lock}/pid; echo old > {lock}/owner")
    bench.put("bin/mv", """#!/bin/sh
PATH=/usr/bin:/bin
case "$1" in */vendor_txn)
    if mkdir "$ROOT/slow_one" 2>/dev/null; then
        i=0; while case "$(cat "$1/owner" 2>/dev/null)" in ''|old) [ $i -lt 100 ] ;; *) false ;; esac; do sleep 0.05; i=$((i + 1)); done
    fi ;;
esac
exec mv "$@"
""")
    slow, fast = bench.app(), bench.app()
    with ThreadPoolExecutor(1) as pool:
        slow_answer = pool.submit(slow._open_vendor_window)
        assert bench.until((bench.root / "slow_one").exists)
        fast_answer = fast._open_vendor_window()
        assert sorted([slow_answer.result(), fast_answer]) == [(False, BUSY), (True, "")]
    assert bench.mounts() == ["rw"]
    owner = fast if fast_answer[0] else slow
    assert owner._close_vendor_window() is True and bench.is_ro() and not bench.lock.exists()


def test_a_lock_that_is_just_being_made_is_not_stale(bench: Bench) -> None:
    """Neither boot_id nor pid is there yet. Before, only the missing pid was allowed for."""
    a = bench.app()
    bench.lock.mkdir()
    assert a._open_vendor_window() == (False, BUSY)
    assert bench.lock.is_dir() and bench.mounts() == []


def test_uninstall_waits_for_an_open_window(bench: Bench, monkeypatch: pytest.MonkeyPatch) -> None:
    a, b = bench.app(), bench.app()
    monkeypatch.setattr(b, "_has_adb", lambda: True)
    monkeypatch.setattr(b.dev, "check_persistent_root", lambda: (False, "NOT INSTALLED"))
    assert a._open_vendor_window() == (True, "")
    ok, msg = b.uninstall_everything()
    assert not ok and msg.startswith("Nothing was removed. Another app is changing /vendor")
    assert bench.lock.is_dir() and not bench.is_ro()
    assert a._write_vendor("true") == (0, "") and a._close_vendor_window() is True
