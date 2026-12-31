# SPDX-License-Identifier: GPL-3.0-or-later
"""Head tracking in the app and on the command line, with stand-ins for the goggles and for the tracker."""

from __future__ import annotations

from contextlib import contextmanager
import ctypes
import subprocess
import sys
import threading
import time
from types import SimpleNamespace
from typing import Any, Iterator
from unittest.mock import MagicMock, patch

import pytest

from fake_app import headless_app
from openn3display import app as app_mod, cli, head_tracker
from openn3display.config import StreamConfig
from openn3display.device import HEAD_PORT, HEAD_USB_PORT, DeviceController
from openn3display.flow import Live
from openn3display.head_tracker import prepare_reader
from openn3display.hotkey import VK_HOME
from openn3display.state import AppState
from openn3display.streamer import StreamStats
from openn3display.ui.theme import BLUE, SOFT
from test_window import _settle, stand_ins, wait, window  # noqa: F401  (window is a fixture)


class Stream:
    """The app with a stream that runs until end(), and the calls that head tracking and the goggles got, in order."""

    def __init__(self, ins: MagicMock, **settings: Any) -> None:
        self.app = headless_app()
        self.app._refresh_all_status_async = MagicMock()
        self.app.cfg = StreamConfig(**{"head_tracking": True, **settings})
        self.calls: list[str] = []
        self.live, self._over = threading.Event(), threading.Event()
        self.app._center_key.start.return_value = True
        self.app._center_key.stop.side_effect = self._note("shortcut back")
        self.tracker = MagicMock(stopped=False)
        self.tracker.start.side_effect = self._note("track")
        self.tracker.stop.side_effect = self._note("tracker.stop")
        self.dev = ins.dev_cls.return_value
        self.dev.cfg, self.dev.encoder = self.app.cfg, "qsv-zc"
        self.dev.start_receiver.return_value = (True, "")
        self.dev.start_head_reader.return_value = "ok"
        self.dev.setup_usb_forward.return_value = (True, "")
        self.dev.restore_stock_ui.side_effect = lambda: self.calls.append("dji screen") or (True, "")
        self.dev.cancel_head_start.side_effect = self._note("cancel request")
        self.dev.remove_usb_forward.side_effect = lambda port: self.calls.append(f"forward {port} removed")

    def _note(self, name: str) -> Any:
        return lambda *_a: self.calls.append(name)

    def _run(self) -> StreamStats:
        self.calls.append("picture")
        self.live.set()
        assert self._over.wait(5)
        return StreamStats()

    def begin(self) -> None:
        app_mod.StreamWorker.return_value.run.side_effect = self._run  # type: ignore[attr-defined]
        self.app._on_start_stream()
        assert self.live.wait(5)

    def end(self) -> None:
        self._over.set()
        wait(lambda: self.app._refresh_all_status_async.called)


@contextmanager
def stream(**settings: Any) -> Iterator[Stream]:
    with stand_ins() as ins, patch.object(app_mod, "StreamWorker"), patch.object(app_mod, "HeadTracker") as cls:
        s = Stream(ins, **settings)
        cls.side_effect = lambda *args: setattr(s.tracker, "args", args) or s.tracker
        s.tracker_cls = cls  # type: ignore[attr-defined]
        yield s
        s._over.set()
        wait(lambda: s.app._fsm.is_idle)


# ------------------------------------------------------------------ with the stream

def test_the_tracker_starts_with_the_stream() -> None:
    with stream() as s:
        s.begin()
        assert s.calls == ["track", "picture"]
        s.dev.start_head_reader.assert_not_called()  # that takes seconds, so it is left to the tracker's thread
        assert s.tracker.args[0].head_tracking
        assert s.tracker.args[1]() == "ok"
        s.dev.setup_usb_forward.assert_not_called()  # the USB network needs none
        s.tracker.args[3]("on", 100)
        assert s.app._head_news == ("on", 100)
        s.end()
        assert s.app._head_news == ("", 0)


@pytest.mark.parametrize("fails", ["create", "start", "shortcut"])
def test_the_stream_runs_when_head_tracking_fails(fails: str) -> None:
    error = RuntimeError("no more threads")
    with stream() as s:
        if fails == "create":
            s.tracker_cls.side_effect = error  # type: ignore[attr-defined]
        elif fails == "start":
            s.tracker.start.side_effect = error
        else:
            s.app._center_key.start.side_effect = error
        s.begin()
        assert s.app._fsm.state == AppState.STREAMING
        assert any("ead tracking" in line and "no more threads" in line for line in s.app.logged)
        s.end()
        assert s.app.m.stream == "" and s.calls[-1] == "dji screen"


