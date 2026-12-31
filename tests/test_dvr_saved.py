# SPDX-License-Identifier: GPL-3.0-or-later
"""Nobody says "saved" without the recorder's own last word for it. No hardware.

The goggles' side is in device/analog-sdr/test_n3_dvr.c and tests/test_n3_djirec.c. Here: the PC app, and how our own MP4
recorder names its files after it has closed them (the real avc_close of n3_avc.h, compiled for this host)."""

from __future__ import annotations

import ast
import os
import re
import shutil
import subprocess
from pathlib import Path
from types import SimpleNamespace

import pytest

from fake_goggles import _TOOLS, posix_shell
from openn3display.analog import _clip_name, _parse_avc_status, _split_status, channel_freq_mhz
from test_dvr_needs_sd_card import CARD, STUBS
from test_wave3_dvr import SDR, _function, _source

ROOT = Path(__file__).resolve().parents[1]
CLIP = "/mnt/media_rw/sdcard0/DCIM/100MEDIA/DJI_0042.MOV"


def _status(active: int, state: str | None, clip: str = CLIP) -> str:
    text = f"recording={active}\ndvr_frames=600\ndvr_file={clip}\nsegment=0\n"
    return text if state is None else text + f"state={state}\n"


def _ask(ctl, monkeypatch, action: str, stdout: str) -> tuple[bool, str]:
    monkeypatch.setattr(ctl, "_has_adb", lambda: True)
    monkeypatch.setattr(ctl.dev, "shell", lambda *_a, **_kw: SimpleNamespace(returncode=0, stdout=stdout, stderr=""))
    return ctl.set_dvr(action)


@pytest.mark.parametrize("action", ["stop", "toggle"])
@pytest.mark.parametrize(("stdout", "ok", "said"), [
    (_status(0, "saved"), True, f"Recording stopped and saved: {CLIP}"),
    (_status(0, "stopped", ""), True, "Recording stopped (no clip saved)."),
    (_status(0, "stopped"), True, "Recording stopped (no clip saved)."),
    # The recorder's last word never came: /data is full, or it was killed. A file name is no proof.
    (_status(0, "recording"), False, "Recording stopped (save unconfirmed)."),
    (_status(0, "rollover"), False, "Recording stopped (save unconfirmed)."),
    (_status(0, None), False, "Recording stopped (save unconfirmed)."),
    (_status(0, "saved", ""), False, "Recording stopped (save unconfirmed)."),
    (_status(0, "Saved"), False, "Recording stopped (save unconfirmed)."),
    ("recording=0\n", False, "Recording stopped (save unconfirmed)."),
    (_status(0, "error:no file"), False, "Recording ended with an error: no file."),
    (_status(0, "error:bad file"), False, "Recording ended with an error: bad file."),
    (_status(0, "error:"), False, "Recording ended with an error: unknown."),
])
def test_the_pc_says_saved_only_when_the_recorder_did(ctl, monkeypatch, action, stdout, ok, said) -> None:
    assert _ask(ctl, monkeypatch, action, stdout) == (ok, said)


@pytest.mark.parametrize("action", ["stop", "toggle"])
@pytest.mark.parametrize("state", ["recording", "rollover", "saved"])
def test_a_recording_that_goes_on_is_not_saved(ctl, monkeypatch, action, state) -> None:
    """Also a toggle that was meant to stop it: no IDLE=1, so a recording ran before the request."""
    assert _ask(ctl, monkeypatch, action, _status(1, state)) == (
        False, "The recording has not ended yet, so the save is unconfirmed. Check the goggles.")


def test_a_toggle_that_starts_a_recording_says_so(ctl, monkeypatch) -> None:
    ok, said = _ask(ctl, monkeypatch, "toggle", "IDLE=1\n" + _status(1, "recording") + "WANTED=1\n")
    assert ok and said.startswith("DVR recording active")
    # Not idle by an old avc.status only, and it records now: the request is still there, so nothing was stopped.
    assert _ask(ctl, monkeypatch, "toggle", _status(1, "recording") + "WANTED=1\n") == (True, "Recording is starting.")


def test_a_start_that_fails_names_the_reason(ctl, monkeypatch) -> None:
    assert _ask(ctl, monkeypatch, "start", _status(0, "error:no answer", "")) == (
        False, "Recording ended with an error: no answer.")
    # What an earlier recording left is no answer to a start.
    ok, said = _ask(ctl, monkeypatch, "start", _status(0, "saved"))
    assert not ok and "not confirmed" in said


