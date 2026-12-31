# SPDX-License-Identifier: GPL-3.0-or-later
"""A receiver that ends in the middle of a session (issue 81): the launcher logs how, and starts it again.

The launcher's own functions run in a real POSIX shell. The receiver and the renderer are background processes of that
shell and end with it; only the clock is short. No hardware."""

from __future__ import annotations

import re
import shutil
import subprocess
import time
from collections.abc import Iterator
from pathlib import Path

import pytest

from test_wave4_lifecycle import REPO, ROOT, _func, _read, _run_sh

SRC = _read("n3_analog_launcher.sh")
DISP = _read("n3_analog_disp.c")
BLOCK = SRC[SRC.index("# ---- The receiver ends while"):SRC.index("# Only sessions that actually paused the running")]
FUNCS = (SRC[SRC.index("receiver_expected() {"):SRC.index("# Menu sessions run /vendor/odji_n3_analog_disp, whose")]
         + BLOCK + _func(SRC, "lockdir_stale") + _func(SRC, "start_daemon_and_tune")).replace(
    "/proc/sys/kernel/random/boot_id", "./boot_id").replace("/system/bin/sh", "sh")

# Every process that still works in the test's folder, except this shell. "kill" ends them as well.
LEFT = r"""
for d in /proc/[0-9]*; do
    p="${d#/proc/}"
    [ "$p" != "$$" ] && [ "$d/cwd" -ef . ] || continue
    echo "$p"
    [ "${1:-}" != kill ] || kill -9 "$p"
done
"""


def _left(tmp: Path, *args: str) -> list[str]:
    return _run_sh(LEFT, tmp, *args).stdout.decode().split()


@pytest.fixture(autouse=True)
def nothing_left_running(tmp_path: Path) -> Iterator[None]:
    """A process that a test leaves behind slows down every later test on this PC."""
    yield
    until = time.monotonic() + 10
    while _left(tmp_path):
        if time.monotonic() > until:
            pytest.fail(f"still running after the test: {_left(tmp_path, 'kill')}")
        time.sleep(0.2)


WORLD = r"""
set -u
RUN_DIR=.; START_LOCK=./start.lock; BAND=R; CH=5; FREQ=5806; DAEMON_BIN=receiver; T=0
echo bootA > ./boot_id
# $$ is this shell, in its background processes too: they end when it does, however that happens. It has a limit of its own:
# when _run_sh gives up (60 s), it ends only Git's sh.exe on Windows, not the shell which that started.
here() { kill -0 $$ 2>/dev/null; }
limit() {
    end=$(($(date +%s) + $LIMIT))
    while here; do
        [ "$(date +%s)" -lt "$end" ] || { echo "the test's shell ran into its limit" >&2; kill -9 $$; }
        command sleep 0.5
    done
}
limit >/dev/null &
media_watch() { :; }
daemon_running() { p="$(cat ./sdr_daemon.pid 2>/dev/null)"; [ -n "$p" ] && kill -0 "$p" 2>/dev/null; }
daemon_has_ready_marker() { return 0; }
flock() { echo "flock $*" >> ./locks; [ "$1" != -n ] || [ ! -e ./lock_held ]; }
sleep() { T=$((T + 1)); echo "$1" >> ./naps; world; command sleep 0.02; }
world() { :; }
# In world: the clock stands still until the receiver has ended. How long that takes depends on how busy the PC is.
gone() { while [ -n "$RX_PID" ] && kill -0 "$RX_PID" 2>/dev/null; do command sleep 0.02; done; }
reset_radio() { echo RESET >> ./resets; }
# The receiver: ./plan has one line for each start: how it ends ("165", "0", ...) or "stay"; frames as it counts them.
receiver() {
    [ ! -e ./sdr-shm.bin ] || echo STALE_SHM >> ./starts
    n=$(($(cat ./count 2>/dev/null || echo 0) + 1)); echo $n > ./count
    how="$(sed -n "${n}p" ./plan)"
    echo "T=$T ${1:-first}" >> ./starts
    : > ./sdr_daemon.ready
    : > ./sdr-shm.bin
    if [ "${how#stay}" != "$how" ]; then
        f=0
        while [ ! -s "./end$n" ]; do here || exit 0; f=$((f + 16)); printf 'frames=%s\nbw=20\n' "$f" > ./st.$n; mv ./st.$n ./analog.status; command sleep 0.02; done
        how="$(cat "./end$n")"
    fi
    exit "${how:-0}"
}
renderer() { while [ ! -e ./leave ] && here; do command sleep 0.02; done; }
"""
# As start-menu does it. The renderer does not hold our output: pytest waits for the end of that before it reaps a
# killed shell, and until then the shell's number still answers.
START = r"""
renderer >/dev/null 2>&1 & REND=$!
start_daemon_and_tune fg F 3 5765
[ -z "$RX_PID" ] || rx_state_set watched || RX_WATCHED_SET=0
wait_renderer "$REND"
echo "END T=$T TRIES=$RX_TRIES"
"""