def test_the_dji_screen_comes_back_when_head_tracking_cannot_stop() -> None:
    with stream(transport_mode="usb-adb") as s:
        s.tracker.stop.side_effect = s.dev.cancel_head_start.side_effect = RuntimeError("stuck")
        s.begin()
        s.end()
        assert s.calls[-3:] == ["shortcut back", f"forward {HEAD_USB_PORT} removed", "dji screen"]


def test_off_means_no_command_to_the_goggles() -> None:
    with stream(head_tracking=False, transport_mode="usb-adb") as s:
        s.begin()
        s.end()
        assert s.calls == ["picture", "dji screen"]
        s.tracker_cls.assert_not_called()  # type: ignore[attr-defined]
        s.app._center_key.start.assert_not_called()
        for call in (s.dev.start_head_reader, s.dev.setup_usb_forward, s.dev.head_stream_on):
            call.assert_not_called()


def test_stopping_ends_head_tracking_before_the_dji_screen() -> None:
    with stream() as s:
        s.begin()
        s.end()
        assert s.calls == ["track", "picture", "shortcut back", "tracker.stop", "cancel request", "dji screen"]


def test_plug_and_play_forwards_its_own_port_and_removes_it() -> None:
    with stream(transport_mode="usb-adb") as s:
        s.begin()
        assert s.tracker.args[1]() == "ok"
        s.dev.setup_usb_forward.assert_called_once_with(HEAD_USB_PORT, HEAD_PORT)
        s.end()
        assert s.calls[-3:] == ["cancel request", f"forward {HEAD_USB_PORT} removed", "dji screen"]


def test_a_stop_during_the_start_leaves_no_request() -> None:
    """The goggles take up to 5 s to pick the request up. A stop in that time must leave neither it nor the forward."""
    asked, taken = threading.Event(), threading.Event()
    left: set[str] = set()

    def ask() -> str:
        left.add("request")
        asked.set()
        assert taken.wait(5)  # as the shell on the goggles, which waits until the request is gone
        return "ok"

    def cancel() -> None:
        left.discard("request")

    with stream(transport_mode="usb-adb") as s, patch.object(head_tracker, "STOP_SEC", 0.05):
        s.dev.start_head_reader.side_effect = ask
        s.dev.cancel_head_start.side_effect = cancel
        s.dev.setup_usb_forward.side_effect = lambda *_p: left.add("forward") or (True, "")
        s.dev.remove_usb_forward.side_effect = lambda _p: left.discard("forward")
        s.tracker_cls.side_effect = head_tracker.HeadTracker  # type: ignore[attr-defined]
        s.begin()
        assert asked.wait(5)
        thread = s.app._head_tracker._thread
        s.end()
        assert not left
        taken.set()  # the answer comes after the stream has ended
        thread.join(5)
        assert not thread.is_alive() and not left


def test_a_stop_while_the_port_is_forwarded_takes_it_back() -> None:
    dev = MagicMock(cfg=StreamConfig(transport_mode="usb-adb"))
    stopped = []
    dev.start_head_reader.return_value = "ok"
    dev.setup_usb_forward.side_effect = lambda *_p: stopped.append(1) or (True, "")
    prepare_reader(dev, lambda: bool(stopped))
    dev.remove_usb_forward.assert_called_once_with(HEAD_USB_PORT)


def test_a_stop_while_forwarding_takes_too_long_takes_it_back() -> None:
    """adb gives no answer in time, but its server may still have made the forward."""
    dev = MagicMock(cfg=StreamConfig(transport_mode="usb-adb"))
    stopped = []

    def hangs(*_p: int) -> None:
        stopped.append(1)
        raise subprocess.TimeoutExpired("adb", 10)

    dev.start_head_reader.return_value = "ok"
    dev.setup_usb_forward.side_effect = hangs
    with pytest.raises(subprocess.TimeoutExpired):
        prepare_reader(dev, lambda: bool(stopped))
    dev.remove_usb_forward.assert_called_once_with(HEAD_USB_PORT)


