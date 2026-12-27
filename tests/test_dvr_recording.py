# SPDX-License-Identifier: GPL-3.0-or-later
"""MP4 recording quality and smoothness (docs/ANALOG_RESEARCH.md §25).

Clips recorded on the goggles on 2026-12-14 held 54-55 of 59.94 pictures/s at 2.7 Mbit/s.
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

SDR = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _source(name: str) -> str:
    return (SDR / name).read_text(encoding="utf-8")


def _function(src: str, name: str) -> str:
    match = re.search(rf"^static [^\n;]*\b{name}\([^;{{]*\{{", src, re.M)
    assert match, name
    depth = 0
    for i in range(match.end() - 1, len(src)):
        depth += {"{": 1, "}": -1}.get(src[i], 0)
        if depth == 0:
            return src[match.start() : i + 1]
    raise AssertionError(name)


def test_native_queue_ring_and_file_thread(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path / "writer.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-cpp",
                    "-I", str(SDR.parent / "pc-display" / "include"), str(SDR / "test_n3_avc_writer.c"),
                    "-pthread", "-o", str(exe)], check=True, timeout=120)
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
    assert "all tests passed" in run.stdout


def test_bitrate_fits_a_1080p_recording() -> None:
    avc = _source("n3_avc.h")
    sd = int(re.search(r"#define AVC_BITRATE_SD (\d+)u", avc).group(1))
    assert 10_000_000 <= sd <= 16_000_000
    run = _function(avc, "avc_run")
    assert "nBitrate = 3000000" not in run
    assert run.index("AVC_BITRATE_SD") < run.index("OMX_SetParameter(")


def test_encoder_loop_never_touches_the_file() -> None:
    """A checkpoint (three fsync calls) every 3 s in the encoder loop cost pictures."""
    avc = _source("n3_avc.h")
    run, writer = _function(avc, "avc_run"), _function(avc, "avc_writer_main")
    loop = run[run.index("while (!failed && !enc.error) {") : run.index("wr.closing = 1;")]
    for call in ("avc_write(", "mp4_checkpoint(", "avc_space(", "avc_close(", "avc_start_file("):
        assert call not in loop, call
    assert "avc_write(" in writer and "mp4_checkpoint(" in writer and "avc_space(" in writer
    assert "OMX_" not in writer  # only the encoder loop talks to the encoder
    assert "wr.beat" in writer  # a hung encoder loop still lets avc.status go stale
    assert "pthread_join(wr.thread" in run


def test_pictures_are_copied_before_they_are_scaled() -> None:
    avc = _source("n3_avc.h")
    capture = _function(avc, "avc_capture_main")
    assert "avc_raw_take(" in capture and "FUTEX_WAIT" in capture and "shm_attach(" in capture
    assert "sdr_shm3_t *s" not in avc[avc.index("static void avc_render("):][:200]


def test_nothing_records_without_an_sd_card() -> None:
    """The owner's rule (2026-12-15): no SD card, no recording, in any format and from menu or PC."""
    avc, dvr = _source("n3_avc.h"), _source("n3_dvr.h")
    present = _function(avc, "sd_card_present")
    assert "SD_ROOT" in present and "st_dev !=" in present  # a bare folder is not a card
    control = _function(dvr, "record_control")
    refuse = control.index("if (!sd_card_present()) {")
    assert '"NO SD CARD - NOT RECORDING", 1, "No SD card, not recording"' in control[refuse:] and refuse < control.index("AVC_REQUEST, O_CREAT")
    assert refuse < control.index('"record-start')
    # A card pulled out while recording must not continue as AVI somewhere else.
    poll = _function(dvr, "dvr_poll")
    assert re.search(r"int again = [^;]*sd_card_present\(\)", poll)
    # Only the colour-bar bench (--avc-synth) may write to /data.
    assert "int internal = synth;" in _function(avc, "avc_run")


def test_avi_recorder_has_no_internal_folder() -> None:
    daemon = _source("s2_sdr_daemon_n3.c")
    clip = _function(daemon, "dvr_open_clip")
    assert "dvr_sd_mounted()" in clip
    for path in ("/sdcard/", "emulated", "ODJI_DIR"):
        assert path not in clip, path
    # A new card has no DCIM folder yet.
    assert clip.index('sys_mkdir("/mnt/media_rw/sdcard0/DCIM", ') < clip.index("sys_mkdir(root, ")


def test_format_label_names_one_format() -> None:
    control = _function(_source("n3_dvr.h"), "record_control")
    assert "if (mode != 1) {" in control
    assert '"MP4 CLEAN / AVI"' not in _source("n3_analog_disp.c")