def _run_session(tmp: Path, plan: str, world: str, extra: str = "", limit: int = 90) -> subprocess.CompletedProcess[bytes]:
    (tmp / "plan").write_bytes(plan.encode())
    return _run_sh(f"LIMIT={limit}\n" + WORLD + FUNCS + extra
                   + f"\nworld() {{\n{world}\n[ $T -lt 900 ] || : > ./leave\n}}\n" + START, tmp)


def _session(tmp: Path, plan: str, world: str, extra: str = "") -> tuple[str, str]:
    res = _run_session(tmp, plan, world, extra)
    assert res.returncode == 0, res.stderr.decode()
    return res.stdout.decode(), res.stderr.decode()


def _text(tmp: Path, name: str) -> str:
    return (tmp / name).read_text() if (tmp / name).exists() else ""


def _starts(tmp: Path) -> list[tuple[int, str]]:
    return [(int(t), how) for t, how in re.findall(r"^T=(\d+) (\S+)$", _text(tmp, "starts"), re.M)]


@pytest.mark.parametrize(("ending", "to_the_end"), [(": > ./leave", True), ("exit 3", False), ("kill -9 $$", False)])
def test_nothing_of_a_session_is_left_running(tmp_path: Path, ending: str, to_the_end: bool) -> None:
    """The fake receiver used to write analog.status for ever. nothing_left_running looks for what is left."""
    res = _run_session(tmp_path, "stay\nstay\n", f"""
        [ $T != 10 ] || {{ echo 165 > ./end1; gone; }}
        [ $T != 40 ] || {{ {ending}; }}""")
    assert (b"END T=" in res.stdout) is to_the_end, res.stderr.decode()
    assert len(_starts(tmp_path)) == 2                  # the second one was still at work


def test_a_session_that_hangs_ends_with_all_its_processes(tmp_path: Path) -> None:
    """The receiver and the renderer never end by themselves here, and the shell waits for ever. nothing_left_running looks after it."""
    start = time.monotonic()
    res = _run_session(tmp_path, "stay\n", "[ $T != 5 ] || { : > ./hangs; gone; }", limit=6)
    assert res.returncode != 0 and b"ran into its limit" in res.stderr, (res.returncode, res.stderr)
    assert (tmp_path / "hangs").exists() and b"END T=" not in res.stdout
    assert time.monotonic() - start < 40


def test_signal_37_is_logged_and_the_receiver_starts_again(tmp_path: Path) -> None:
    _, err = _session(tmp_path, "stay\nstay\n", """
        [ $T != 40 ] || { echo 165 > ./end1; gone; }
        [ $T != 45 ] || cp ./rx_state ./state_down
        [ $T != 140 ] || { cp ./rx_state ./state_up; : > ./leave; }""")
    assert "WARN: the receiver ended by itself, rc=165 (signal 37)" in err
    log = _text(tmp_path, "sdr_daemon.log")
    assert "[launcher] WARN: the receiver ended by itself, rc=165 (signal 37)" in log
    assert "[launcher] Receiver started again (try 1 of 3, F3 5765 MHz, bw 5)" in log
    starts = _starts(tmp_path)
    assert [how for _, how in starts] == ["first", "--resume"] and "STALE_SHM" not in _text(tmp_path, "starts")
    assert 40 + 3 <= starts[1][0] <= 41 + 6           # after about 0.6 s (3 ticks from T=40/41), not at once
    # the bandwidth the radio streams with, then the channel
    assert _text(tmp_path, "analog.cmd").splitlines() == [
        "set-mode analog band F ch 3 freq 5765", "set-bw 5", "set-mode analog band F ch 3 freq 5765"]
    assert _text(tmp_path, "state_down").strip() == "restarting" and _text(tmp_path, "state_up").strip() == "watched"
    assert not (tmp_path / "resets").exists()
    assert _text(tmp_path, "locks").split("\n")[:2] == ["flock -n 9", "flock -u 9"]   # only the start was locked


def test_the_channel_picked_meanwhile_is_used(tmp_path: Path) -> None:
    _session(tmp_path, "stay\nstay\n", """
        [ $T != 40 ] || { echo 'set-mode analog band A ch 1 freq 5865' >> analog.cmd; echo 'set-sat 80' >> analog.cmd; }
        [ $T != 41 ] || echo 165 > ./end1
        [ $T != 100 ] || : > ./leave""")
    assert _text(tmp_path, "analog.cmd").splitlines()[-2:] == ["set-bw 5", "set-mode analog band A ch 1 freq 5865"]