@pytest.mark.parametrize("cut", ["tracker", "request", "forward"])
def test_a_second_ctrl_c_leaves_neither_request_nor_forward(cut: str) -> None:
    calls: list[str] = []

    def step(name: str) -> Any:
        def run(*_a: object) -> None:
            calls.append(name)
            if name == cut and calls.count(name) == 1:
                raise KeyboardInterrupt
        return run

    dev, tracker = MagicMock(cfg=StreamConfig(transport_mode="usb-adb")), MagicMock()
    tracker.stop.side_effect = step("tracker")
    dev.cancel_head_start.side_effect = step("request")
    dev.remove_usb_forward.side_effect = step("forward")
    head_tracker.end_tracking(tracker, dev, print)
    want = ["tracker", "request", "forward"]
    want.insert(want.index(cut), cut)  # the step that was cut off runs again
    assert calls == want


def test_the_video_port_is_left_to_the_video() -> None:
    with stream(port=HEAD_PORT, transport_mode="usb-adb") as s:
        s.tracker_cls.side_effect = head_tracker.HeadTracker  # type: ignore[attr-defined]
        s.begin()
        assert s.app._fsm.state == AppState.STREAMING
        assert any("ead tracking" in line and str(HEAD_PORT) in line for line in s.app.logged)
        s.end()
        s.dev.start_head_reader.assert_not_called()
        s.dev.remove_usb_forward.assert_not_called()  # it would be the video's


def test_a_forward_that_fails_is_a_problem_the_tracker_reports() -> None:
    dev = MagicMock(cfg=StreamConfig(transport_mode="usb-adb"))
    dev.start_head_reader.return_value = "ok"
    dev.setup_usb_forward.return_value = (False, "no devices")
    with pytest.raises(RuntimeError, match="no devices"):
        prepare_reader(dev, lambda: False)
    dev.start_head_reader.return_value = "no_reader"
    assert prepare_reader(dev, lambda: False) == "no_reader"
    assert dev.setup_usb_forward.call_count == 1


def test_forwarding_again_and_again_does_not_fill_the_log() -> None:
    """The tracker forwards its port before every attempt, once a second while the goggles don't answer."""
    log: list[str] = []
    dev = DeviceController(StreamConfig(), on_log=log.append)
    with patch.object(dev, "adb", return_value=SimpleNamespace(returncode=0, stdout="", stderr="")):
        assert dev.setup_usb_forward(HEAD_USB_PORT, HEAD_PORT)[0]
    assert log == []


# ------------------------------------------------------------------ the shortcut and the settings

def test_a_taken_shortcut_is_logged_and_the_button_works() -> None:
    with stream() as s:
        s.app._center_key.start.return_value = False
        s.begin()
        assert ("Ctrl+Alt+Home doesn't work now: another program uses it. The Center button still works."
                in s.app.logged)
        s.app._on_center_head()
        s.tracker.view.recenter.assert_called_once_with()
        s.end()
    s.app._on_center_head()  # a late press does nothing
    s.tracker.view.recenter.assert_called_once_with()


def test_a_flip_works_during_a_stream_and_is_saved() -> None:
    with stream() as s:
        s.begin()
        s.app._flip_head("roll", True)
        assert s.app.cfg.head_invert_roll
        s.tracker.view.flip.assert_called_once_with("roll", True)
        assert app_mod.save_settings.call_args.args[0].head_invert_roll  # type: ignore[attr-defined]
        s.end()
        s.app._flip_head("roll", False)  # and without one
        assert not s.app.cfg.head_invert_roll


def test_a_flip_that_cannot_be_saved_still_counts_now() -> None:
    app = headless_app(AppState.STREAMING)
    app._head_tracker = MagicMock()
    with patch.object(app_mod, "save_settings", side_effect=OSError("disk full")):
        app._flip_head("yaw", True)
    app._head_tracker.view.flip.assert_called_once_with("yaw", True)
    assert app.cfg.head_invert_yaw
    assert app.m.notices["Stream"].title == "Couldn't save this setting"


def test_other_settings_stay_locked_during_a_stream() -> None:
    app = headless_app(AppState.STREAMING)
    with patch.object(app_mod, "save_settings") as save:
        app._change_settings(head_tracking=True)
        app._change_settings(bitrate="20M")
    assert app.cfg == StreamConfig()
    save.assert_not_called()


@pytest.mark.parametrize("state", [AppState.IDLE, AppState.DEVICE_OP, AppState.STREAMING])
def test_the_address_is_saved_in_every_state(state: AppState) -> None:
    """What runs has its own copy of the settings, and the address is only read when a stream starts."""
    app = headless_app(state)
    with patch.object(app_mod, "save_settings") as save:
        app._change_opentrack("192.168.1.5:5000")
    assert (app.cfg.head_host, app.cfg.head_port) == ("192.168.1.5", 5000)
    save.assert_called_once_with(app.cfg)
    with patch.object(app_mod, "save_settings", side_effect=OSError("disk full")):
        app._change_opentrack("192.168.1.6:5000")
    assert "disk full" in app.m.notices["Stream"].text