def test_no_answer_at_all(ctl, monkeypatch) -> None:
    assert _ask(ctl, monkeypatch, "stop", "garbage\n") == (False, "Recording stopped (save unconfirmed).")
    # No IDLE=1: something recorded before the toggle, so this was a stop.
    assert _ask(ctl, monkeypatch, "toggle", "garbage\n") == (False, "Recording stopped (save unconfirmed).")
    for action, stdout in (("start", "garbage\n"), ("start", ""), ("toggle", "IDLE=1\ngarbage\n"), ("toggle", "IDLE=1\n")):
        ok, said = _ask(ctl, monkeypatch, action, stdout)
        assert not ok and "not confirmed" in said


# ---- the same texts for the goggles and for the PC ----

_TEXT = r'("(?:[^"\\]|\\.)*")'


def _status_texts() -> list[tuple[str, bool, bool, str, str]]:
    """The list in test_n3_dvr.c, which avc_status_read() and the renderer's notices are tested with there."""
    source = _source("test_n3_dvr.c")
    start = source.index("/* STATUS TEXTS */")
    block = source[start : source.index("/* END */", start)]
    rows = re.findall(rf"^    \{{{_TEXT}, ([01]), ([01]), {_TEXT}, {_TEXT}\}},$", block, re.M)
    assert len(rows) == block.count("\n    {") > 40  # no line of the list was missed
    return [(ast.literal_eval(text), valid == "1", active == "1", ast.literal_eval(state), ast.literal_eval(clip))
            for text, valid, active, state, clip in rows]


TEXTS = _status_texts()


def _status_bytes() -> list[tuple[bytes, bool, bool]]:
    """The second list there: not only ASCII, and what is no name of a clip."""
    source = _source("test_n3_dvr.c")
    start = source.index("/* STATUS BYTES */")
    block = source[start : source.index("/* END */", start)]
    rows = re.findall(rf"^    \{{{_TEXT}, ([01]), ([01])\}},$", block, re.M)
    assert len(rows) == block.count("\n    {") > 40
    assert not re.search(r"\\x[0-9a-f]{3}", block)  # C would read one longer escape, Python would not
    return [(ast.literal_eval("b" + text), valid == "1", saved == "1") for text, valid, saved in rows]


BYTES = _status_bytes()
_HEAD, _TAIL = b"recording=0\ndvr_file=", b"\nstate=saved\n"


def _long(size: int, name: bytes = b"") -> bytes:
    """A status of this many bytes."""
    return _HEAD + name + b"a" * (size - len(_HEAD) - len(name) - len(_TAIL)) + _TAIL


# What a C string cannot hold, and the longest status there can be.
MORE_BYTES = [(_long(510), True, True), (_long(511), False, False), (_long(510, b"\xc3\xa9"), True, True),
              (_long(510, b"\xc3"), False, False), (_HEAD + b"/DCIM/TE\0ST.MOV" + _TAIL, False, False),
              (_HEAD + b"/DCIM/TEST.MOV" + _TAIL + b"\0", False, False)]


def _answer_to_a_stop(text: str, valid: bool, active: bool, state: str, clip: str) -> tuple[bool, str]:
    if valid and state.startswith("error:"):
        return False, f"Recording ended with an error: {state[6:] or 'unknown'}."
    if valid and active:
        return False, "The recording has not ended yet, so the save is unconfirmed. Check the goggles."
    if valid and state == "saved" and clip:
        return True, f"Recording stopped and saved: {text.partition('dvr_file=')[2].partition(chr(10))[0]}"
    if valid and state == "stopped":
        return True, "Recording stopped (no clip saved)."
    return False, "Recording stopped (save unconfirmed)."


def test_the_list_has_the_texts_that_were_read_differently() -> None:
    valid = {text: ok for text, ok, *_ in TEXTS}
    assert valid["recording=0\nstate=unconfirmed\n"] and valid["recording=0\nstate=stopped\n"]
    assert not valid["state=saved\nstate=error:no file\n"] and not valid["state=saved\n"] and not valid["state=stopped\n"]
    assert not valid["recording=0\ndvr_file=/x/DJI_0042.MOV\nstate=saved"]