def test_three_restarts_with_growing_waits_then_a_clear_end(tmp_path: Path) -> None:
    _, err = _session(tmp_path, "165\n139\n1\n165\nstay\n", "gone; [ $T != 120 ] || { cp ./rx_state ./state_end; : > ./leave; }")
    starts = _starts(tmp_path)
    # Without a picture so far the limit of three radio setups stays: no --resume.
    assert [how for _, how in starts] == ["first"] * 4
    waits = [b - a for (a, _), (b, _) in zip(starts, starts[1:])]
    assert 3 <= waits[0] <= 6 and 8 <= waits[1] <= 11 and 15 <= waits[2] <= 18, waits
    assert err.count("the receiver ended by itself") == 4
    assert "rc=139 (signal 11)" in err and "rc=1\n" in err and "ERROR: Receiver stopped" in err
    assert _text(tmp_path, "state_end").strip() == "stopped"


def test_only_a_minute_of_picture_clears_the_count(tmp_path: Path) -> None:
    assert "RX_TRIES_MAX=3\nRX_GOOD_S=60\n" in BLOCK
    out, err = _session(tmp_path, "stay\nstay\nstay\n", """
        [ $T != 20 ] || echo 165 > ./end1
        [ $T != 60 ] || { echo "$RX_TRIES" > ./early; echo 165 > ./end2; }
        # Later on a busy PC, where the fake receiver may miss a look, and the row starts again.
        [ $T -lt 200 ] || { [ "$RX_TRIES" -gt 0 ] && [ $T -lt 800 ]; } || { echo "$RX_TRIES" > ./late; : > ./leave; }""", "RX_GOOD_S=12\n")
    assert _text(tmp_path, "early").strip() == "1" and _text(tmp_path, "late").strip() == "0"
    assert "Receiver fine for 12 s after its restart" in err and "try 2 of 3" in err and "TRIES=0" in out


HEALTH = r"""
set -u
RUN_DIR=.
""" + FUNCS + r"""
RX_TRIES=1; f=0
look() { echo "frames=$f" > ./analog.status; RX_TICK=4; receiver_health; }          # once a second
on() { n=$1; while [ "$n" -gt 0 ]; do f=$((f + 30)); look; n=$((n - 1)); done; }
odd() { printf '%s' "$1" > ./analog.status; RX_TICK=4; receiver_health; }
look
"""


def test_a_picture_that_stops_and_goes_never_clears_the_count(tmp_path: Path) -> None:
    res = _run_sh(HEALTH + """
i=0; while [ "$i" -lt 60 ]; do on 1; look; i=$((i + 1)); done
echo "FLAPPING=$RX_TRIES"
on 59; echo "ALMOST=$RX_TRIES"
on 1; echo "MINUTE=$RX_TRIES"
""", tmp_path)
    assert res.stdout.decode().split() == ["FLAPPING=1", "ALMOST=1", "MINUTE=0"], res.stderr.decode()


@pytest.mark.parametrize("event", ["look", "f=5; look", "rm -f ./analog.status; RX_TICK=4; receiver_health", "odd ''",
                                   "odd 'frames='", "odd 'frames=12x'", "odd 'frames=-7'"])
def test_one_bad_look_starts_the_minute_again(tmp_path: Path, event: str) -> None:
    res = _run_sh(HEALTH + f"""
on 59; {event}
on 59; echo "AGAIN=$RX_TRIES"
on 2; echo "MINUTE=$RX_TRIES"
""", tmp_path)
    assert res.stdout.decode().split() == ["AGAIN=1", "MINUTE=0"], res.stderr.decode()


def test_watched_is_written_again_until_it_is_there(tmp_path: Path) -> None:
    """One failed write used to leave "restarting" for the rest of the session, with a healthy receiver."""
    res = _run_sh(HEALTH + """
state() { echo "$1=$(cat ./rx_state)"; }
echo restarting > ./rx_state; RX_WATCHED_SET=0
mv() { return 1; }                      # /data takes nothing
on 3; state full
unset -f mv
look; state still                       # no new pictures: nothing to say yet
on 1; state room
echo other > ./rx_state; on 2; state once
RX_TRIES=1; RX_GOOD=0; RX_WATCHED_SET=0; echo restarting > ./rx_state
mv() { return 1; }
on 65; echo "MINUTE=$RX_TRIES"; state minute
unset -f mv
on 1; state late
grep -c 'Receiver fine' ./sdr_daemon.log
""", tmp_path)
    assert res.stdout.decode().split() == [
        "full=restarting", "still=restarting", "room=watched", "once=other", "MINUTE=0", "minute=restarting", "late=watched",
        "1"], res.stderr.decode()