@pytest.mark.parametrize("wrong", ["localhost:99999", "localhost:0", "localhost", "", "a b:4242", ":4242", "::1:4242",
                                   "localhost:４２"])
def test_a_wrong_address_keeps_the_old_one(wrong: str) -> None:
    app = headless_app()
    app.cfg = StreamConfig(head_tracking=True, head_host="192.168.1.5", bitrate="20M")
    before = StreamConfig(**{**app.cfg.__dict__})
    with patch.object(app_mod, "save_settings") as save:
        app._change_opentrack(wrong)
        assert app.cfg == before and app.m.notices["Stream"].title == "Couldn't save this setting"
        save.assert_not_called()
        app._change_opentrack(" localhost:5000 ")
    assert (app.cfg.head_host, app.cfg.head_port, app.cfg.bitrate) == ("localhost", 5000, "20M")


# ------------------------------------------------------------------ a stream left on

def _after_a_stream(s: Stream) -> list[tuple[int, Any]]:
    """What the app plans to do later, once the stream is over."""
    later: list[tuple[int, Any]] = []
    s.begin()
    s.app._safe_after = lambda ms, fn: later.append((ms, fn)) if ms else fn()
    s.end()
    return later


def test_a_stream_left_on_is_reported_after_a_minute() -> None:
    with stream() as s:
        [(ms, check)] = _after_a_stream(s)
        assert ms == 60_000
        s.dev.head_stream_on.assert_not_called()
        s.dev.head_stream_on.return_value = True
        s.app._page = "Logs"
        check()
        wait(lambda: "Stream" in s.app.m.notices)
        note = s.app.m.notices["Stream"]
        assert note.title == "Restart the goggles"
        assert note.text == "The head tracking stream on the goggles didn't switch off. A restart ends it."


def test_a_stream_that_went_off_is_not_reported() -> None:
    with stream() as s:
        [(_ms, check)] = _after_a_stream(s)
        s.dev.head_stream_on.return_value = False
        check()
        wait(lambda: s.dev.head_stream_on.called and not s.app._tasks._bg_running)
        assert not s.app.m.notices
        s.app._on_stream_finished("")  # the next stream had no head tracking
        assert s.dev.head_stream_on.call_count == 1


def test_the_goggles_are_not_asked_while_they_are_busy() -> None:
    with stream() as s:
        later = _after_a_stream(s)
        check = later.pop()[1]
        s.app._fsm.force(AppState.STREAMING)
        check()
        assert not later  # the end of that stream asks again, also when it runs without head tracking
        s.app._fsm.force(AppState.IDLE)
        s.app._on_stream_finished("")
        [(ms, newer)] = later
        assert ms == 60_000
        later.clear()
        check()
        s.dev.head_stream_on.assert_not_called()  # the newer one replaced it
        s.app._fsm.force(AppState.DEVICE_OP)
        newer()
        [(ms, again)] = later
        s.dev.head_stream_on.assert_not_called()
        s.app._fsm.force(AppState.IDLE)
        s.dev.head_stream_on.return_value = True
        again()
        wait(lambda: "Stream" in s.app.m.notices)


def test_no_answer_is_asked_again_when_the_goggles_answer() -> None:
    with stream() as s:
        [(_ms, check)] = _after_a_stream(s)
        s.dev.head_stream_on.return_value = None
        check()
        wait(lambda: s.dev.head_stream_on.called and not s.app._tasks._bg_running)
        assert not s.app.m.notices
        s.dev.head_stream_on.return_value = True
        s.app._show_live(Live(), True)  # every reading of the goggles ends up here
        wait(lambda: "Stream" in s.app.m.notices)
        wait(lambda: not s.app._tasks._bg_running)
        s.app._show_live(Live(), True)
        assert s.dev.head_stream_on.call_count == 2


def test_a_new_stream_gets_its_full_minute_after_no_answer() -> None:
    with stream() as s:
        later = _after_a_stream(s)
        s.dev.head_stream_on.return_value = None
        later.pop()[1]()
        wait(lambda: s.dev.head_stream_on.called and not s.app._tasks._bg_running)
        s.app._on_stream_finished("")
        s.app._show_live(Live(), True)  # right after the stream, its stop may still be under way
        assert [ms for ms, _fn in later] == [60_000]
        assert s.dev.head_stream_on.call_count == 1