@pytest.mark.parametrize(("text", "valid", "active", "state", "clip"), TEXTS)
def test_the_pc_reads_a_status_as_the_goggles_do(ctl, monkeypatch, text, valid, active, state, clip) -> None:
    found = _parse_avc_status(text)
    assert (found is not None) == valid
    if found is not None:
        assert (found["recording"] == "1", found["state"]) == (active, state)
        assert _clip_name(found.get("dvr_file", "")) == clip
    want = _answer_to_a_stop(text, valid, active, state, clip)
    marked = f"__STATUS_BEGIN__\n{text}__STATUS_END__\n"
    for action in ("stop", "toggle"):
        assert _ask(ctl, monkeypatch, action, text) == want
        assert _ask(ctl, monkeypatch, action, marked) == want
    assert _ask(ctl, monkeypatch, "start", marked)[0] == (valid and active)
    assert ctl._parse_live("DISP=1\n" + marked, True)["recording"] is (valid and active)
    assert ctl._parse_live(marked, False)["recording"] is False  # of a session that is over


def test_what_no_line_of_the_list_can_say() -> None:
    whole = _status(0, "saved")
    assert _parse_avc_status(whole)
    assert _parse_avc_status(whole.replace("DJI", "D\0I")) is None
    assert _parse_avc_status(whole.replace("\n", "\r\n")) is None
    assert _parse_avc_status(whole.encode()) == _parse_avc_status(whole)
    assert _parse_avc_status(whole.encode().replace(b"DJI", b"D\xffI")) is None  # not UTF-8
    assert _parse_avc_status(b"") is None and _parse_avc_status("") is None
    head, tail = "recording=0\ndvr_file=", "\nstate=saved\n"
    for size in (509, 510, 511, 512):  # from 511 on avc_status_read() cannot tell it from a cut one
        text = head + "a" * (size - len(head) - len(tail)) + tail
        assert (_parse_avc_status(text) is not None) == (size < 511)


def test_only_what_is_between_the_marks_is_the_status(ctl, monkeypatch) -> None:
    unconfirmed = (False, "Recording stopped (save unconfirmed).")
    saved = _status(0, "saved")
    assert _ask(ctl, monkeypatch, "stop", "__STATUS_BEGIN__\n" + saved) == unconfirmed  # the answer broke off
    assert _ask(ctl, monkeypatch, "stop", f"__STATUS_BEGIN__\nIDLE=1\n{saved}__STATUS_END__\n") == unconfirmed
    assert _ask(ctl, monkeypatch, "stop", f"__STATUS_BEGIN__\n__STATUS_END__\n{saved}") == unconfirmed
    assert _ask(ctl, monkeypatch, "stop", "IDLE=1\n__STATUS_BEGIN__\n__STATUS_END__\n") == (True, "No recording was running.")
    live = ctl._parse_live(f"__STATUS_BEGIN__\n__STATUS_END__\n{_status(1, 'recording')}rssi=-52\n", True)
    assert live["recording"] is False and live["rssi_db"] == -52


def _hex(raw: bytes) -> str:
    """What od -v -An -tx1 makes of it."""
    rows = [raw[i : i + 16] for i in range(0, len(raw), 16)]
    return "__STATUS_HEX_BEGIN__\n" + "".join(f" {row.hex(' ')}\n" for row in rows) + "__STATUS_HEX_END__\n"


def test_a_status_in_hex_digits_is_read_to_the_byte(ctl, monkeypatch) -> None:
    unconfirmed = (False, "Recording stopped (save unconfirmed).")
    saved, runs = _status(0, "saved").encode(), _status(1, "recording").encode()
    every = bytes(range(256))
    assert _split_status("IDLE=1\n" + _hex(every) + "WANTED=1\n") == ("IDLE=1\n\nWANTED=1\n", every)
    assert _ask(ctl, monkeypatch, "stop", _hex(saved)) == (True, f"Recording stopped and saved: {CLIP}")
    for damaged in (
        _hex(saved).replace("__STATUS_HEX_END__\n", ""),  # the answer broke off
        _hex(saved).replace("__STATUS_HEX_END__", "7__STATUS_HEX_END__"),  # half a byte
        _hex(saved).replace("0a", "0g"),
        _hex(b""),
        _hex(b"") + saved.decode(),  # behind the marks
    ):
        assert _ask(ctl, monkeypatch, "stop", damaged) == unconfirmed
    assert _ask(ctl, monkeypatch, "stop", "IDLE=1\n" + _hex(b"")) == (True, "No recording was running.")
    ok, said = _ask(ctl, monkeypatch, "toggle", "IDLE=1\n" + _hex(runs) + "WANTED=1\n")
    assert ok and said.startswith("DVR recording active")

    around = "tuned_band=4\ntuned_ch=5\nrssi=-52\n"
    receiver = {"channel": "R5", "freq_mhz": channel_freq_mhz("R", 5), "rssi_db": -52}
    live = ctl._parse_live("DISP=1\n" + _hex(runs) + around, True)
    assert live == {"recording": True, "dvr_frames": 600, "dvr_file": CLIP, **receiver}
    live = ctl._parse_live("DISP=1\n" + _hex(runs.replace(b"\n", b"\r\n")) + around, True)
    assert live == {"recording": False, **receiver}