HALF = r"""
#include <stdio.h>
#include <stdlib.h>
#include "n3_scale_yuv.h"
static uint8_t frame[480 * 1280], half[240 * 1280], a[1920 * 1620], b[1920 * 1620];
int main(void)
{
    static cubic_geometry g[2];
    static cubic_rows c[2];
    for (int y = 0; y < 480; y++) for (int x = 0; x < 1280; x++) frame[y * 1280 + x] = (uint8_t)(20 + y * 210 / 480);
    for (int y = 0; y < 240; y++) memcpy(half + y * 1280, frame + 2 * y * 1280, 1280);
    for (int i = 0; i < 2; i++) { g[i].vlinear = 1; cubic_setup(&g[i], i ? 240 : 480, 1, i, 0); cubic_cache_reset(&c[i]); }
    cubic_render_rows(&g[0], &c[0], frame, 1280, a, 1920, 0, 1080, NULL, NULL);
    cubic_render_rows(&g[1], &c[1], half, 1280, b, 1920, 0, 1080, NULL, NULL);
    for (int y = 4; y < 1076; y++) if (abs(a[y * 1920 + 900] - b[y * 1920 + 900]) > 1) { printf("luma row %d: %d %d\n", y, a[y * 1920 + 900], b[y * 1920 + 900]); return 1; }
    for (int y = 1082; y < 1618; y++) if (abs(a[y * 1920 + 900] - b[y * 1920 + 900]) > 1) { printf("chroma row %d\n", y); return 1; }
    return 0;
}
"""


def test_half_the_lines_sit_where_the_whole_frame_has_them(tmp_path: Path) -> None:
    """Behind, the recorder takes a frame's even lines as a field: the picture must not move up or down."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    (tmp_path / "half.c").write_text(HALF, encoding="utf-8")
    subprocess.run([compiler, "-O2", "-I", str(SDR), str(tmp_path / "half.c"), "-o", str(tmp_path / "half.exe")],
                   check=True, timeout=60)
    run = subprocess.run([str(tmp_path / "half.exe")], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout


def test_recorder_threads_share_the_rows_and_report() -> None:
    """The owner's clip lost 16 % of its pictures, all while whole frames (Low Latency off) were recorded."""
    avc = _source("n3_avc.h")
    render, run = _function(avc, "avc_render"), _function(avc, "avc_run")
    # no picture waits for the fixed share of the helper with the least CPU time (test_tail_workers.py: same bytes)
    assert "render_yuv_finish(r->pixels, sl.h, sl.stride, sl.fmt, wide, b->pBuffer, &ov, 0, 1, !cap.raws.whole);" in render
    assert 'cap.raws.whole = access(DVR_DIR "no_avc_light", F_OK) == 0;' in run
    assert run.index("avc_log(now, submitted);") < run.index("avc_raw_head(&cap.raws)")
    line = _function(avc, "avc_log")
    for field in ("taken=", "submitted=", "written=", "lost=", "full=", "late=", "half=", "queue=", "scale_us=", "cpu=",
                  "enc_wait_ms=", "write_max_us="):
        assert field in line, field
    # Before DJI's programs (nice 8 lost a fifth of the pictures), behind the live picture's helpers, never real time, never core 0.
    assert "SCHED_FIFO" not in avc and "if (setpriority(PRIO_PROCESS, 0, -4))\n        fprintf(" in run
    assert int(re.search(r"#define RENDER_HELPER_NICE \(?(-\d+)", _source("n3_analog_disp.c"))[1]) < -4 and "for (int i = 1; i <= 3; ++i)" in run


