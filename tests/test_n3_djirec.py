# SPDX-License-Identifier: GPL-3.0-or-later
"""Recording with DJI's own recorder: its client (n3_djirec.h) against a model of the service, on this host. No hardware.

What n3_dvr.h does with the client's exit codes is in device/analog-sdr/test_n3_dvr.c (test_wave3_dvr.py)."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SDR = ROOT / "device" / "analog-sdr"

SCENARIOS = (
    "test_record_and_stop",
    "test_connects_late",
    "test_never_connects",
    "test_not_available",
    "test_blocked_start",
    "test_start_answers",
    "test_never_records",
    "test_same_name_again",
    "test_no_room_for_the_marker",
    "test_orphan_at_start",
    "test_marker_kept_by_another",
    "test_foreign_stop_once",
    "test_foreign_stop_four_times",
    "test_split_by_dji",
    "test_slow_stop",
    "test_service_lost",
    "test_parent_gone_and_sigterm",
    "test_stop_while_it_starts",
    "test_orphan_stop_run",
    "test_nothing_is_written",
    "test_length_or_bytes_are_enough",
    "test_clip_stops_growing",
    "test_only_the_newest_file_is_empty",
    "test_left_over_clip_that_is_none",
    "test_errors_reach_the_log",
    "test_ten_seconds_without_a_byte",
    "test_bytes_that_were_seen_do_not_end_it",
    "test_no_bytes_and_no_takeover",
    "test_left_over_clip_is_not_this_one",
    "test_two_splits_while_the_first_file_is_open",
    "test_only_a_whole_clip_is_saved",
    "test_a_restart_without_a_clip_is_not_saved_by_the_first",
    "test_an_untouched_older_clip_is_not_the_recording",
    "test_an_old_name_with_a_new_clip_is_saved",
    "test_one_bad_look_does_not_condemn_a_split_file",
    "test_an_old_clip_the_card_does_not_answer_about",
    "test_an_unknown_name_is_saved_once_it_is_written_to",
    "test_a_clip_that_cannot_be_asked_for_is_not_saved",
    "test_an_older_clip_behind_the_placeholder",
    "test_a_real_recording_without_a_look_at_the_folders",
    "test_a_short_clip_is_new_by_its_name",
    "test_a_deleted_name_is_free",
    "test_a_full_or_slow_card",
    "test_what_the_card_calls_its_files",
    "test_whose_clip_is_it",
    "test_a_stop_while_the_card_is_looked_through",
    "test_an_untouched_older_clip_survives_a_lost_worker",
    "test_a_new_clip_is_repaired_after_a_lost_worker",
    "test_the_marker_names_no_clip_until_it_is_ours",
    "test_recovery_requires_the_original_file",
)


def _source(name: str) -> str:
    return (SDR / name).read_text(encoding="utf-8")


def _function(src: str, name: str) -> str:
    start = re.search(rf"^static [\w ]+\**{name}\([^;{{]*\)\s*\{{", src, re.M)
    assert start, name
    return src[start.start() : src.index("\n}", start.start())]


def test_recorder_client_runs_on_host(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path / "test_n3_djirec.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()  # ASan/UBSan in CI
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                    "-Wno-cpp", *extra, "-I", str(SDR), "-I", str(SDR / "test_shim"),
                    "-I", str(ROOT / "device" / "pc-display" / "include"),
                    str(ROOT / "tests" / "test_n3_djirec.c"), "-o", str(exe)], check=True, timeout=120)
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert re.findall(r"^PASS (\w+)$", run.stdout, re.M) == list(SCENARIOS)


def test_djis_settings_and_its_menu_are_never_touched() -> None:
    """set_param can abort DJI's service or change the speed of the next O4 clip. create takes the place of DJI's
    menu in the recorder's list of clients, so the menu would no longer hear from the recorder."""
    for path in SDR.rglob("*.[ch]"):
        text = path.read_text(encoding="utf-8", errors="replace")
        assert "media_recorder_set_param" not in text and "media_recorder_create" not in text, path.name


def test_client_includes_no_analg3n_code() -> None:
    for name in ("n3_djirec.h", "n3_mov_fix.h"):
        source = _source(name)
        assert source.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")
        assert set(re.findall(r'#\s*include\s*"([^"]+)"', source)) <= {"n3_mov_fix.h"}


def test_only_the_calling_thread_calls_dji() -> None:
    """A blocked call must not stop avc.status, and a slow callback would stop DJI's recorder."""
    client = _source("n3_djirec.h")
    for name in ("dr_watch", "djirec_run", "dr_status_write"):
        assert not re.search(r"dr_api\.|dr_get\(|dr_end\(|dr_fix\(|dr_connect\(", _function(client, name)), name
    for name in ("dr_on_time", "dr_on_status", "dr_on_error", "dr_on_died"):
        assert not re.search(r"\bdr_\w+\(|printf|lock|open", _function(client, name).split("{", 1)[1]), name


def test_renderer_runs_the_client_and_leaves_without_cleanup() -> None:
    disp = _source("n3_analog_disp.c")
    main = disp[disp.index("int main(") :]
    # DJI's library has threads of its own: a normal exit could crash or hang in its destructors.
    assert re.search(r'argc == 2 && !strcmp\(argv\[1\], "--djirec"\)\)\s*_exit\(djirec_run\(\)\);', main)
    assert re.search(r'argc == 2 && !strcmp\(argv\[1\], "--djirec-stop"\)\)\s*_exit\(djirec_stop_run\(\)\);', main)
    leave = main[main.index("collect its pid") :]
    assert "i<300 && (i<150 || access(DJIREC_ACTIVE, F_OK)==0)" in leave  # 3 s, or 6 s while DJI closes a file


def test_video0_is_asked_for_again_only_after_a_refusal() -> None:
    """dji_media_server holds VIDEO0 for 0.2-0.4 s after each of its starts."""
    disp = _source("n3_analog_disp.c")
    start = disp.index("rc = disp_acquire(")
    block = disp[start : disp.index("duss_disp_blend_t bl;", start)]
    assert block.count("disp_acquire(") == 2
    assert "rc != 0 && i < 15 && !g_stop" in block and "usleep(200000);" in block and "plane = PLANE_VIDEO0;" in block
    assert "if (rc != 0 || plane != PLANE_VIDEO0)" in block  # another plane is no reason to try again


def test_texts_fit_and_the_worker_is_short_of_them() -> None:
    dvr = _source("n3_dvr.h")
    for text in ("Starting the recorder", "Using our own recorder",
                 "Recording stopped, restarting", "Closing the recording", "Recording failed, restart the goggles",
                 "Recording stopped: no card"):
        assert f'"{text}"' in dvr and len(text) <= 40, text
    causes = re.findall(r'"error:([a-z ]+)"', _source("n3_djirec.h"))
    assert {"no card", "storage full", "stopped", "recorder lost"} <= set(causes)
    assert all(len(f"Recording stopped: {cause}") <= 40 for cause in causes)