def _over_adb(ctl, goggles, monkeypatch, tmp_path: Path) -> None:
    """The goggles' answers take the way they have on a real PC: the text mode of DeviceController._run()."""
    script = tmp_path / "command.sh"

    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess:
        script.write_bytes(f"MODEL=''; FW=''\n{_TOOLS}{goggles._map(cmd)}".encode())
        r = ctl.dev._run([posix_shell(), script.as_posix()], timeout=60, encoding="utf-8", errors="replace")
        if os.name == "nt" and r.returncode == 0xC0000142:
            pytest.skip("Git Bash could not start in this Windows environment")
        return r

    monkeypatch.setattr(goggles, "shell", shell)
    monkeypatch.setattr(ctl.dev, "shell", shell)


PAYLOADS = [
    pytest.param(b"state=saved\n", True, id="whole"),
    pytest.param(b"state=saved", False, id="no newline"),
    pytest.param(b"state=saved\r", False, id="CR"),
    pytest.param(b"state=saved\r\n", False, id="CRLF"),
    pytest.param(b"state=saved\nstate=error:no file\n", False, id="twice"),
    pytest.param(b"state=saved\x00\n", False, id="NUL"),
]


@pytest.mark.parametrize("action", ["stop", "toggle"])
@pytest.mark.parametrize(("end", "saved"), PAYLOADS)
def test_the_way_to_the_pc_repairs_no_status(ctl, goggles, monkeypatch, tmp_path, action, end, saved) -> None:
    """A status that the goggles take for damaged must not reach the PC as a whole one."""
    _over_adb(ctl, goggles, monkeypatch, tmp_path)
    assert goggles.shell(r"printf 'a\rb\r\nc\n'").stdout == "a\nb\nc\n"  # what this way does to plain text
    (goggles.path("/data/local/tmp/odji") / "last_word").write_bytes(_status(0, None).encode() + end)
    said = _on_goggles(ctl, goggles, monkeypatch, action, "cp last_word avc.status", before=_status(1, "recording"))
    assert said == ((True, f"Recording stopped and saved: {CLIP}") if saved else
                    (False, "Recording stopped (save unconfirmed)."))


@pytest.mark.parametrize(("raw", "valid", "saved"), BYTES + MORE_BYTES)
def test_the_pc_reads_every_byte_as_the_goggles_do(ctl, goggles, monkeypatch, tmp_path, raw, valid, saved) -> None:
    found = _parse_avc_status(raw)
    assert (found is not None) == valid and bool(found and _clip_name(found.get("dvr_file", ""))) == saved
    _over_adb(ctl, goggles, monkeypatch, tmp_path)
    (goggles.path("/data/local/tmp/odji") / "last_word").write_bytes(raw)
    said = _on_goggles(ctl, goggles, monkeypatch, "stop", "cp last_word avc.status", before=_status(1, "recording"))
    if saved:
        clip = raw.partition(b"dvr_file=")[2].partition(b"\n")[0].decode("utf-8")
        assert said == (True, f"Recording stopped and saved: {clip}")
    else:
        assert said == (False, "Recording stopped (save unconfirmed).")


@pytest.mark.parametrize(("end", "whole"), PAYLOADS)
def test_the_window_shows_a_recording_only_for_a_whole_status(ctl, goggles, monkeypatch, tmp_path, end, whole) -> None:
    _over_adb(ctl, goggles, monkeypatch, tmp_path)
    monkeypatch.setattr(ctl, "_has_adb", lambda: True)
    run_dir = goggles.path("/data/local/tmp/odji")
    (run_dir / "analog-on").touch()
    (run_dir / "analog.status").write_bytes(b"tuned_band=4\ntuned_ch=5\nrssi=-52\n")
    (run_dir / "avc.status").write_bytes(_status(1, None).encode() + end)
    for live in (ctl.read_live(), ctl.query_analog_status(persist_armed=False)):
        assert live["analog_running"] and live["recording"] is whole and live.get("dvr_file") == (CLIP if whole else None)
        assert live["channel"] == "R5" and live["rssi_db"] == -52