def test_the_state_is_written_in_one_step(tmp_path: Path) -> None:
    script = "set -u\nRUN_DIR=.\n" + _func(SRC, "rx_state_set") + r"""
state() { echo "$1=$(cat ./rx_state 2>/dev/null || echo none)"; [ ! -e ./rx_state.tmp ] || echo LEFTOVER; }
echo restarting > ./rx_state
mv() { echo "new=$(cat "$2")"; echo "still=$(cat "$3")"; command mv "$@"; }
rx_state_set watched; echo "rc=$?"; state after
mv() { return 1; }
rx_state_set restarting; echo "rc=$?"; state kept       # the old word stays whole
rx_state_set stopped; echo "rc=$?"; state gone          # nobody may wait for a restart that never comes
unset -f mv
echo watched > ./rx_state
printf() { return 1; }                                  # /data is full
rx_state_set stopped; echo "rc=$?"; state full
"""
    res = _run_sh(script, tmp_path)
    assert res.stdout.decode().split() == [
        "new=watched", "still=restarting", "rc=0", "after=watched", "rc=1", "kept=watched", "rc=1", "gone=none", "rc=1",
        "full=none"], res.stderr.decode()


def test_stopped_is_written_once_the_storage_has_room_again(tmp_path: Path) -> None:
    """One failed write used to lose "stopped" for the rest of the session: the pilot saw a frozen picture and no word."""
    _, err = _session(tmp_path, "165\n139\n1\n165\nstay\n", """
        gone
        [ $T != 120 ] || { cp ./rx_state ./state_full 2>/dev/null || echo none > ./state_full; : > ./room; }
        [ $T != 125 ] || cp ./rx_state ./state_room
        [ $T != 160 ] || { cp ./rx_state ./state_end; : > ./leave; }""", """
mv() {      # /data takes everything but the last word, until there is room again
    if [ "$(cat "$2" 2>/dev/null)" = stopped ]; then
        echo try >> ./stopped_tries
        [ -e ./room ] || return 1
    fi
    command mv "$@"
}
""")
    assert _text(tmp_path, "state_full").strip() == "none"       # and not "restarting", which would never come
    assert _text(tmp_path, "state_room").strip() == "stopped" == _text(tmp_path, "state_end").strip()
    assert len(_starts(tmp_path)) == 4                           # the first one and three restarts, none after that
    assert err.count("ERROR: Receiver stopped") == 1             # said once, however often the write is tried
    assert not (tmp_path / "rx_state.tmp").exists()
    tries = _text(tmp_path, "stopped_tries").count("try")
    assert tries > 10
    # Once it is written nobody writes it again: from T=120 on one more try, or two.
    assert tries <= 121


def test_the_first_watched_is_written_once_the_storage_has_room(tmp_path: Path) -> None:
    """Without the file a receiver that ends takes the session with it, although the launcher would start it again."""
    _session(tmp_path, "stay\n", """
        [ $T != 20 ] || { cp ./rx_state ./state_full 2>/dev/null || echo none > ./state_full; : > ./room; }
        [ $T -lt 60 ] || { [ ! -e ./rx_state ] && [ $T -lt 800 ]; } || { cp ./rx_state ./state_room; : > ./leave; }""", """
mv() { [ "${3:-}" != ./rx_state ] || [ -e ./room ] || return 1; command mv "$@"; }
""")
    assert _text(tmp_path, "state_full").strip() == "none"
    assert _text(tmp_path, "state_room").strip() == "watched"
    assert len(_starts(tmp_path)) == 1


def test_restarting_is_written_again_while_the_restart_waits(tmp_path: Path) -> None:
    res = _run_sh(HEALTH + """
START_LOCK=./start.lock
receiver_restart() { echo RESTARTED; }
state() { echo "$1=$(cat ./rx_state 2>/dev/null || echo none)"; }
sh -c 'exit 165' & RX_PID=$!
while kill -0 "$RX_PID" 2>/dev/null; do sleep 0.02; done
RX_TRIES=1                              # 8 looks until the second restart
mv() { return 1; }
receiver_watch; receiver_watch; state full
: > ./disp_stop
unset -f mv
receiver_watch; state ending
rm -f ./disp_stop
receiver_watch; state room
echo other > ./rx_state; receiver_watch; state once
""", tmp_path)
    assert res.stdout.decode().split() == ["full=none", "ending=none", "room=restarting", "once=other"], res.stderr.decode()


def test_stopped_is_not_written_into_a_session_that_ends(tmp_path: Path) -> None:
    res = _run_sh(HEALTH + """
RX_STOPPED_SET=0; RX_TRIES=3; RX_WAIT=1
START_LOCK=./start.lock
receiver_restart() { echo RESTARTED; }
: > ./disp_stop
receiver_watch; echo "ending=$(cat ./rx_state 2>/dev/null || echo none)"
rm -f ./disp_stop
receiver_watch; echo "live=$(cat ./rx_state)"
echo other > ./rx_state; RX_WAIT=0
receiver_watch; echo "once=$(cat ./rx_state)"
""", tmp_path)
    assert res.stdout.decode().split() == ["ending=none", "live=stopped", "once=other"], res.stderr.decode()