def test_mp4_replay_keeps_real_time_speed() -> None:
    """Issue #46: 1080p60 MP4 clips replayed at ~20 fps (1/3 speed) on one A55 core."""
    play, disp = _source("n3_play.h"), _source("n3_analog_disp.c")
    # Frame threads by name through an AVDictionary (no AVCodecContext offsets); without
    # av_dict_set the decoder still opens, single-threaded.
    opened = _function(play, "h264_start")
    assert '"av_dict_set"' in opened and '"av_dict_free"' in opened
    assert '"threads", REPLAY_DECODE_THREADS' in opened and '"thread_type", "frame"' in opened
    assert "threaded ? &opts : NULL" in opened
    assert opened.index("dict_free(&opts); /* avcodec_open2") > opened.index("int rc = start(")
    # Its threads would inherit the display thread's single core.
    assert opened.index("sched_setaffinity(0, sizeof wide") < opened.index("int rc = start(")
    assert opened.index("sched_setaffinity(0, sizeof pinned") > opened.index("int rc = start(")
    assert "CPU_SET(0," not in opened
    sym = _function(play, "av_util_sym")
    assert "RTLD_DEFAULT" in sym and '"libavutil.so"' in sym
    # Frame threads answer got == 0 at first; the end of the clip drains them.
    frame = _function(play, "replay_frame")
    assert "for (int got = 0; !got;)" in frame and "(!len && !got)" in frame
    # 1920x1080 4:2:0 straight into the NV12 surface: no 640x360 ARGB round trip for MP4.
    assert "play_to_nv12(v->data, v->stride, 1920, 1080, nv12" in frame
    assert "mjd_clamp8" not in frame and "canvas[" not in frame
    assert "vst2q_u8" in _function(play, "play_uv_row")
    # The loop draws only pictures that are on time and leaves AVI on its 640x360 path.
    loop = disp[disp.index("        if (playing) {"):disp.index("channel_follow(&ic, shm->freq_mhz")]
    pace = loop.index("replay_pace(&player, now)")
    assert pace < loop.index("replay_frame(&player, show,") < loop.index("if (!show) continue;")
    assert "if (got == 1) render_nv12(work_canvas" in loop
    assert loop.index('ui_banner(&ui, "Playing a clip') < loop.index("replay_frame(")
    assert "usleep(5000); continue;" not in loop
    assert "player.due = now_us();" in _function(_source("n3_dvr.h"), "dvr_collect")
    # Measured on every replay: a line every 2 s and one for the whole clip.
    assert loop.index("replay_log(&player, now, 0);") < loop.index("if (now < player.due)")
    end = _function(_source("n3_dvr.h"), "end_replay")
    assert end.index("replay_log(&player, now_us(), 1);") < end.index("replay_close(&player);")


def test_replay_decodes_without_deblocking_only_if_the_library_takes_it() -> None:
    play = _source("n3_play.h")
    start, opened = _function(play, "h264_start"), _function(play, "h264_open")
    assert 'cheap = cheap && threaded && dict_set(&opts, "skip_loop_filter", "all", 0) >= 0;' in start
    # Refused: a new decoder without the option.
    assert opened.index("h264_start(1)") < opened.index("av.free_ctx(&av.ctx);") < opened.index("return h264_start(0);")


def test_hardware_replay_is_normal_and_in_a_process_of_its_own() -> None:
    vdec, play, dvr, disp = (_source(n) for n in ("n3_vdec.h", "n3_play.h", "n3_dvr.h", "n3_analog_disp.c"))
    assert '#define NO_HW_REPLAY_PATH "/data/local/tmp/odji/no_hw_replay"' in vdec
    # A menu session has about 100 MB available. This decoder takes 6 of them, the software one 28 (goggles, 2026-12-26).
    # A limit of 128 MB once kept it from ever starting there.
    assert "vdec_die(\"memory\"" not in vdec
    main = disp[disp.index("int main(int argc"):]
    assert main.count("vdec.wanted = access(NO_HW_REPLAY_PATH, F_OK) != 0;") == 1 and "HW_REPLAY_PATH" not in play + dvr
    # Nothing starts with that file, and the clip's file is opened before.
    opened = play[play.index("/* After replay_open, on the clip service"):]
    assert opened.index("!vdec.wanted || r->fps") < opened.index("vdec_start()")
    service = _function(dvr, "svc_open")
    assert service.index("replay_open(&player, f)") < service.index("replay_hw_open(&player);")
    # The process branches off before the renderer opens anything of DJI's.
    assert main.index("vdec_main(atoi(argv[2]))") < main.index('dlopen("libduml_hal.so"') and main.index("vdec_check(argv[2])") < main.index("hal_init(devs)")
    # The renderer's own devices are the same, and it exports nothing: its recorder uses the same decoder library.
    assert 'devs[0] = (duss_hal_dev_desc_t){ "/dev/ion0"' in disp and 'devs[1] = (duss_hal_dev_desc_t){ "/dev/dji_display"' in disp
    assert "static duss_hal_dev_desc_t devs[3];" in disp and "vcodec" not in disp
    assert "export-dynamic" not in _source("build_userspace.ps1")
    # A picture that is not ready yet: the surface is kept, nothing is pushed, the keys are looked at again.
    loop = disp[disp.index("        if (playing) {"):disp.index("channel_follow(&ic, shm->freq_mhz")]
    assert loop.index("if (!got)") < loop.index("if (got == REPLAY_NOT_YET) { usleep(1000); continue; }") < loop.index("disp_push(")
    # The log says which decoder it was.
    assert "decoder=%s" in _function(play, "replay_log") and "hw_error=" in _function(play, "replay_log")
