# SPDX-License-Identifier: GPL-3.0-or-later
"""DJI's player service can freeze when dji_glasses, its only client, is stopped.

Goggles, 2026-12-27: 1 of 15 stops left dji_media_player waiting for its own lock. DJI's album then
listed the clips but played none until a restart (docs/ANALOG_RESEARCH.md section 54). The scripts
restart the service while the UI is down, before every UI start of theirs.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from test_issue25_recovery_guards import _func, _read, _run_sh

SCRIPTS = ("n3_analog_launcher.sh", "n3_menu_supervisor.sh")


def _refresh(tmp: Path, script: str, *, state: str = "running", ui: bool = False, renderer: bool = False,
             stops: bool = True, device: str = "e3t_zv300") -> list[str]:
    func = _func(_read(script), "media_player_refresh").replace("/proc/net/unix", "./unix")
    (tmp / "unix").write_text("@/duss/mb/0x1c00\n" if ui else "")
    (tmp / "state").write_text(state)
    if renderer:
        (tmp / "disp.pid").write_text("123\n")
    res = _run_sh(f"""set -u
RUN_DIR=.
log() {{ :; }}
sleep() {{ :; }}
getprop() {{
    case "$1" in
        ro.product.device) echo {device} ;;
        init.svc.dji_media_player) cat ./state ;;
    esac
}}
setprop() {{
    echo "$1=$2" >> ./props
    case "$1=$2" in
        dji.media_player=0) {"printf stopped > ./state" if stops else ":"} ;;
        dji.media_player=1) printf running > ./state ;;
    esac
}}
""" + func + "media_player_refresh\necho RC=$?\n", tmp)
    assert res.returncode == 0, res.stderr.decode()
    assert "RC=0" in res.stdout.decode()
    props = tmp / "props"
    return props.read_text().split() if props.exists() else []


@pytest.mark.parametrize("script", SCRIPTS)
def test_player_is_restarted_while_the_ui_is_down(tmp_path: Path, script: str) -> None:
    assert _refresh(tmp_path, script) == ["dji.media_player=0", "dji.media_player=1"]
    assert (tmp_path / "state").read_text() == "running"


@pytest.mark.parametrize("script", SCRIPTS)
def test_player_that_does_not_stop_in_time_is_still_switched_on(tmp_path: Path, script: str) -> None:
    assert _refresh(tmp_path, script, stops=False)[-1] == "dji.media_player=1"


@pytest.mark.parametrize("script", SCRIPTS)
@pytest.mark.parametrize("case", [{"ui": True}, {"renderer": True}, {"state": "stopped"}, {"device": "other"}])
def test_player_is_left_alone(tmp_path: Path, script: str, case: dict) -> None:
    # UI up, Analog picture running, service off already, or another model.
    assert _refresh(tmp_path, script, **case) == []


def test_every_ui_start_of_ours_comes_after_the_refresh() -> None:
    launch = _func(_read("n3_menu_supervisor.sh"), "launch_glasses_with_menu")
    # One refresh for the stock UI, one between our own stop and the menu UI.
    assert launch.count("media_player_refresh") == 2
    assert launch.index("media_player_refresh") < launch.index("setprop dji.glasses_service 1")
    assert (launch.index("stop_glasses_clean") < launch.rindex("media_player_refresh")
            < launch.index("LD_PRELOAD="))
    src = _read("n3_analog_launcher.sh")
    up = _func(src, "glasses_up_menu")
    assert up.index("media_player_refresh") < up.index("LD_PRELOAD=")
    restore = _func(src, "restore_glasses_ui")
    assert restore.index("media_player_refresh") < restore.index("setprop dji.glasses_service 1")