# ------------------------------------------------------------------ command line

@contextmanager
def command_line(cfg: StreamConfig) -> Iterator[SimpleNamespace]:
    calls: list[str] = []
    with patch.object(cli, "load_settings", return_value=cfg), patch.object(cli, "DeviceController") as dev_cls, \
         patch.object(cli, "StreamWorker") as worker, patch.object(cli, "HeadTracker") as tracker:
        dev = dev_cls.return_value
        dev.cfg, dev.encoder = cfg, "qsv-zc"
        dev.start_receiver.return_value = (True, "")
        dev.restore_stock_ui.side_effect = lambda: calls.append("dji screen") or (True, "")
        worker.return_value.run.side_effect = lambda: calls.append("picture") or SimpleNamespace(frames=10)
        tracker.return_value.start.side_effect = lambda: calls.append("track")
        tracker.return_value.stop.side_effect = lambda: calls.append("tracker.stop")
        yield SimpleNamespace(dev=dev, tracker=tracker, worker=worker, calls=calls)


def test_cli_options_reach_the_tracker_and_are_not_saved(capsys: pytest.CaptureFixture[str]) -> None:
    from openn3display import config

    with command_line(StreamConfig(head_invert_pitch=True)) as c:
        c.worker.return_value.run.side_effect = lambda: [
            c.calls.append("picture"), [c.tracker.call_args.args[3](*state) for state in
                                        (("waiting", 0), ("on", 0), ("on", 100), ("on", 99), ("lost", 0))]
        ] and SimpleNamespace(frames=10)
        assert cli.main(["stream", "--headtrack", "--opentrack", "192.168.1.5:5000", "--invert-yaw",
                         "--no-invert-pitch", "--invert-roll"]) == 0
        used = c.tracker.call_args.args[0]
        assert (used.head_host, used.head_port) == ("192.168.1.5", 5000)
        assert (used.head_invert_yaw, used.head_invert_pitch, used.head_invert_roll) == (True, False, True)
        assert c.calls == ["track", "picture", "tracker.stop", "dji screen"]
        c.dev.cancel_head_start.assert_called_once_with()
    shown = [ln for ln in capsys.readouterr().out.splitlines() if ln.startswith("Head tracking")]
    assert shown == ["Head tracking: Waiting for the goggles", "Head tracking: On", "Head tracking: No data, trying again"]
    assert not config.settings_file_path().exists()


def test_cli_uses_the_saved_settings_and_can_switch_it_off() -> None:
    saved = StreamConfig(head_tracking=True, head_port=5001)
    with command_line(saved) as c:
        assert cli.main(["stream"]) == 0
        assert c.tracker.call_args.args[0].head_port == 5001
        c.tracker.reset_mock()
        assert cli.main(["stream", "--no-headtrack"]) == 0
        c.tracker.assert_not_called()


def test_cli_streams_when_head_tracking_fails(capsys: pytest.CaptureFixture[str]) -> None:
    with command_line(StreamConfig(head_tracking=True)) as c:
        c.tracker.side_effect = RuntimeError("no more threads")
        assert cli.main(["stream"]) == 0
        assert c.calls == ["picture", "dji screen"]
    assert "no more threads" in capsys.readouterr().out


def test_cli_brings_the_dji_screen_back_after_a_second_ctrl_c() -> None:
    with command_line(StreamConfig(head_tracking=True)) as c:
        c.worker.return_value.run.side_effect = c.dev.cancel_head_start.side_effect = KeyboardInterrupt
        assert cli.main(["stream"]) == 0
        assert c.calls == ["track", "tracker.stop", "dji screen"]


def test_cli_without_a_stream_to_the_goggles_tracks_nothing() -> None:
    with command_line(StreamConfig(head_tracking=True)) as c:
        assert cli.main(["stream", "--dry-run-enc"]) == 0
        c.tracker.assert_not_called()


def test_cli_leaves_the_video_port_to_the_video(capsys: pytest.CaptureFixture[str]) -> None:
    with command_line(StreamConfig(head_tracking=True, port=HEAD_PORT)) as c:
        c.tracker.side_effect = head_tracker.HeadTracker
        assert cli.main(["stream"]) == 0
        assert c.calls == ["picture", "dji screen"]
    assert f"Head tracking didn't start: port {HEAD_PORT}" in capsys.readouterr().out