def _on_goggles(ctl, goggles, monkeypatch, action: str, answer: str, before: str = _status(0, "saved")) -> tuple[bool, str]:
    """The real command in a shell. The renderer takes the request and does `answer`."""
    run_dir = goggles.path("/data/local/tmp/odji")
    run_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "avc.status").write_bytes(before.encode())  # of the recording before
    stubs = STUBS.format(card=CARD, after=0) + f"sleep() {{ [ ! -e dvr.request ] || {{ rm -f dvr.request; {answer}; }}; }}\n"
    monkeypatch.setattr(ctl, "_has_adb", lambda: True)
    monkeypatch.setattr(ctl.dev, "shell", lambda cmd, timeout=20.0: goggles.shell(stubs + cmd, 60))
    return ctl.set_dvr(action)


def test_an_old_clip_is_not_the_answer_to_a_new_request(ctl, goggles, monkeypatch) -> None:
    assert _on_goggles(ctl, goggles, monkeypatch, "stop", ":") == (True, "No recording was running.")
    assert _on_goggles(ctl, goggles, monkeypatch, "toggle", "rm -f avc.status; : > avc.request") == (True, "Recording is starting.")
    (goggles.path("/data/local/tmp/odji") / "avc.request").unlink()
    ok, said = _on_goggles(ctl, goggles, monkeypatch, "toggle", ":")  # taken, and nothing began
    assert not ok and "not confirmed" in said


@pytest.mark.parametrize("action", ["stop", "toggle"])
@pytest.mark.parametrize("before", [None, "recording=0\ndvr_frames=0\ndvr_file=\nsegment=0\nstate=unconfirmed\n"])
def test_a_stop_while_our_recorder_takes_over_is_not_idle(ctl, goggles, monkeypatch, action, before) -> None:
    """DJI's recorder failed and is being ended: no avc.request and no recording=1, only djirec.active is left."""
    run_dir = goggles.path("/data/local/tmp/odji")
    run_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "djirec.active").write_bytes(b"boot\n")
    status = run_dir / "avc.status"
    if before is None:
        shell = goggles.shell
        monkeypatch.setattr(goggles, "shell", lambda cmd, t=20.0: (status.unlink(), shell(cmd, t))[1])
    ok, said = _on_goggles(ctl, goggles, monkeypatch, action, ":", before or _status(0, "saved"))
    assert not ok and "unconfirmed" in said, said


@pytest.mark.parametrize(("text", "valid", "active", "state", "clip"), TEXTS)
def test_a_real_shell_brings_every_status_as_it_is(ctl, goggles, monkeypatch, text, valid, active, state, clip) -> None:
    """To the last byte: a missing newline at the end is what shows that a status was cut off."""
    (goggles.path("/data/local/tmp/odji") / "last_word").write_bytes(text.encode())
    said = _on_goggles(ctl, goggles, monkeypatch, "stop", "cp last_word avc.status", before=_status(1, "recording"))
    assert said == _answer_to_a_stop(text, valid, active, state, clip)


def test_without_a_status_nothing_is_saved(ctl, goggles, monkeypatch) -> None:
    before = _status(1, "recording")
    for action in ("stop", "toggle"):
        assert _on_goggles(ctl, goggles, monkeypatch, action, "rm -f avc.status", before) == (
            False, "Recording stopped (save unconfirmed).")


# What avc_status_mark_unconfirmed() writes, no file (it could not), and what a dead recorder may leave.
NO_LAST_WORD = ("recording=0\ndvr_frames=0\ndvr_file=\nsegment=0\nstate=unconfirmed\n", None, "", "recording=1\n",
                _status(1, "recording")[:-1], _status(1, None), "recording=1\n" + _status(1, "recording"))


@pytest.mark.parametrize("left", NO_LAST_WORD)
def test_the_window_offers_record_again_after_an_unconfirmed_end(ctl, goggles, monkeypatch, left) -> None:
    run_dir = goggles.path("/data/local/tmp/odji")
    monkeypatch.setattr(ctl, "_has_adb", lambda: True)
    (run_dir / "analog-on").touch()
    (run_dir / "analog.status").write_bytes(b"tuned_band=4\ntuned_ch=5\nrssi=-52\n")
    status = run_dir / "avc.status"
    status.write_bytes(_status(1, "recording").encode())
    live = ctl.read_live()
    assert live["analog_running"] and live["recording"] is True and live["dvr_file"] == CLIP and live["channel"] == "R5"
    status.unlink()
    if left is not None:
        status.write_bytes(left.encode())
    live = ctl.read_live()
    assert live["analog_running"] and live["recording"] is False and live["channel"] == "R5" and live["rssi_db"] == -52
    assert ctl.query_analog_status(persist_armed=False)["recording"] is False
    if left == NO_LAST_WORD[0]:  # and Record works
        ok, said = _on_goggles(ctl, goggles, monkeypatch, "start",
                               "printf 'recording=1\\nstate=recording\\n' > avc.status", before=left)
        assert ok and said.startswith("DVR recording active")
        assert ctl.read_live()["recording"] is True