def test_only_a_menu_session_says_that_its_receiver_is_watched() -> None:
    main = SRC[SRC.index('\ncase "$cmd" in\n    start)\n'):]
    pc = main[:main.index("\n    start-menu)\n")]
    menu = main[main.index("\n    start-menu)\n"):main.index("\n    stop)\n")]
    assert "rx_state_set" not in pc and "wait_renderer" not in pc
    said = menu.index('[ -z "$RX_PID" ] || rx_state_set watched || RX_WATCHED_SET=0\n')
    assert menu.index("start_daemon_and_tune fg") < said < menu.index("attach_guard_async") < menu.index('"$DISP_BIN" --shm')
    assert not re.search(r'>\s*"\$RUN_DIR/rx_state"', SRC)       # every write goes through rx_state_set
    for part in (pc, menu, _func(SRC, "stop_daemons")):
        assert '"$RUN_DIR/rx_state.tmp"' in part


@pytest.mark.parametrize("ending", ["disp_stop", "start_lock", "digital", "renderer"])
def test_no_restart_while_the_session_ends(tmp_path: Path, ending: str) -> None:
    act = {"disp_stop": ": > ./disp_stop",
           "start_lock": "mkdir ./start.lock; echo bootA > ./start.lock/boot_id; echo $$ > ./start.lock/pid; : > ./start.lock/stop",
           "digital": "echo 'set-mode digital' >> ./analog.cmd", "renderer": ": > ./leave"}[ending]
    out, err = _session(tmp_path, "stay\nstay\n", f"""
        [ $T != 20 ] || {{ {act}; echo 143 > ./end1; }}
        [ $T != 90 ] || : > ./leave""")
    assert len(_starts(tmp_path)) == 1 and "started again" not in err
    if ending != "renderer":
        assert "receiver ended with the session, rc=143 (signal 15)" in out and "by itself" not in err


@pytest.mark.parametrize("case", ["lock", "radio_switch", "stale_switch"])
def test_restart_waits_for_whoever_works_on_the_radio(tmp_path: Path, case: str) -> None:
    busy, free = {"lock": (": > ./lock_held", "rm -f ./lock_held"),
                  "radio_switch": ("mkdir ./rf-switch.lock; echo bootA > ./rf-switch.lock/boot_id; echo $$ > ./rf-switch.lock/pid",
                                   "rm -rf ./rf-switch.lock"),
                  "stale_switch": ("mkdir ./rf-switch.lock; echo bootZ > ./rf-switch.lock/boot_id", ":")}[case]
    _session(tmp_path, "stay\nstay\n", f"""
        [ $T != 10 ] || {{ {busy}; echo 165 > ./end1; gone; }}
        [ $T != 30 ] || {{ {free}; }}
        [ $T != 50 ] || : > ./leave""")
    starts = _starts(tmp_path)
    assert len(starts) == 2 and ((starts[1][0] < 20) if case == "stale_switch" else (30 <= starts[1][0] <= 34)), starts


def test_guard_watcher_survives_the_restart(tmp_path: Path) -> None:
    """guard_reset_watch is another process: it lives by session_live and stream_healthy, which look at rx_state."""
    funcs = SRC[SRC.index("receiver_expected() {"):SRC.index("# Menu sessions run /vendor/odji_n3_analog_disp, whose")]
    funcs += _func(SRC, "stream_healthy") + _func(SRC, "session_live") + _func(SRC, "guard_reset_watch")
    script = r"""
set -u
RUN_DIR=.; T=0
alive=1
daemon_running() { [ "$alive" = 1 ]; }
disp_running() { return 0; }
flock() { :; }
guard_leave() { echo "T=$T UI down" >> ./ui; }
wait_glasses_stopped() { :; }
guarded_attach() { echo "T=$T UI up" >> ./ui; }
sleep() { T=$((T + 1)); world; }
""" + funcs
    ok = _run_sh(script + r"""
echo watched > rx_state
f=0
world() {
    [ $T != 5 ] || { alive=0; echo restarting > rx_state; }
    [ $T != 9 ] || { alive=1; f=0; }
    [ $T != 12 ] || echo watched > rx_state
    [ $T != 14 ] || : > ./guard_reset       # the new receiver asks for a radio reset
    [ $T != 30 ] || : > ./disp_stop
    [ "$alive" = 0 ] || f=$((f + 60)); echo "frames=$f" > ./analog.status
}
guard_reset_watch
echo "END=$T"
""", tmp_path)
    assert b"END=30" in ok.stdout, ok.stdout + ok.stderr
    assert re.findall(r"UI (\w+)", _text(tmp_path, "ui")) == ["down", "up"]
    # The wait for the first healthy picture goes on over a restart as well, and ends when nobody starts one again.
    for state, end in (("restarting", b"RC=0"), ("stopped", b"RC=1"), ("", b"RC=1")):
        (tmp_path / "disp_stop").unlink(missing_ok=True)
        res = _run_sh(script + rf"""
echo "{state}" > rx_state
alive=0; f=0
world() {{ [ $T != 4 ] || alive=1; [ "$alive" = 0 ] || f=$((f + 60)); echo "frames=$f" > ./analog.status; }}
stream_healthy 4 0; echo "RC=$?"
""", tmp_path)
        assert end in res.stdout, (state, res.stdout, res.stderr)