def test_cli_help_says_what_the_flips_do(capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("COLUMNS", "200")
    with pytest.raises(SystemExit):
        cli.main(["stream", "--help"])
    shown = " ".join(capsys.readouterr().out.split())
    for words in ("left/right", "up/down", "tilt"):
        assert f"Reverse {words} for head tracking (default: saved setting)" in shown


def test_cli_refuses_a_wrong_address(capsys: pytest.CaptureFixture[str]) -> None:
    with command_line(StreamConfig()) as c:
        with pytest.raises(SystemExit) as stop:
            cli.main(["stream", "--opentrack", "localhost:99999"])
        assert stop.value.code == 2 and "localhost:99999" in capsys.readouterr().err
        c.dev.start_receiver.assert_not_called()


# ------------------------------------------------------------------ the real window

def _visible(widget: Any) -> bool:
    return bool(widget.winfo_ismapped())


def _stream_page(window: Any, **state: Any) -> Any:  # noqa: F811
    from test_flow import goggles

    window._set(**{"goggles": goggles(), "fast_ready": True, **state})
    window._select_page("Stream")
    window.update()
    return window._stream


def test_the_page_shows_more_with_the_switch_on(window: Any) -> None:  # noqa: F811
    page = _stream_page(window)
    assert not _visible(page.head_flips) and not _visible(page.opentrack)
    page.head._command(True)
    window.update()
    assert window.cfg.head_tracking and page.head.on
    assert _visible(page.head_flips) and _visible(page.opentrack)
    page.head_flips.chips["pitch"].invoke()
    window.update()
    assert window.cfg.head_invert_pitch
    assert [page.head_flips.chips[a].kind for a in ("yaw", "pitch", "roll")] == ["chip", "chip_on", "chip"]
    page.head_flips.chips["pitch"].invoke()
    window.update()
    assert not window.cfg.head_invert_pitch


@pytest.mark.parametrize("window", [100, 150, 200], indirect=True)
def test_the_whole_address_row_shows_when_drawing_took_long(window: Any) -> None:  # noqa: F811
    """The page grows, and its height used to be measured only once, sometimes before Tk had worked it out."""
    page = _stream_page(window)
    body, entry, draw = page.home.body, page.opentrack.entry, page._show_head
    page._show_head = lambda *a: (draw(*a), time.sleep(0.06))
    page.head._command(True)
    end = time.monotonic() + 1
    while time.monotonic() < end:
        window.update()
        time.sleep(0.01)
    assert _visible(entry) and body.winfo_height() >= body.winfo_reqheight()


def test_the_address_is_saved_on_enter_and_when_the_field_is_left(window: Any) -> None:  # noqa: F811
    page = _stream_page(window)
    page.head._command(True)
    window.update()
    entry = page.opentrack.entry
    assert entry.get() == "127.0.0.1:4242"

    def type_in(text: str) -> None:
        entry.focus_force()
        entry.delete(0, "end")
        entry.insert(0, text)
        window._render_now()  # something else changes meanwhile
        assert entry.get() == text

    type_in("192.168.1.5:5000")
    entry.event_generate("<Return>")
    window.update()
    assert (window.cfg.head_host, window.cfg.head_port) == ("192.168.1.5", 5000)
    type_in("localhost:99999")
    page.head.focus_set()
    window.update()
    assert "Stream" in window.m.notices and window.cfg.head_port == 5000
    assert entry.get() == "192.168.1.5:5000"
    type_in("localhost:5001")
    page.title.event_generate("<Button-1>")
    page.title.event_generate("<ButtonRelease-1>")  # Tk moves the focus only when told to
    window.update()
    assert (window.cfg.head_host, window.cfg.head_port) == ("localhost", 5001)


def _type_address(window: Any, page: Any, text: str) -> Any:  # noqa: F811
    """Switch head tracking on and type into the address field, without leaving it."""
    page.head._command(True)
    entry = page.opentrack.entry
    start = time.monotonic()
    # Until the page has its final size.
    while time.monotonic() < start + 0.5 or not _visible(entry) and time.monotonic() < start + 5:
        window.update()
        time.sleep(0.01)
    assert _visible(entry)
    entry.focus_force()
    window.update()
    entry.delete(0, "end")
    entry.insert(0, text)
    return entry


@pytest.mark.parametrize("button", ["Stop Analog", "Set up"])
def test_an_address_still_being_typed_outlives_work_on_the_goggles(window: Any, button: str) -> None:  # noqa: F811
    go_on = threading.Event()
    page = _stream_page(window, **({"live": Live(True, "R5", 5806)} if button == "Stop Analog" else {"fast_ready": False}))
    entry = _type_address(window, page, "192.168.1.5:5000")
    works = lambda: (go_on.wait(5), "ok")  # noqa: E731
    with patch.object(app_mod, "AnalogController") as analog, patch.object(app_mod, "DeviceController") as dev:
        analog.return_value.stop_analog.side_effect = dev.return_value.assign_windows_rndis_ip.side_effect = works
        analog.return_value.read_live.return_value = None
        target = page.start if button == "Stop Analog" else page.setup_buttons[0]
        assert target.text == button and _visible(target)
        target.event_generate("<Button-1>", x=20, y=20)
        target.event_generate("<ButtonRelease-1>", x=20, y=20)
        window.update()
        assert window._fsm.state == AppState.DEVICE_OP
        assert (window.cfg.head_host, window.cfg.head_port) == ("192.168.1.5", 5000)
        assert entry.get() == "192.168.1.5:5000"
        go_on.set()
        _settle(window, lambda: window._fsm.is_idle)
    assert window.cfg.head_host == "192.168.1.5"


@pytest.mark.skipif(sys.platform != "win32", reason="takes the focus away with a Windows call")
def test_looking_something_up_in_another_window_keeps_what_was_typed(window: Any) -> None:  # noqa: F811
    entry = _type_address(window, _stream_page(window), "192.168.1.")
    ctypes.windll.user32.SetFocus(None)  # as Alt+Tab: this app has no focus at all now
    window.update()
    assert str(window.tk.call("focus")) == ""
    assert entry.get() == "192.168.1." and "Stream" not in window.m.notices
    entry.focus_force()
    window.update()
    entry.insert("end", "5:5000")
    entry.event_generate("<Return>")
    window.update()
    assert (window.cfg.head_host, window.cfg.head_port) == ("192.168.1.5", 5000)


def test_an_address_still_being_typed_counts_when_the_window_closes(window: Any) -> None:  # noqa: F811
    _type_address(window, _stream_page(window), "192.168.1.5:5000")
    app_mod.save_settings.reset_mock()  # type: ignore[attr-defined]
    with patch.object(window, "destroy"):
        window._on_close()
    [saved] = [call.args[0] for call in app_mod.save_settings.call_args_list]  # type: ignore[attr-defined]
    assert (saved.head_host, saved.head_port) == ("192.168.1.5", 5000)


def test_the_address_field_shows_that_it_has_the_focus(window: Any) -> None:  # noqa: F811
    page = _stream_page(window)
    _type_address(window, page, "127.0.0.1:4242")
    assert page.opentrack["bg"] == BLUE  # the frame; the text's own ground stays dark
    assert page.opentrack.entry["bg"] == page.opentrack.entry.master["bg"] == SOFT
    page.head.focus_set()
    window.update()
    assert page.opentrack["bg"] == SOFT


def _seen(widget: Any, x: int, y: int) -> str:
    """The colour at this place of a widget, from what lies on top. Needs no screen: another window may be in front."""
    for child in reversed(widget.winfo_children()):  # the lowest comes first
        cx, cy = x - child.winfo_x(), y - child.winfo_y()
        if 0 <= cx < child.winfo_width() and 0 <= cy < child.winfo_height():
            return _seen(child, cx, cy)
    if widget.winfo_class() == "Label":
        return "#%02x%02x%02x" % tuple(int(v) for v in widget.tk.splitlist(widget.tk.call(widget["image"], "get", x, y))[:3])
    return str(widget["bg"])


@pytest.mark.parametrize("window", [100, 150, 200], indirect=True)
def test_the_address_field_stays_round_with_and_without_the_focus(window: Any) -> None:  # noqa: F811
    page = _stream_page(window)
    _type_address(window, page, "127.0.0.1:4242")
    field, r, ring = page.opentrack, window.theme.px(12), window.theme.px(2)
    behind, w, h = field.master["bg"], field.winfo_width(), field.winfo_height()
    # Straight into the corner: the round edge crosses this line at 0.3 r.
    line = [_seen(field, i, i) for i in range(r)]
    assert line[:int(0.3 * r) - 1] == [behind] * (int(0.3 * r) - 1)
    assert BLUE in line and line[-1] == SOFT
    assert [_seen(field, w // 2, y) for y in (0, ring - 1, ring, h - ring - 1, h - ring)] == [BLUE, BLUE, SOFT, SOFT, BLUE]
    page.head.focus_set()
    window.update()
    for where, x0, y0 in (("nw", 0, 0), ("ne", w - r, 0), ("sw", 0, h - r), ("se", w - r, h - r)):
        round_one = window.theme.corner(r, SOFT, behind, where)
        assert all(_seen(field, x0 + x, y0 + y) == "#%02x%02x%02x" % round_one.get(x, y)
                   for x in range(r) for y in range(r)), where


@pytest.mark.parametrize("way", ["shortcut", "click"])
def test_an_address_still_being_typed_counts_when_the_stream_starts(window: Any, way: str) -> None:  # noqa: F811
    page = _stream_page(window)
    page.head._command(True)
    window.update()
    entry = page.opentrack.entry
    window._tasks = MagicMock()

    def start(address: str) -> None:
        window._set(stream="")
        window.update()
        entry.focus_force()
        entry.delete(0, "end")
        entry.insert(0, address)
        if way == "shortcut":
            window._on_hotkey()
        else:  # a tap on a touchpad: nothing is drawn between press and release
            page.start.event_generate("<Button-1>", x=20, y=20)
            page.start.event_generate("<ButtonRelease-1>", x=20, y=20)
        window.update()

    start("localhost:99999")
    window._tasks.submit_exclusive.assert_called_once()  # a wrong address never holds the picture up
    assert window.cfg.head_port == 4242 and window.m.stream == "checking"
    assert window.m.notices["Stream"].title == "Couldn't save this setting" and _visible(page.notice)
    start("localhost:5002")
    assert window._tasks.submit_exclusive.call_count == 2
    assert window.cfg.head_port == 5002 and "Stream" not in window.m.notices


def test_the_live_panel_shows_head_tracking(window: Any) -> None:  # noqa: F811
    page = _stream_page(window, stream="live")
    assert page.head_state["text"] == "Off"
    assert not _visible(page.center) and not _visible(page.live_flips)
    window._head_news = ("on", 100)
    window._show_news()
    window.update()
    assert page.head_state["text"] == "On, 100 a second"
    assert _visible(page.center) and _visible(page.live_flips)
    window._head_tracker = MagicMock()
    page.center.invoke()
    window._head_tracker.view.recenter.assert_called_once_with()
    page.live_flips.chips["yaw"].invoke()
    window._head_tracker.view.flip.assert_called_once_with("yaw", True)
    window._head_news = ("no_reader", 0)  # the tracker has given up
    window._show_news()
    window.update()
    assert page.head_state["text"] == "Install or update the goggles menu" and not _visible(page.center)
    window._head_news = ("no_address", 0)
    window._show_news()
    window.update()
    assert page.head_state["text"] == "Can't find OpenTrack's address" and not _visible(page.center)


def test_the_tab_key_goes_from_the_flips_to_center(window: Any) -> None:  # noqa: F811
    window._head_news = ("on", 100)
    page = _stream_page(window, stream="live", head="on", head_rate=100)
    reached = [page.live_flips.chips["yaw"]]
    while len(reached) < 4:
        reached.append(reached[-1].tk_focusNext())
    assert reached == [*page.live_flips.chips.values(), page.center]  # as they stand on the page


def test_a_new_rate_changes_its_text_and_nothing_else(window: Any) -> None:  # noqa: F811
    window._head_news = ("on", 100)
    page = _stream_page(window, stream="live", head="on", head_rate=100)
    with patch.object(window, "_render_now") as drawn:
        window._head_news = ("on", 98)
        window._show_news()
        window.update()
        assert page.head_state["text"] == "On, 98 a second" and window.m.head_rate == 98
        drawn.assert_not_called()
        window._head_news = ("lost", 0)
        window._show_news()
        window.update()
        drawn.assert_called_once_with()


def test_the_page_says_when_the_goggles_have_no_menu(window: Any) -> None:  # noqa: F811
    from test_flow import goggles

    page = _stream_page(window)
    assert page.head_note["text"] == "Sends your head movement to OpenTrack. Ctrl+Alt+Home centers the view."
    page = _stream_page(window, goggles=goggles("same", "none"))
    assert page.head_note["text"] == "Needs the goggles menu. Install or update it on the Analog page."
    assert "Analog" in window._nav  # the text names a page that is there


def test_the_shortcut_is_ctrl_alt_home(window: Any) -> None:  # noqa: F811
    assert VK_HOME == 0x24
    assert (window._center_key._key, window._center_key._modifiers) == (VK_HOME, 0x4003)
    window._head_tracker = MagicMock()
    window._center_key._hit.set()
    window._drain_queues()
    window._head_tracker.view.recenter.assert_called_once_with()