CLOSE_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define N3_AVC_TEST
static uint64_t now_us(void) { return 0; }
#include "n3_avc.h"
#ifdef _WIN32
#include <io.h>
#define lstat(path, st) stat(path, st)
#define fsync(fd) _commit(fd)
#endif
@CODE@
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
static struct stat original;
static FILE *begin(const char *path) {
    FILE *f = fopen(path, "wb+");
    CHECK(f && !mp4_begin(&enc.movie, f));
    snprintf(enc.path, sizeof enc.path, "%s", path);
    CHECK(!stat(path, &original));
    return f;
}
static void picture(void) {
    static const uint8_t au[] = {0, 0, 0, 1, 0x67, 100, 0, 52, 1, 0, 0, 0, 1, 0x68, 1, 0, 0, 0, 1, 0x65, 0x88, 1, 2, 0x80};
    CHECK(!mp4_nals(&enc.movie, au, sizeof au, 1500, 0) && enc.movie.count == 1);
}
int main(void) {
    CHECK(!avc_close(begin("a.mp4"), &original)); /* stopped before the first picture */
    CHECK(access("a.mp4", F_OK) && !enc.path[0] && !enc.last_kept[0]);
    FILE *f = begin("b.mp4");
    picture();
    CHECK(avc_close(f, &original) == 1 && !access("b.mp4", F_OK));
    CHECK(!strcmp(enc.path, "b.mp4") && !strcmp(enc.last_kept, "b.mp4") && !enc.close_failed);
    CHECK(!avc_close(begin("c.mp4"), &original)); /* a new file that got nothing: the one before it is the clip */
    CHECK(access("c.mp4", F_OK) && !access("b.mp4", F_OK) && !strcmp(enc.path, "b.mp4") && !enc.close_failed);
    f = begin("d.mp4"); /* the card fails while the file is finished: it stays, and it is not called saved */
    picture();
    fclose(f);
    f = enc.movie.file = fopen("d.mp4", "rb");
    CHECK(f && avc_close(f, &original) == 1 && !access("d.mp4", F_OK) && !strcmp(enc.path, "d.mp4") && enc.close_failed);
    puts("OK");
    return 0;
}
"""


def test_our_own_recorder_never_names_a_file_it_removed(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    (tmp_path / "t.c").write_text(CLOSE_C.replace("@CODE@", _function(_source("n3_avc.h"), "avc_close")), encoding="utf-8")
    exe = tmp_path / "t.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    subprocess.run([compiler, "-O2", *extra, "-I", str(SDR), "-I", str(ROOT / "device/pc-display/include"),
                    str(tmp_path / "t.c"), "-lm", "-o", str(exe)], check=True, timeout=120)
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=30)
    assert run.returncode == 0 and run.stdout.strip() == "OK", run.stdout + run.stderr


def test_the_mp4_worker_says_what_its_files_say() -> None:
    avc = _source("n3_avc.h")
    run = _function(avc, "avc_run")
    # An empty last file does not hide the good one before it, and a file that could not be finished is an error.
    assert "const int kept = wr.kept || enc.last_kept[0];" in run
    assert run.index('if (enc.close_failed && strncmp(why, "error", 5))') < run.index("const int kept =") < run.index("avc_status(0, state)")
    # And it says so last of all: a crash while the encoder is let go must not follow a "saved".
    end = run[run.index("avc_status(0, state)"):]
    assert run.rindex("deinit();") < run.index("avc_status(0, state)") and run.count("avc_status(0, state)") == 1
    assert re.fullmatch(r"avc_status\(0, state\);\s*return failed \? 1 : 0;\s*\}", end)
    # Every place that removes a file corrects the name.
    for name in ("avc_open", "avc_close", "avc_start_file"):
        body = _function(avc, name)
        assert body.index("avc_path_closed(0);", body.index("unlink(enc.path)")), name