def test_a_restart_never_touches_the_radio_or_the_ui() -> None:
    code = "\n".join(line.split("#", 1)[0] for line in (BLOCK + _func(SRC, "start_daemon_and_tune")).splitlines())
    for word in ("s2_rf_switch", "ensure_sparrow2_hook", "USB3_CTL", "do_recover", "setprop", "guard_leave", "glasses", "gpio"):
        assert word not in code, word
    restart = BLOCK[BLOCK.index("receiver_restart() {"):]
    restart = restart[:restart.index("\n} 9< \"$RUN_DIR\"\n")]
    assert restart.index("flock -n 9 || return 1") < restart.index("session_ending") < restart.index("start_daemon_and_tune")
    assert restart.count("flock -u 9") == 2
    assert "9<&-" in _func(SRC, "start_daemon_and_tune")   # the receiver must not keep the recovery lock


def test_a_signal_during_the_restart_does_not_wait_for_our_own_lock() -> None:
    menu = SRC[SRC.index("    start-menu)\n        # Foreground"):]
    assert "trap 'trap \"\" INT TERM HUP; flock -u 9 2>/dev/null; do_recover --no-ui; exit 130' INT TERM HUP" in menu


def test_state_file_belongs_to_one_session() -> None:
    assert '"$RUN_DIR/disp_stop" "$RUN_DIR/rx_state"\n' in SRC and SRC.count('"$RUN_DIR/disp_stop" "$RUN_DIR/rx_state"\n') == 2
    assert '"$RUN_DIR/rx_state"' in _func(SRC, "stop_daemons").split("j=0", 1)[0]


def test_pc_start_logs_how_its_receiver_ended(tmp_path: Path) -> None:
    (tmp_path / "daemon").write_bytes(b"#!/bin/sh\n: > ./sdr_daemon.ready\nsleep 1\nexit 165\n")
    (tmp_path / "daemon").chmod(0o755)
    script = r"""
set -u
RUN_DIR=.; DAEMON_BIN=./daemon; RX_PID=old
daemon_running() { p="$(cat ./sdr_daemon.pid 2>/dev/null)"; [ -n "$p" ] && kill -0 "$p" 2>/dev/null; }
daemon_has_ready_marker() { return 0; }
""" + _func(SRC, "start_daemon_and_tune").replace("/system/bin/sh", "sh") + r"""
start_daemon_and_tune bg R 5 5806
echo "WATCHED=${RX_PID:-none}"
p="$(cat ./sdr_daemon.pid)"; kill -0 "$p" && echo ALIVE
i=0; while [ "$i" -lt 60 ] && ! grep -q ended ./sdr_daemon.log; do sleep 0.1; i=$((i + 1)); done
"""
    res = _run_sh(script, tmp_path)
    assert b"WATCHED=none" in res.stdout and b"ALIVE" in res.stdout, res.stdout + res.stderr
    assert "[launcher] The receiver ended, rc=165 (signal 37)" in _text(tmp_path, "sdr_daemon.log")
    assert _text(tmp_path, "analog.cmd") == "set-mode analog band R ch 5 freq 5806\n"
    # pkill -f and pgrep -f '[s]2_sdr_daemon' must find the receiver, never the shell that waits for it.
    launch = _func(SRC, "start_daemon_and_tune")
    launch = launch[launch.index("nohup /system/bin/sh -c '"):launch.index("</dev/null")]
    assert "s2_sdr_daemon" not in launch and "$DAEMON_BIN" not in launch


# ------------------------------------------------------------------ the renderer


def _c(name: str) -> str:
    start = re.search(rf"^static [\w ]+\**{name}\([^;{{]*\)\s*\{{", DISP, re.M)
    assert start, name
    return DISP[start.start():DISP.index("\n}\n", start.start()) + 3]


SETTINGS_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "n3_channel.h"
#define PICTURE_UNUSED
typedef struct { int std_mode, fast_bw, auto_level, ant_mode, vsign_pos, aspect_16_9, saturation, brightness, contrast, gamma,
    sharpness, despike, mono_comb, chroma_smooth, weak_adapt; chan_state chan; const char *cmd_path; } input_ctl_t;
static const char *const k_ant_cmds[] = {"set-ant zero\n", "set-ant one\n"};
static void send_analog_cmd(const char *path, const char *line) { (void)path; fputs(line, stdout); }
@CODE@
int main(void) {
    input_ctl_t ic = { .std_mode = 2, .fast_bw = 1, .auto_level = 0, .ant_mode = 1, .vsign_pos = 1, .aspect_16_9 = 1, .saturation = 80,
        .brightness = 5, .contrast = -10, .gamma = 5, .sharpness = 2, .despike = !MENU_DESPIKE_DEFAULT,
        .mono_comb = !MENU_MONO_COMB_DEFAULT, .chroma_smooth = 1, .weak_adapt = !MENU_WEAK_ADAPT_DEFAULT };
    chan_own(&ic.chan, "F3", 5765, 1);
    receiver_came_back(&ic);
    puts("--");
    ic.chan.n_tries = 1;                       /* a search is trying channels: the one it is on */
    ic.chan.tried = (scan_hit){ .mhz = 5732 };
    strcpy(ic.chan.tried.name, "R3");
    receiver_came_back(&ic);
    puts("--");
    send_picture_settings(&ic);                /* before the first picture */
    return 0;
}
"""


def test_a_new_receiver_gets_every_setting_and_the_channel(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    code = "".join(_c(n) for n in ("send_tune", "send_picture_tuning", "send_receiver_settings", "send_picture_settings",
                                   "receiver_came_back"))
    (tmp_path / "t.c").write_text(SETTINGS_C.replace("@CODE@", code), encoding="utf-8")
    exe = tmp_path / "t.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-variable", "-I", str(ROOT),
                    str(tmp_path / "t.c"), "-o", str(exe)], check=True, timeout=120)
    out = subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=20).stdout
    first, search, early = out.split("--\n")
    assert first.splitlines() == [
        "renderer-yuv 1", "set-standard 2", "set-vmode fast", "set-preset 1", "set-auto-level 0", "set-ant one", "set-ntsc-vflip 1",
        "set-aspect 16:9", "set-sat 80", "set-brightness 5", "set-contrast -10", "set-gamma 5", "set-sharpness 2", "set-despike 0",
        "set-mono-comb 0", "set-chroma-smooth 1", "set-weak-adapt 0", "set-mode analog band F ch 3 freq 5765"]
    assert search.splitlines()[-1] == "set-mode analog band R ch 3 freq 5732"
    assert "set-bw" not in first                # never on a radio that streams
    assert early.splitlines() == first.splitlines()[:-1] and "set-mode" not in early   # the channel is the launcher's


FIRST_C = r"""
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
@CODE@
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
int main(void) {
    const ready_mark none = ready_mark_read("ready");
    FILE *f = fopen("ready", "wb");
    CHECK(f);
    fclose(f);
    const ready_mark first = ready_mark_read("ready"), same = ready_mark_read("ready");
    CHECK(!none.exists && first.exists && first.sec > 0);
    ready_mark other = first, second_later = first, ns_later = first;
    other.ino++;
    second_later.sec++;                         /* the same inode, used again by a second replacement */
    ns_later.nsec++;
    static const rx_state menu[] = { RX_WATCHED, RX_RESTARTING }, alone[] = { RX_NOBODY, RX_STOPPED };
    for (int i = 0; i < 2; i++) {
        CHECK(!settings_lost(&first, &same, menu[i]));      /* a normal start */
        CHECK(settings_lost(&first, &other, menu[i]));
        CHECK(settings_lost(&first, &second_later, menu[i]));
        CHECK(settings_lost(&first, &ns_later, menu[i]));
        CHECK(settings_lost(&none, &first, menu[i]));       /* it was ending while we looked first */
        CHECK(!settings_lost(&first, &none, menu[i]));      /* no new one yet: its new memory brings the settings */
        CHECK(!settings_lost(&none, &none, menu[i]));
        CHECK(!settings_lost(&first, &other, alone[i]) && !settings_lost(&none, &first, alone[i]));
    }
    puts("OK");
    return 0;
}
"""


def test_a_receiver_replaced_before_the_first_picture(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    dvr = _read("n3_dvr.h")
    nsec = dvr[dvr.index("#if defined(__linux__) || defined(__ANDROID__)\n#define N3_ST_MTIME_NSEC"):]
    states = re.search(r"^typedef enum \{ RX_NOBODY.*\n", DISP, re.M)
    assert states
    code = (nsec[:nsec.index("#endif\n") + 7] + states[0]
            + DISP[DISP.index("/* Which receiver runs, by the file"):DISP.index('#include "n3_buzzer.h"')])
    (tmp_path / "t.c").write_text(FIRST_C.replace("@CODE@", code), encoding="utf-8")
    exe = tmp_path / "t.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", str(tmp_path / "t.c"), "-o", str(exe)], check=True, timeout=120)
    res = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=20)
    assert res.returncode == 0 and res.stdout.strip() == "OK", res.stdout + res.stderr


def test_the_first_picture_asks_which_receiver_it_is() -> None:
    main = DISP[DISP.index("int main("):]
    looked = main.index("first_rx = ready_mark_read(DAEMON_READY_PATH);")
    assert looked < main.index("load_and_apply_analog_conf(&ic")          # else a restart in between goes unseen
    asked = main.index("if (settings_lost(&first_rx, &this_rx, rx_state_read(RX_STATE_PATH))) {")
    assert main.index("last_word =") < asked < main.index("ic.live = 1;", asked) < main.index("SHM3 re-created; re-mapped")
    body = main[asked:main.index("}", asked)]
    assert "send_picture_settings(&ic);" in body and "receiver_came_back" not in body and "send_tune" not in body


def test_settings_are_sent_when_the_memory_was_made_again() -> None:
    live = DISP[DISP.index("SHM3 re-created; re-mapped"):]
    assert live.index("receiver_came_back(&ic);") < live.index("continue;") < live.index("receiver_notice(rx_state_read(RX_STATE_PATH));")
    assert "send_receiver_settings(ic);" in _c("load_and_apply_analog_conf")   # the same list at the start
    # Before the first picture: the session does not end while the launcher starts the receiver again.
    wait = DISP[DISP.index("if (wait_daemon_gone(DAEMON_PID_PATH)"):]
    assert "(rx == RX_NOBODY || rx == RX_STOPPED)" in wait[:wait.index("last_word =")]


def test_the_pilot_is_told() -> None:
    notice = _c("receiver_notice")
    shown = re.findall(r'"(Receiver [^"]+)"', notice)
    assert shown == ["Receiver stopped, hold Back to leave", "Receiver stopped, restarting"]
    assert all(len(text) <= 40 for text in shown)
    assert '"RECEIVER STOPPED"' in notice
    states = set(re.findall(r"^\s*rx_state_set (\w+)\b", BLOCK, re.M))
    assert states == {"watched", "restarting", "stopped"} == set(re.findall(r'!strncmp\(text, "(\w+)"', _c("rx_state_read")))


NOTICE_C = r"""
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
static char dvr_notice[80];
static int dvr_notice_bad;
static uint64_t dvr_notice_until;
static uint64_t now_us(void) { return 1; }
static const char *dvr_notice_text(void) { return dvr_notice[0] ? dvr_notice : NULL; }
static void dvr_notify(const char *log, int bad, const char *shown) {
    snprintf(dvr_notice, sizeof dvr_notice, "%s", shown);
    dvr_notice_bad = bad;
    dvr_notice_until = now_us() + 4000000u;
    printf("log %s\n", log);
}
@CODE@
int main(int argc, char **argv) {           /* each argument is one look at that file */
    for (int i = 1; i < argc; i++) {
        dvr_notice[0] = 0;                  /* the last one has had its time */
        receiver_notice(rx_state_read(argv[i]));
        printf("shown %s\n", dvr_notice[0] ? dvr_notice : "-");
        if (dvr_notice[0] && (!dvr_notice_bad || dvr_notice_until <= now_us()))
            return 1;                       /* in red, and for a while */
    }
    return 0;
}
"""


def test_the_pilot_reads_stopped_as_soon_as_it_is_written(tmp_path: Path) -> None:
    """What the launcher leaves behind (restarting, then no file while /data is full, then stopped), as the renderer sees it."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    states = re.search(r"^typedef enum \{ RX_NOBODY.*\n", DISP, re.M)
    assert states
    code = _c("read_tail") + states[0] + _c("rx_state_read") + _c("receiver_notice")
    (tmp_path / "t.c").write_text(NOTICE_C.replace("@CODE@", code), encoding="utf-8")
    exe = tmp_path / "t.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", str(tmp_path / "t.c"), "-o", str(exe)], check=True, timeout=120)
    for word in ("watched", "restarting", "stopped"):
        (tmp_path / word).write_bytes(word.encode() + b"\n")

    def shown(*files: str) -> list[str]:
        return subprocess.run([str(exe), *files], cwd=tmp_path, capture_output=True, text=True, check=True, timeout=20).stdout.splitlines()

    assert shown("restarting", "missing", "stopped", "stopped") == [
        "log RECEIVER RESTARTING", "shown Receiver stopped, restarting", "shown -",
        "log RECEIVER STOPPED", "shown Receiver stopped, hold Back to leave", "shown Receiver stopped, hold Back to leave"]
    assert shown("missing", "watched", "missing") == ["shown -"] * 3      # a session of the PC has no rx_state: it stays quiet


def test_the_renderer_still_leaves_signals_alone() -> None:
    assert "rt_sigaction" not in DISP and "n3_rt_sig" not in DISP
    assert (REPO / "device/prebuilt/analog/n3_analog_launcher.sh").exists()
