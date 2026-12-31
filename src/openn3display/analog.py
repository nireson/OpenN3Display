# SPDX-License-Identifier: GPL-3.0-or-later
"""Native 5.8 GHz Sparrow2 Analog FPV controller for DJI Goggles N3 (01.00.0900).

100% zero-/vendor-write architecture:
- Stages verified prebuilt binaries into /data/dji/analog/ (survives reboots)
- Runs volatile RAM-only Sparrow2 AP hook + 2-word N3 L1C2 Mute-Lock (s2_rf_switch.sh)
- Decodes NTSC/PAL video in four strips per field (s2_sdr_daemon)
- Renders full-screen 1080p NV12 directly on /dev/dji_display (n3_analog_disp)
  with 5D joystick channel/band tuning and Back-hold Digital O4 restore.
"""

from __future__ import annotations

import hashlib
import re
import subprocess
import time
import uuid
from pathlib import Path
from typing import Callable

from . import bundle as _bundle, package_check
from .bundle import ANALOG_FILES, DEVICE_ANALOG_HOME, SUMS_NAME, Installed
from .compat import check_device_compatibility
from .config import StreamConfig
from .device import DEVICE_MENU_SUPERVISOR, DEVICE_SCRATCH, PERSIST_RECORD, PERSIST_UNKNOWN, DeviceController
from .paths import bundled_analog_dir

FPV_BANDS: dict[str, list[int]] = {
    "R": [5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917],
    "F": [5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880],
    "E": [5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945],
    "B": [5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866],
    "A": [5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725],
}

# Bundle stamp (audit P2-3): identifies the set of binaries the native menu
# copies to /vendor. build_userspace.ps1 writes it next to the binaries; the
# launcher compares the /vendor copy with the /data one before every session.
STAMP_NAME = "analog.stamp"
VENDOR_STAMP_NAME = "odji_analog.stamp"
STAMP_FORMAT = 1

DEVICE_LAUNCHER = f"{DEVICE_ANALOG_HOME}/n3_analog_launcher.sh"
START_LOG = "/data/local/tmp/odji/analog_start.log"
DEVICE_MENU_SO = "/vendor/mod_n3_menu.so"
DVR_FOLDER = "/data/local/tmp/odji/dvr"  # recordings of older versions and of our bench tests
DVR_ROOTS = (
    "/mnt/media_rw/sdcard0/DCIM/100MEDIA",
    "/mnt/media_rw/sdcard0/DCIM/OpenN3Display",
    "/sdcard/DCIM/OpenN3Display",
    "/mnt/media_rw/emulated/DCIM/OpenN3Display",
    DVR_FOLDER,
    "/mnt/media_rw/sdcard0/DCIM/AnalG3N",
    "/sdcard/DCIM/AnalG3N",
)


# The recorder's avc.status between two marks, so nothing around it can be taken for a line of it. As hex digits: the
# answer of adb is read as text, and there a \r or \r\n becomes a \n, so a damaged status would look whole. Not more than
# the 512 bytes that n3_dvr.h has room for.
def _show_avc_status(path: str = "/data/local/tmp/odji/avc.status") -> str:
    return (
        f"printf '__STATUS_HEX_BEGIN__\\n'; if [ -f {path} ]; then "
        f"dd if={path} bs=512 count=1 2>/dev/null | od -v -An -tx1 2>/dev/null; fi; "
        "printf '__STATUS_HEX_END__\\n'"
    )
_SHOW_AVC_STATUS = _show_avc_status()
_AVC_KEYS = ("recording", "dvr_frames", "dvr_file", "segment", "state")
_AVC_STATUS_MAX = 511  # avc_status_read() takes a file of this size for a cut one


def _split_status(out: str) -> tuple[str, bytes | str | None]:
    """What a command said around avc.status, and avc.status exactly as it is. None: there are no marks.

    Empty if the answer broke off or is damaged: that is no status. The marks without HEX have the text itself between
    them; the goggles are not asked for that any more, only tests use it.
    """
    before, begin, rest = out.partition("__STATUS_HEX_BEGIN__\n")
    if begin:
        digits, end, after = rest.partition("__STATUS_HEX_END__")
        try:
            return before + after, bytes.fromhex(digits) if end else b""
        except ValueError:
            return before + after, b""
    before, begin, rest = out.partition("__STATUS_BEGIN__\n")
    if not begin:
        return out, None
    text, end, after = rest.rpartition("__STATUS_END__")
    return before + after, text if end else ""


def _parse_avc_status(status: bytes | str) -> dict[str, str] | None:
    """The lines of avc.status, or None if it is not exactly what the recorder writes.

    The same rules as avc_status_read() in n3_dvr.h, so the PC and the goggles never disagree about a recording:
    the texts in test_n3_dvr.c go through both.
    """
    raw = status.encode("utf-8", "surrogatepass") if isinstance(status, str) else status
    if not raw.endswith(b"\n") or len(raw) >= _AVC_STATUS_MAX:
        return None
    if any((byte < 0x20 and byte != 0x0A) or byte == 0x7F for byte in raw):  # also NUL and CR
        return None
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        return None
    found: dict[str, str] = {}
    for line in text[:-1].split("\n"):
        key, equals, value = line.partition("=")
        if not equals or key not in _AVC_KEYS or key in found:
            return None
        found[key] = value
    if found.get("recording") not in ("0", "1") or not found.get("state"):
        return None
    if any(not re.fullmatch(r"[0-9]+", found.get(key, "0")) for key in ("dvr_frames", "segment")):
        return None
    return found


def _clip_name(path: str) -> str:
    """The clip's name in the dvr_file of a parsed avc.status, "" if there is none.

    Match avc_clip_notice() in n3_dvr.h while preserving the full filename for the PC.
    """
    base = path.rpartition("/")[2]
    return base if base not in (".", "..") and base.strip() else ""


MENU_BINARIES = {
    "die_probe": "odji_die_probe",
    "s2_usb3_ctl": "odji_s2_usb3_ctl",
    "s2_sdr_daemon": "odji_s2_sdr_daemon",
    "n3_analog_disp": "odji_n3_analog_disp",
    "n3_lk_load": "odji_n3_lk_load",
    "n3_head_rx": "odji_n3_head_rx",
    "mod_n3_menu.so": "mod_n3_menu.so",
}
# Everything the /vendor transaction stages, verifies, renames and removes.
MENU_FILES = {**MENU_BINARIES, STAMP_NAME: VENDOR_STAMP_NAME}


def analog_stamp_text(bundle_dir: Path | None = None) -> str:
    """Return the stamp for the bundle's /vendor binaries.

    Format (ASCII, LF): ``format=1``, ``set=<sha256 of the per-file lines>``,
    then ``<name>=<sha256>`` for each binary in sorted order. build_userspace.ps1
    produces the same bytes.
    """
    d = bundle_dir or bundled_analog_dir()
    body = "".join(
        f"{name}={hashlib.sha256((d / name).read_bytes()).hexdigest()}\n" for name in sorted(MENU_BINARIES)
    )
    digest = hashlib.sha256(body.encode("ascii")).hexdigest()
    return f"format={STAMP_FORMAT}\nset={digest}\n{body}"


MENU_COMMIT_SCRIPT = "/data/dji/.n3_menu_commit.sh"
# Written by the host only after the new /vendor state passed its SHA-256 and UI
# checks. Leftover backups with this marker are finished; without it, rolled back.
MENU_VERIFIED_MARK = "/data/dji/.n3_menu_verified"
VENDOR_GUARD_SCRIPT = "/data/dji/.n3_vendor_guard.sh"
VENDOR_TXN_LOCK = "/data/local/tmp/odji/vendor_txn"
VENDOR_RW_MAX_SEC = 180

# What Uninstall Everything looks for in /data and removes: one list for both, so that nothing is removed
# without being looked for. DEVICE_SCRATCH is handled apart, because recordings in DVR_FOLDER stay.
BUNDLE_LEFTOVERS = (
    f"{DEVICE_ANALOG_HOME} {_bundle.PREV_DIR} {_bundle.STAGE_DIR} {_bundle.BOOT_HOOK} /data/dji/glasses_menu.log "
    "/data/dji/.n3_menu_stage /data/dji/.n3_menu_commit.sh "
    f"{MENU_VERIFIED_MARK} {VENDOR_GUARD_SCRIPT} {PERSIST_RECORD}"
)
SCRATCH_LEFTOVERS = (
    "/data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl /data/local/tmp/run_pcd_exp.sh "
    "/data/local/tmp/pc-display* /data/local/tmp/ui.out /data/local/tmp/v0.log "
    "/data/local/tmp/sdr-* /data/local/tmp/s2_* /data/local/tmp/n3_*"
)

# Analog/DVR must be idle before /vendor changes. Menu sessions run the flat
# /vendor/odji_* names (comm is cut to 15 chars, so `pgrep -x` misses them) and
# under dji_services, which su may not see in /proc (hidepid=2): also check the
# pid files and whether the daemon refreshed analog.status in the last 10 s.
MENU_IDLE_CHECK = (
    "cd /data/local/tmp/odji 2>/dev/null; busy=0; "
    "pgrep -f '[n]3_analog_disp|[s]2_sdr_daemon|[n]3_avc' >/dev/null && busy=1; "
    "[ -e analog-on ] && busy=1; "
    "for f in disp.pid sdr_daemon.pid; do p=$(cat $f 2>/dev/null); "
    '[ -n "$p" ] && [ -d "/proc/$p" ] && busy=1; done; '
    "if [ -f analog.status ]; then "
    "a=$(( $(date +%s) - $(stat -c %Y analog.status 2>/dev/null || echo 0) )); "
    '[ "$a" -lt 10 ] && busy=1; fi; '
    '[ "$busy" = 0 ] && echo IDLE'
)

# Does a session run right now? Menu sessions after a power-on are invisible to su
# and have other names, so their markers count too. analog.status is left out: it
# still looks fresh for 10 s after a stop.
ANALOG_LIVE_CHECK = (
    "{ pgrep -x n3_analog_disp || pgrep -f '/odji_[n]3_analog_disp' || [ -e /data/local/tmp/odji/analog-on ] || "
    "{ read -r s < /data/local/tmp/odji/menu_session && "
    '[ "${s%%:*}" = "$(cat /proc/sys/kernel/random/boot_id)" ]; }; } >/dev/null 2>&1'
)

# The goggles record to the SD card only. Without one the folder is missing, or is a plain
# folder on the parent file system (the same test as sd_card_present() in n3_avc.h).
SD_CARD_CHECK = (
    "{ sd=$(stat -c %d /mnt/media_rw/sdcard0 2>/dev/null) && [ -n \"$sd\" ] && "
    '[ "$sd" != "$(stat -c %d /mnt/media_rw 2>/dev/null)" ]; }'
)

# The lock of the /vendor window. Two apps may talk to the same goggles, so it names its owner: $T is a token
# that each opening makes up anew. Only the caller that knows it may write to /vendor (_write_vendor) or close
# the window, and nobody remounts /vendor without holding the lock. boot_id and pid are where older versions look.
_VENDOR_LOCK_SH = r"""L=""" + VENDOR_TXN_LOCK + r"""
B=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
own() { o=; { read -r o < "$L/owner"; } 2>/dev/null; [ -n "$T" ] && [ "$o" = "$T" ]; }
is_ro() {
    while read -r dev at type opt rest; do
        [ "$at" = /vendor ] && case ",$opt," in *,ro,*) return 0 ;; esac
    done < /proc/mounts
    return 1
}
take() {  # 1: there is a lock already, 2: it could not be written (/data full), or another guard moved it away
    mkdir "$L" 2>/dev/null || return 1
    { echo "$B" > "$L/boot_id"; echo "$$" > "$L/pid"; echo "$T" > "$L/owner"; } 2>/dev/null
    own || return 2
}
held() {  # by a guard that still runs, or one that has not written its pid yet
    ob=$(cat "$L/boot_id" 2>/dev/null); op=$(cat "$L/pid" 2>/dev/null)
    if [ -n "$op" ] && [ "$ob" = "$B" ]; then kill -0 "$op" 2>/dev/null; return; fi
    [ -z "$ob" ] || [ "$ob" = "$B" ] || return 1
    [ $(( $(date +%s) - $(stat -c %Y "$L" 2>/dev/null || echo 0) )) -lt 30 ]
}
"""

# Device-owned /vendor rw window (runs as su; arguments: seconds, token). It takes the lock, remounts rw, and
# remounts ro when the host writes its token to "done", when the deadline passes, when the lock is lost, or on
# INT/TERM. It ignores SIGHUP so an adb kill-server, PC sleep or USB unplug cannot leave /vendor writable until
# the next reboot. The braces make the shell read all of it first: another app may replace the file meanwhile.
_VENDOR_GUARD = r"""#!/system/bin/sh
{
T=$2
""" + _VENDOR_LOCK_SH + r"""
close_ro() {
    trap '' INT TERM
    trap - EXIT
    while :; do
        # Without the lock (somebody deleted it) take it back first. If another guard has it, that one closes.
        # A folder without a pid is just being made or deleted: look again.
        own || take
        if [ $? = 1 ]; then
            p=$(cat "$L/pid" 2>/dev/null)
            if [ -z "$p" ]; then
                [ ! -d "$L" ] || ! held || { sleep 1; continue; }
            elif [ "$p" != $$ ] && kill -0 "$p" 2>/dev/null; then
                return
            fi
        fi
        is_ro && break
        mount -o remount,ro /vendor 2>/dev/null
        is_ro && break
        sleep 1  # busy: a program still runs a deleted file, or a write is not done. Never leave it writable.
    done
    [ "$(cat "$L/pid" 2>/dev/null)" != $$ ] || rm -rf "$L"
}
trap '' HUP
[ -n "$T" ] || { echo FAIL no token; exit 1; }
stale=
if [ -d "$L" ]; then
    held && { echo BUSY; exit 3; }
    stale=1
    mv "$L" "$L.$T" 2>/dev/null && rm -rf "$L.$T"
fi
take
case $? in
1) echo BUSY; exit 3 ;;
2)
    sleep 1
    p=$(cat "$L/pid" 2>/dev/null)
    if [ -d "$L" ] && { [ -z "$p" ] || [ "$p" = $$ ]; }; then rm -rf "$L"; echo FAIL no lock; exit 1; fi
    echo BUSY; exit 3 ;;
esac
# Two guards can find the same stale lock, and the slower one then moves the new lock away. Let that happen first.
[ -z "$stale" ] || sleep 1
own || { echo BUSY; exit 3; }
trap close_ro EXIT
trap 'exit 1' INT TERM
mount -o remount,rw /vendor || { echo FAIL; exit 1; }
echo "$T" > "$L/ready" || { echo FAIL; exit 1; }
i=0
while own && [ "$i" -lt "${1:-""" + str(VENDOR_RW_MAX_SEC) + r"""}" ]; do
    d=; { read -r d < "$L/done"; } 2>/dev/null
    [ "$d" != "$T" ] || break
    sleep 1; i=$((i + 1))
done
exit 0
}
"""

# The host's half: ask the own guard to close and wait for it. If it is gone or can't, remount here, but only with
# the lock. CLOSED: /vendor is ro, or writable only for the window of another caller.
_VENDOR_CLOSE = _VENDOR_LOCK_SH + r"""
own && echo "$T" > "$L/done"
i=0; while own && [ $i -lt 40 ]; do usleep 100000 2>/dev/null || sleep 1; i=$((i + 1)); done
i=0
while [ $i -lt 3 ] && ! is_ro; do
    own || take || { [ $? != 2 ] || rm -rf "$L"; break; }
    mount -o remount,ro /vendor
    is_ro || sleep 1
    i=$((i + 1))
done
# Read-only counts once the guard has gone too: it may still wait for its own "rw".
alive() { p=; { read -r p < "$L/pid"; } 2>/dev/null; [ -n "$p" ] && [ "$p" != $$ ] && kill -0 "$p" 2>/dev/null; }
i=0; while own && alive && [ $i -lt 20 ]; do usleep 100000 2>/dev/null || sleep 1; i=$((i + 1)); done
if own; then
    if is_ro && ! alive; then rm -rf "$L"; echo CLOSED; else echo OPEN; fi
elif is_ro || { [ -d "$L" ] && held; }; then echo CLOSED
else echo OPEN; fi
true"""


def _menu_transaction(remove: bool = False) -> str:
    """Stage and verify every file before renaming. Keep backups through UI validation."""
    names = " ".join(MENU_FILES.values())
    script = """#!/system/bin/sh
cd /vendor || exit 1
names='""" + names + """'
rollback() {
    trap - EXIT HUP INT TERM
    rc=0
    for name in $names; do
        if [ -f ".odji_prev_$name" ]; then
            mv -f ".odji_prev_$name" "$name" || rc=1
        elif [ -f ".odji_absent_$name" ]; then
            rm -f "$name" || rc=1
        fi
        rm -f ".odji_stage_$name" ".odji_absent_$name" || rc=1
    done
    sync
    return "$rc"
}
case "$1" in
    rollback) rollback; exit $? ;;
    finish)
        for name in $names; do
            rm -f ".odji_prev_$name" ".odji_absent_$name" ".odji_stage_$name" || exit 1
        done
        rm -f .odji_stage_menu.so .odji_stage_die_probe .odji_stage_s2_usb3_ctl .odji_stage_s2_sdr_daemon .odji_stage_n3_analog_disp || exit 1
        sync
        exit $? ;;
    apply) ;;
    *) exit 1 ;;
esac
for name in $names; do
    for f in "$name" ".odji_prev_$name" ".odji_absent_$name" ".odji_stage_$name"; do
        [ ! -L "$f" ] || exit 1
        [ ! -e "$f" ] || { [ "$f" = "$name" ] && [ -f "$f" ]; } || exit 1
    done
done
trap 'rollback; exit 1' EXIT HUP INT TERM
"""
    checks = []
    if not remove:
        for asset, name in MENU_FILES.items():
            digest = hashlib.sha256((bundled_analog_dir() / asset).read_bytes()).hexdigest()
            mode = "755" if asset in MENU_BINARIES else "644"
            script += f"cp {DEVICE_ANALOG_HOME}/{asset} .odji_stage_{name} && chmod {mode} .odji_stage_{name} || exit 1\n"
            check = f'[ "$(sha256sum {name} | cut -d " " -f1)" = {digest} ] || exit 1\n'
            checks.append(check)
            script += check.replace(f"sha256sum {name}", f"sha256sum .odji_stage_{name}")
    script += """sync || exit 1
for name in $names; do
    if [ -e "$name" ]; then
        mv "$name" ".odji_prev_$name" || exit 1
    else
        : > ".odji_absent_$name" || exit 1
    fi
"""
    if not remove:
        script += '    mv ".odji_stage_$name" "$name" || exit 1\n'
    return script + "done\n" + "".join(checks) + "sync || exit 1\ntrap - EXIT HUP INT TERM\n"


def _clip_path(path: str) -> bool:
    root, _, name = path.rpartition("/")
    return root in DVR_ROOTS and bool(re.fullmatch(r"(?:N3|DJI)_[0-9]{4}\.(?:avi|mp4|mov)", name, re.I))



def channel_freq_mhz(band: str, ch: int) -> int:
    b = band.upper().strip()
    if b not in FPV_BANDS:
        raise ValueError(f"Invalid FPV band {band!r} (expected one of {', '.join(FPV_BANDS)})")
    if not (1 <= ch <= 8):
        raise ValueError(f"Invalid FPV channel {ch} (expected 1..8)")
    return FPV_BANDS[b][ch - 1]


def verify_analog_bundle(bundle_dir: Path | None = None) -> tuple[bool, str]:
    """Verify all bundled N3 analog binaries against SHA256SUMS.txt."""
    d = bundle_dir or bundled_analog_dir()
    sums_file = d / SUMS_NAME
    if not sums_file.is_file():
        return False, f"Analog SHA256SUMS.txt missing at {sums_file}"
    expected: dict[str, str] = {}
    for line in sums_file.read_text(encoding="utf-8").splitlines():
        parts = line.strip().split()
        if len(parts) == 2:
            expected[parts[1]] = parts[0].lower()
    for name in ANALOG_FILES:
        fp = d / name
        if not fp.is_file():
            return False, f"Missing analog asset: {fp}"
        exp = expected.get(name)
        if not exp:
            return False, f"Missing SHA-256 entry for {name}"
        got = hashlib.sha256(fp.read_bytes()).hexdigest().lower()
        if got != exp:
            return False, f"SHA-256 mismatch for {name}: expected {exp[:12]}, got {got[:12]}"
    if (d / STAMP_NAME).read_bytes() != analog_stamp_text(d).encode("ascii"):
        return False, f"{STAMP_NAME} does not describe the bundled binaries; rerun build_userspace.ps1"
    return True, f"All {len(ANALOG_FILES)} N3 analog assets verified"


class AnalogController:
    def __init__(self, cfg: StreamConfig, on_log: Callable[[str], None] | None = None) -> None:
        self.cfg = cfg
        self.dev = DeviceController(cfg, on_log=on_log)
        self.on_log = on_log or (lambda _m: None)
        self._vendor_token = ""  # of the /vendor window this app opened last

    def _has_adb(self) -> bool:
        try:
            r = self.dev.adb("get-state", timeout=4.0)
            if r.returncode == 0 and "device" in r.stdout:
                return True
            from . import device as _devmod

            if (time.monotonic() - _devmod._LAST_ADB_RESTART_AT) < 5.0:
                return self.dev.wait_for_adb_ready(timeout=3.0)
            return False
        except Exception:
            return False

    def _ensure_adb(self) -> tuple[bool, str]:
        if self._has_adb():
            return True, "ADB connected"
        if self.cfg.auto_enable_adb:
            return self.dev.enable_adb_session()
        return False, "ADB not connected. Enable ADB or install Persistent Root first."

    def install_bundle(self, *, enable_boot_sync: bool = True) -> tuple[bool, str]:
        """Stage SHA-256-verified N3 analog bundle into /data/dji/analog (zero /vendor writes)."""
        ok, msg = verify_analog_bundle()
        if not ok:
            return False, msg
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev, allow_unknown_firmware=False)
        if not compat.ok:
            return False, compat.reason
        if not self.is_idle():
            return False, "Stop Analog and recording before changing its files."

        ok, msg = self.undo_unfinished_install()
        if not ok:
            return False, msg
        self.on_log("Copying the Analog files next to the installed ones (zero /vendor writes)...")
        for step in (_bundle.stage_bundle, _bundle.verify_stage):
            ok, msg = step(self.dev)
            if not ok:
                return False, msg
        ok, msg = self.swap_bundle(enable_boot_sync=enable_boot_sync)
        if not ok:
            return False, msg
        _bundle.finish_swap(self.dev)
        self.on_log("Analog bundle installed cleanly to /data/dji/analog/ (zero /vendor writes).")
        return True, "Analog bundle installed to /data/dji/analog/ (zero /vendor writes)."

    def swap_bundle(self, *, enable_boot_sync: bool = True) -> tuple[bool, str]:
        """Switch to the staged files. undo_bundle() goes back until finish_swap()."""
        ok, msg = _bundle.swap_bundle(self.dev)
        if not ok:
            return False, msg
        self._sync_runtime_copies()
        if enable_boot_sync:
            r = self.dev.shell(
                f"cat > {_bundle.BOOT_HOOK} << 'EOF'\n{_bundle.BOOT_HOOK_TEXT}EOF\nchmod 755 {_bundle.BOOT_HOOK}"
            )
            if r.returncode:
                _ok, why = self.undo_bundle()
                return False, f"Could not write the boot hook: {(r.stderr or r.stdout).strip()} {why}".strip()
        return True, msg

    def _sync_runtime_copies(self) -> None:
        self.dev.shell(
            f"[ -f {DEVICE_ANALOG_HOME}/s2_sdr_daemon ] || exit 0; "
            f"cp {DEVICE_ANALOG_HOME}/die_probe /data/local/tmp/die_probe; "
            f"cp {DEVICE_ANALOG_HOME}/s2_usb3_ctl /data/local/tmp/s2_usb3_ctl; "
            f"for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do "
            f"cp {DEVICE_ANALOG_HOME}/$f /data/local/tmp/odji/$f; done; "
            f"chmod 755 /data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl /data/local/tmp/odji/*; "
            # A new bundle gets a new try with n3_lk_load (s2_rf_switch.sh).
            "rm -f /data/local/tmp/odji/native_loader.failed"
        )

    def undo_bundle(self) -> tuple[bool, str]:
        """Put the previous /data files and boot hook back."""
        ok, msg = _bundle.undo_swap(self.dev)
        if ok:
            self._sync_runtime_copies()
        return ok, msg

    def inspect(self) -> Installed:
        """Compare the installed files with this app's. Raises if the goggles can't be read."""
        r = self.dev.shell(_bundle.probe_script(tuple(MENU_FILES.values()), VENDOR_STAMP_NAME), timeout=20.0)
        if r.returncode or "PROBED=1" not in (r.stdout or ""):
            raise RuntimeError(f"Could not read the installed files: {(r.stderr or r.stdout or '').strip()}")
        return _bundle.classify(r.stdout, MENU_FILES, VENDOR_STAMP_NAME)

    def undo_unfinished_install(self) -> tuple[bool, str]:
        """Undo an install that was cut off, or tidy up one that only missed its last step."""
        r = self.dev.shell(f"[ -e {_bundle.PREV_DIR} ] && echo CUT=1; true")
        if r.returncode:
            return False, f"Could not look for an unfinished install: {(r.stderr or r.stdout or '').strip()}"
        cut, phase = "CUT=1" in (r.stdout or ""), self._pending_menu_transaction()
        if phase is not None:
            # /vendor first: both halves have to end up with the same version.
            ok, msg = self.menu_preflight(check_backup=False)
            if ok:
                ok, msg = self._recover_menu_transaction()
            if not ok:
                return False, msg
        if not cut:
            return True, ""
        found = self.inspect()
        if phase != "rollback" and found.data == "same" and found.menu in ("same", "none"):
            _bundle.finish_swap(self.dev)
            return True, "Finished an earlier install."
        self.on_log("An earlier install was cut off; putting the previous files back first...")
        return self.undo_bundle()

    def _stop_glasses_clean(self) -> None:
        """Stop dji_glasses cleanly: setprop 0 FIRST, then graceful SIGTERM, escalate to SIGKILL only if needed."""
        import time

        self.dev.shell(
            "pkill -f '[n]3_menu_supervisor.sh' 2>/dev/null; "
            "rm -f /data/local/tmp/odji/menu_supervisor.pid /data/local/tmp/odji/menu_helper.pid "
            "/data/local/tmp/odji/glasses_stop /data/local/tmp/odji/glasses_start "
            "/data/local/tmp/odji/head_start; true"
        )
        self.dev.shell("setprop dji.glasses_service 0")
        for _ in range(25):
            if self.dev.shell("getprop init.svc.dji_glasses").stdout.strip() == "stopped":
                break
            time.sleep(0.2)
        # su cannot see dji_services/start_dji_system processes (hidepid=2).
        # Old helpers and supervisors also retire once their pid file is gone.
        self.dev.run_in_dji_services(
            "pkill -f '[n]3_menu_supervisor.sh' 2>/dev/null; "
            "pkill -x dji_glasses 2>/dev/null; killall dji_glasses 2>/dev/null"
        )
        for _ in range(15):
            if self.dev.shell("grep -c 0x1c00 /proc/net/unix 2>/dev/null").stdout.strip() == "0":
                return
            time.sleep(0.2)
        self.dev.run_in_dji_services("pkill -9 -x dji_glasses 2>/dev/null; killall -9 dji_glasses 2>/dev/null")
        time.sleep(0.5)

    def _vendor_is_ro(self) -> bool:
        out = self.dev.shell("grep ' /vendor ' /proc/mounts 2>/dev/null").stdout
        return any(" ro," in line or "(ro," in line or " ro " in line for line in out.splitlines())

    def _open_vendor_window(self) -> tuple[bool, str]:
        """Start the device-side guard that owns the /vendor rw window and wait until rw.

        False means that nothing of ours is open: a window that may have opened all the same is closed here.
        """
        ok, msg = self.dev.ensure_scratch()
        if not ok:
            return False, msg
        token = uuid.uuid4().hex[:16]
        new, log = f"{DEVICE_SCRATCH}/vendor_guard.{token}", f"{DEVICE_SCRATCH}/vendor_txn.{token}.log"
        # Renamed into place: another app may be starting its guard from this file right now.
        stage = self.dev.shell(
            f"cat > {new} << 'EOF'\n{_VENDOR_GUARD}EOF\nchmod 700 {new} && mv -f {new} {VENDOR_GUARD_SCRIPT}"
        )
        if stage.returncode:
            return False, "Failed staging the /vendor guard."
        self._vendor_token = token
        try:
            r = self.dev.shell(
                f"nohup /system/bin/sh {VENDOR_GUARD_SCRIPT} {VENDOR_RW_MAX_SEC} {token} </dev/null >{log} 2>&1 & g=$!; "
                f"end() {{ cat {log}; mv -f {log} {DEVICE_SCRATCH}/vendor_txn.log; }}; "
                "i=0; while [ $i -lt 50 ]; do "
                f"r=; {{ read -r r < {VENDOR_TXN_LOCK}/ready; }} 2>/dev/null; "
                f'[ "$r" = {token} ] && {{ end; echo VENDOR_RW_READY; exit 0; }}; '
                f"grep -q -E 'BUSY|FAIL' {log} 2>/dev/null && {{ end; exit 1; }}; "
                "usleep 100000 2>/dev/null || sleep 1; i=$((i + 1)); done; kill $g 2>/dev/null; end; echo TIMEOUT; exit 1",
                timeout=20.0,
            )
        except BaseException:
            self._close_vendor_window()
            raise
        if r.returncode == 0 and "VENDOR_RW_READY" in (r.stdout or ""):
            return True, ""
        why = (r.stdout or r.stderr or "").strip()
        if "BUSY" in why.split():
            return False, "Another /vendor transaction is still active on the goggles."
        msg = f"Failed remounting /vendor read-write ({why or 'no answer'})."
        if not self._close_vendor_window():
            msg += " Could not verify /vendor read-only."
        return False, msg

    def _write_vendor(self, command: str) -> tuple[int, str]:
        """Run ``command`` in dji_services, once, and only while our own window is open. Returns its exit code.

        The check is on the goggles, right before the write: this PC may have slept past the deadline, and the
        window that is open now may be another app's. DJI's service gives no exit code back and can run a command
        twice, so the first run claims the window with mkdir and leaves its code in the lock. One write per window.
        """
        token = self._vendor_token
        rc, err = self.dev.run_in_dji_services(
            f'cd {VENDOR_TXN_LOCK}&&read r<ready&&[ "$r" = {token} ]&&mkdir run&&{{ {command};echo $?>rc;}}'
        )
        if rc:
            return rc, err
        r = self.dev.shell(
            f"cd {VENDOR_TXN_LOCK} 2>/dev/null || exit 0; i=0; "
            "while [ ! -s rc ] && [ -d run ] && [ $i -lt 100 ]; do usleep 100000 2>/dev/null || sleep 1; i=$((i + 1)); done; "
            "cat owner rc 2>/dev/null; rm -f rc",
            timeout=30.0,
        )
        answer = (r.stdout or "").split()
        if len(answer) != 2 or answer[0] != token or not answer[1].isdigit():
            return 1, "the goggles did not confirm the change; the /vendor window may have been closed before it"
        return int(answer[1]), ""

    def _close_vendor_window(self) -> bool:
        """End our own window. True if /vendor is read-only again, or writable only for another app's window."""
        for _ in range(3):
            try:
                out = self.dev.shell(f"T={self._vendor_token}\n{_VENDOR_CLOSE}", timeout=20.0).stdout or ""
            except Exception:
                continue
            if "CLOSED" in out:
                return True
            if "OPEN" in out:
                return False
        return False

    def _vendor_lock_there(self) -> bool:
        return "LOCK" in (self.dev.shell(f"[ -d {VENDOR_TXN_LOCK} ] && echo LOCK").stdout or "")

    def _heal_vendor_window(self) -> bool:
        """True if /vendor is read-only. One that a killed guard left writable, with its lock, is closed first."""
        if self._vendor_is_ro():
            return True
        if not self._vendor_lock_there():
            return False  # somebody else's doing, not a window of the app
        return self._open_vendor_window()[0] and self._close_vendor_window() and self._vendor_is_ro()

    def _menu_phase(self, phase: str) -> tuple[bool, str]:
        if phase not in ("apply", "finish", "rollback") or not self._vendor_is_ro():
            return False, "Unsafe transaction phase or /vendor not read-only."
        if phase != "finish":
            # Both replace or delete the reader's file. A stream may have asked for its reader again since the last
            # look; now nothing is left that would answer. At "finish" the new menu runs, and its reader may stay.
            ended, why = self.dev.stop_head_reader()
            if not ended:
                return False, why
        ok = opened = False
        detail = ""
        try:
            opened, detail = self._open_vendor_window()
            if opened:
                rc, error = self._write_vendor(f"/system/bin/sh {MENU_COMMIT_SCRIPT} {phase}")
                ok = rc == 0
                if not ok:
                    detail = f"Transactional /vendor menu commit failed ({phase}, rc={rc}): {error}"
        except Exception as exc:
            detail = f"Menu {phase} interrupted: {exc}"
        finally:
            if opened and not self._close_vendor_window():
                ok = False
                detail += " Could not verify /vendor read-only."
        return ok, detail

    def _pending_menu_transaction(self) -> str | None:
        """Return "finish", "rollback" or None for leftovers of an interrupted /vendor transaction."""
        r = self.dev.shell(
            "cd /vendor || exit 1; for f in .odji_prev_* .odji_absent_* .odji_stage_*; do "
            '[ -e "$f" ] && { echo TXN_PENDING; break; }; done; '
            f"[ -e {MENU_VERIFIED_MARK} ] && echo TXN_VERIFIED; true"
        )
        if r.returncode:
            raise RuntimeError("Could not inspect /vendor for an interrupted menu transaction.")
        out = r.stdout or ""
        if "TXN_PENDING" not in out:
            if "TXN_VERIFIED" in out:
                self.dev.shell(f"rm -f {MENU_VERIFIED_MARK}")
            return None
        return "finish" if "TXN_VERIFIED" in out else "rollback"

    def _stage_commit_script(self, remove: bool) -> bool:
        stage = self.dev.shell(
            f"cat > {MENU_COMMIT_SCRIPT} << 'EOF'\n" + _menu_transaction(remove) +
            f"EOF\nchmod 700 {MENU_COMMIT_SCRIPT}"
        )
        return stage.returncode == 0

    def _recover_menu_transaction(self) -> tuple[bool, str]:
        """Finish a verified, or roll back an unverified, interrupted /vendor menu transaction.

        Without this, leftover .odji_prev_* backups make the apply precheck refuse
        every later install and removal. The commit script is regenerated: its
        finish and rollback phases do not depend on the bundle.
        """
        phase = self._pending_menu_transaction()
        if phase is None:
            return True, ""
        # Both phases delete files the reader may run from. An install gets here before _change_menu checks.
        ok, why = self.dev.stop_head_reader()
        if not ok:
            return False, why
        self.on_log(f"Found an interrupted /vendor menu transaction; running {phase}...")
        if not self._stage_commit_script(remove=True):
            return False, "Failed staging the menu recovery script."
        if phase == "rollback":
            # The old files come back under their live names; keep no UI mapped to them.
            self._stop_glasses_clean()
        ok, detail = self._menu_phase(phase)
        if ok:
            self.dev.shell(f"rm -f {MENU_VERIFIED_MARK} {MENU_COMMIT_SCRIPT}")
        if phase == "rollback":
            self.dev.restore_stock_ui()
        if not ok:
            return False, f"Interrupted menu transaction could not be {phase}ed. {detail}".strip()
        return True, f"Interrupted menu transaction {phase}ed."

    def recover_menu_transaction(self) -> tuple[bool, str]:
        ok, msg = self._ensure_adb()
        if not ok:
            return False, msg
        if not self._heal_vendor_window():
            return False, "/vendor is not mounted read-only."
        try:
            ok, msg = self._recover_menu_transaction()
        except Exception as exc:
            return False, str(exc)
        return ok, msg or "No interrupted menu transaction found."

    def menu_preflight(self, remove: bool = False, *, check_backup: bool = True) -> tuple[bool, str]:
        """Everything that must be true before a menu install or removal. Changes no file on /vendor."""
        compat = check_device_compatibility(self.dev, allow_unknown_firmware=False)
        if not compat.ok:
            return False, compat.reason
        from .mod_manager import verify_vendor_backups

        # Removal stays available without backups; it is the recovery path.
        backups_ok, backup_detail = (True, "") if remove or not check_backup else verify_vendor_backups(self.cfg.backup_dir)
        if not backups_ok:
            return False, f"Verified vendor backups are required before a /vendor write: {backup_detail}"
        st = self.dev.query_status()
        if st.battery_percent is None or st.battery_percent < 40:
            return False, "Menu changes require a verified charge of at least 40%."
        if not self._heal_vendor_window():
            return False, "/vendor is not mounted read-only."
        if not self.is_idle():
            return False, "Stop Analog and recording before changing the menu."
        return True, ""

    def is_idle(self) -> bool:
        """True when no Analog session or recording runs, wherever it was started."""
        idle = self.dev.shell(MENU_IDLE_CHECK)
        return not idle.returncode and idle.stdout.strip() == "IDLE"

    def _change_menu(self, remove: bool) -> tuple[bool, str]:
        if not remove:
            # Offline, before any /vendor step. The callers check too; this one must not depend on them.
            ok, msg = self.validate_menu_binaries()
            if not ok:
                return False, msg
        ok, msg = self.menu_preflight(remove)
        if not ok:
            return False, msg
        ok, why = self.dev.stop_head_reader()
        if not ok:
            return False, why
        try:
            recovered, recover_msg = self._recover_menu_transaction()
        except Exception as exc:
            recovered, recover_msg = False, str(exc)
        if not recovered:
            return False, recover_msg
        if not self._stage_commit_script(remove):
            return False, "Failed staging menu transaction."
        self.dev.shell(f"rm -f {MENU_VERIFIED_MARK}")
        applied = verified = success = False
        error = ""
        try:
            self._stop_glasses_clean()
            map_ok, mapped, err = self.dev.find_mapped_pids(DEVICE_MENU_SO)
            if not map_ok or mapped:
                raise RuntimeError(f"Could not confirm menu is unmapped: {mapped} {err}")
            applied, detail = self._menu_phase("apply")
            if not applied:
                # A lost transport acknowledgement can follow successful renames.
                # Leftovers are rolled back automatically by the next menu change.
                pending = self.dev.shell(
                    "for f in /vendor/.odji_prev_* /vendor/.odji_absent_*; do "
                    '[ ! -e "$f" ] || exit 1; done; echo CLEAR'
                )
                if pending.returncode or pending.stdout.strip() != "CLEAR":
                    detail += " Rollback incomplete; it will be retried before the next menu change."
                raise RuntimeError(detail)
            paths = " ".join(f"/vendor/{n}" for n in MENU_FILES.values())
            if remove:
                check = self.dev.shell(f'for f in {paths}; do [ ! -e "$f" ] || exit 1; done; echo GONE')
                if check.returncode or check.stdout.strip() != "GONE":
                    raise RuntimeError("Menu removal verification failed.")
                ok, msg = self.dev.restore_stock_ui()
                if not ok:
                    raise RuntimeError(msg)
            else:
                check = self.dev.shell(f"sha256sum {paths}")
                expected = [
                    [hashlib.sha256((bundled_analog_dir() / src).read_bytes()).hexdigest(), f"/vendor/{dst}"]
                    for src, dst in MENU_FILES.items()
                ]
                if check.returncode or [line.split() for line in check.stdout.splitlines()] != expected:
                    raise RuntimeError("Menu SHA-256 verification failed.")
                self._start_single_menu_ui()
            # From here the new state is the one to keep: a failed cleanup is
            # finished (never rolled back) by the next menu change or Recover.
            if self.dev.shell(f": > {MENU_VERIFIED_MARK}").returncode:
                raise RuntimeError("Could not record the verified menu state.")
            verified = True
            ok, detail = self._menu_phase("finish")
            if not ok:
                error = (
                    "Menu change verified and active, but backup cleanup failed; it will be "
                    f"finished automatically before the next menu change. {detail}"
                ).strip()
            else:
                self.dev.shell(f"rm -f {MENU_VERIFIED_MARK}")
                success = True
        except Exception as exc:
            error = str(exc) or "Menu change failed."
            if applied and not verified:
                self._stop_glasses_clean()
                rolled, detail = self._menu_phase("rollback")
                if not rolled:
                    error += f" Rollback incomplete; it will be retried before the next menu change. {detail}"
        finally:
            if not verified:
                self.dev.restore_stock_ui()
            self.dev.shell(f"rm -f {MENU_COMMIT_SCRIPT} /data/dji/.n3_menu_stage")
        if error or not success:
            return False, error or "Menu change failed."
        return True, "Removed Analog menu and restored stock UI." if remove else "Native Settings > Analog menu installed."

    def _menu_ui_counts(self) -> tuple[int, int, int]:
        """Return (0x1c00 sockets, 'N3 guard ready' lines, 'initialized cleanly' lines)."""
        out = self.dev.shell(
            "cd /data/local/tmp/odji && echo $(grep -c 0x1c00 /proc/net/unix) "
            "$(grep -o 'N3 guard ready' n3_menu.log 2>/dev/null | wc -l) "
            "$(grep -o 'initialized cleanly' n3_menu.log 2>/dev/null | wc -l)"
        ).stdout.split()
        try:
            sockets, guards, inits = (int(v) for v in out[:3])
        except ValueError:
            return -1, -1, -1
        return sockets, guards, inits

    def _start_single_menu_ui(self) -> None:
        """Start exactly one dji_glasses with the menu library and prove it.

        A command sent through run_in_dji_services can execute twice: on
        2026-12-13 a direct launch started two dji_glasses within 1 ms, which
        fought over GRAP0. The helper is singleton-locked on the device, and
        dji_glasses is only ever started by it under an O_EXCL launch lock.
        """
        run = "/data/local/tmp/odji"
        self.dev.shell(
            f"cd {run} && rm -f n3_menu.log menu_guard menu_trigger analog-on analog-ack "
            "glasses_start glasses_stop glasses_launch.lock menu_helper.lock"
        )
        rc, err = self.dev.run_in_dji_services(f"/system/bin/sh {DEVICE_MENU_SUPERVISOR} helper >/dev/null 2>&1 &")
        if rc:
            raise RuntimeError(err)
        for _ in range(30):
            if self.dev.shell(f"cat {run}/menu_helper.pid 2>/dev/null").stdout.strip():
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("Menu helper did not come online.")
        if self.dev.shell(f"nohup /system/bin/sh {DEVICE_MENU_SUPERVISOR} >/dev/null 2>&1 </dev/null &").returncode:
            raise RuntimeError("Menu supervisor failed to launch.")
        if self.dev.shell(f"echo 1 > {run}/glasses_start").returncode:
            raise RuntimeError("Could not request the menu UI start.")
        counts = (0, 0, 0)
        for _ in range(40):
            time.sleep(0.5)
            counts = self._menu_ui_counts()
            if counts == (1, 1, 1):
                break
        else:
            raise RuntimeError(f"Menu UI did not start exactly once (sockets, guards, inits = {counts}).")
        # A late duplicate would log a second guard line or bind a second socket.
        time.sleep(2.0)
        counts = self._menu_ui_counts()
        if counts != (1, 1, 1):
            raise RuntimeError(f"More than one menu UI instance detected (sockets, guards, inits = {counts}).")

    def install_native_menu(self) -> tuple[bool, str]:
        """Install or update the Analog files and the goggles menu together, or change neither."""
        ok, msg = self.validate_menu_binaries()
        if not ok:
            return False, msg
        ok, msg = verify_analog_bundle()
        if ok:
            ok, msg = self._ensure_adb()
        if ok:
            ok, msg = self.menu_preflight()
        if ok:
            ok, msg = self.dev.stop_head_reader()  # _change_menu asks too, but only after all the copying
        if ok:
            ok, msg = self.undo_unfinished_install()
        if ok:
            ok, msg = _bundle.stage_bundle(self.dev)
        if ok:
            ok, msg = _bundle.verify_stage(self.dev)
        return self.switch_version() if ok else (False, msg)

    def validate_menu_binaries(self) -> tuple[bool, str]:
        from .elf_validate import validate_executable, validate_library

        try:
            for asset in MENU_BINARIES:
                validator = validate_library if asset.endswith(".so") else validate_executable
                validator(bundled_analog_dir() / asset)
        except Exception as exc:
            return False, f"ELF64 validation failed before /vendor write: {exc}"
        return True, ""

    def switch_version(self) -> tuple[bool, str]:
        """Swap the staged files in and install the menu. Undo both if either fails."""
        ok, msg = self.swap_bundle()
        if not ok:
            return False, msg
        try:
            # The goggles leave this behind when they switch the Analog page off after quick restarts.
            self.dev.shell("rm -f /data/local/tmp/odji/no_menu", timeout=8.0)
            ok, msg = self._change_menu(False)
        except Exception as exc:
            ok, msg = False, str(exc) or type(exc).__name__
        if ok:
            _bundle.finish_swap(self.dev)
            return True, msg
        later = "The next install sorts this out first."
        try:
            phase = self._pending_menu_transaction()
            if phase == "rollback":
                # The new menu is still in /vendor, unproven. Keep its files in /data until both go back.
                return False, f"{msg} {later}"
            if phase == "finish" or self.inspect().menu == "same":
                # A menu that is verified and active stays, even if its cleanup must be finished later.
                _bundle.finish_swap(self.dev)
                return False, msg
            undone, why = self.undo_bundle()
        except Exception as exc:
            undone, why = False, str(exc)
        return False, msg if undone else f"{msg} {later} {why}".strip()

    def remove_native_menu(self) -> tuple[bool, str]:
        ok, msg = self._ensure_adb()
        return self._change_menu(True) if ok else (False, msg)

    def uninstall_bundle(self) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping analog & removing /data/dji/analog/...")
        stop_ok, stop_msg = self.stop_analog()
        if not stop_ok:
            return False, f"Failed stopping Analog / restoring stock UI before uninstall: {stop_msg}"
        r = self.dev.shell(
            f"rm -rf {DEVICE_ANALOG_HOME} {_bundle.PREV_DIR} {_bundle.STAGE_DIR} /data/dji/on_boot.sh "
            "/data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl "
            "/data/local/tmp/odji/s2_* /data/local/tmp/odji/n3_analog_disp "
            "/data/local/tmp/odji/analog.* /data/local/tmp/odji/sdr-shm.bin"
        )
        if r.returncode != 0:
            return False, f"Failed removing Analog bundle: {(r.stderr or r.stdout).strip()}"
        return True, "Analog bundle removed cleanly. Goggles restored to stock Digital O4."

    def uninstall_everything(self) -> tuple[bool, str]:
        """Auto-detect and cleanly remove ALL OpenN3Display files from the goggles.

        Automatically enables session-only ADB if needed, inspects /vendor, /data/dji,
        /cache/upgrade_test, and /data/local/tmp, removes every installed component in
        safe order, verifies stock UI, and instructs the user to disconnect & reboot.
        """
        if not self._has_adb():
            self.on_log("ADB not active — enabling session-only ADB to inspect and clean goggles...")
            adb_ok, adb_msg = self.dev.enable_adb_session()
            if not adb_ok:
                return False, f"Could not enable session ADB: {adb_msg}"

        self.on_log("Scanning goggles for all installed OpenN3Display components...")
        # pgrep -f also sees the shell that runs this command, so the file names below, such as
        # /vendor/odji_s2_sdr_daemon, must not be in the same command.
        running = self.dev.shell(
            "(pgrep -f '[n]3_analog_disp|[s]2_sdr_daemon|[s]2_rf_switch' >/dev/null 2>&1 "
            "|| /data/dji/analog/s2_usb3_ctl ping >/dev/null 2>&1 "
            "|| /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1) && echo RUN=1 || echo RUN=0; "
            "pgrep -f '[n]3_video0_rx' >/dev/null 2>&1 && echo V0=1 || echo V0=0; "
            "pgrep -f '[n]3_menu_supervisor.sh' >/dev/null 2>&1 && echo SUP=1 || echo SUP=0",
            timeout=12.0,
        )
        probe = running if running.returncode else self.dev.shell(
            "[ -e /vendor/mod_n3_menu.so ] && echo MENU=1 || echo MENU=0; "
            "for f in "
            + " ".join(f"/vendor/{n}" for n in MENU_FILES.values() if n != "mod_n3_menu.so")
            + ' /vendor/.odji_stage_* /vendor/.odji_prev_* /vendor/.odji_absent_*; do [ ! -e "$f" ] || echo ODJI_V=1; done; '
            "[ -e /vendor/mod_pc_display_exp.so ] && echo EXP=1 || echo EXP=0; "
            f'for f in {BUNDLE_LEFTOVERS}; do [ ! -e "$f" ] || echo BUNDLE=1; done; '
            f'for f in {SCRATCH_LEFTOVERS}; do [ ! -e "$f" ] || echo SCRATCH=1; done; '
            # The recordings alone are no leftover. An empty folder for them is.
            f"if [ -n \"$(ls -A {DVR_FOLDER} 2>/dev/null)\" ]; then echo CLIPS=1; "
            f"[ -z \"$(ls -A {DEVICE_SCRATCH} | grep -vx dvr)\" ] || echo SCRATCH=1; "
            f"else [ ! -e {DEVICE_SCRATCH} ] || echo SCRATCH=1; fi",
            timeout=12.0,
        )
        if probe.returncode != 0:
            err_scan = (probe.stderr or probe.stdout or f"exit code {probe.returncode}").strip()
            return False, f"Failed scanning goggles for installed components: {err_scan}"

        out = (running.stdout or "") + (probe.stdout or "")
        has_run = "RUN=1" in out
        has_v0 = "V0=1" in out
        has_sup = "SUP=1" in out
        has_menu = ("MENU=1" in out) or ("ODJI_V=1" in out)
        has_exp = "EXP=1" in out
        has_bundle = "BUNDLE=1" in out
        has_scratch = "SCRATCH=1" in out
        kept = f"\n\nYour recordings in {DVR_FOLDER} are still there." if "CLIPS=1" in out else ""
        has_persist, persist_detail = self.dev.check_persistent_root()
        if persist_detail.startswith(PERSIST_UNKNOWN):
            if package_check.INCOMPLETE in persist_detail:
                return False, f"Nothing was removed. {package_check.INCOMPLETE}"
            return False, (
                "Nothing was removed, because the app couldn't ask the goggles about Persistent Root. "
                f"Check the USB driver on the Device page, then try again. ({persist_detail})"
            )

        # Before anything goes: the reader's marker and the scripts that would repeat its stop are deleted below.
        reader_ended, why = self.dev.stop_head_reader()
        if not reader_ended:
            return False, f"Nothing was removed. {why}"

        # The lock is in the folder that goes at the end. A window that is open needs it, and so does one that a
        # killed guard left open.
        if self._vendor_lock_there() and not self._heal_vendor_window():
            return False, (
                "Nothing was removed. Another app is changing /vendor on the goggles right now. "
                "Try again in 3 minutes; if that doesn't help, restart the goggles."
            )

        removed: list[str] = []
        errors: list[str] = []

        if has_run:
            self.on_log("Active Analog session detected — stopping Analog & restoring Digital O4 before uninstall...")
            ok_s, msg_s = self.stop_analog()
            still_active = self.dev.shell(
                "(pgrep -f '[n]3_analog_disp|[s]2_sdr_daemon' >/dev/null 2>&1 "
                "|| /data/dji/analog/s2_usb3_ctl ping >/dev/null 2>&1 "
                "|| /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1) && echo ACTIVE || echo STOPPED",
                timeout=8.0,
            )
            if not ok_s or "ACTIVE" in (still_active.stdout or ""):
                return (
                    False,
                    "Safety abort: could not cleanly stop active Analog session before removing files "
                    f"({msg_s}). Please click 'Stop & Restore O4' first, confirm stock Digital O4 is back, and retry.",
                )
            removed.append("Active Analog session stopped & Digital O4 restored")

        if has_v0:
            self.on_log("Active PC VIDEO0 receiver detected — stopping before uninstall...")
            self.dev.shell("pkill -f '[n]3_video0_rx' 2>/dev/null || true", timeout=8.0)
            ok_v0, msg_v0 = self.dev.restore_stock_ui()
            if not ok_v0:
                return (
                    False,
                    "Safety abort: could not stop active PC VIDEO0 receiver before removing files "
                    f"({msg_v0}). Click 'Restore Stock UI' first, then retry.",
                )
            removed.append("Active PC VIDEO0 receiver stopped")

        if has_menu:
            self.on_log("Removing native Settings > Analog menu (/vendor/mod_n3_menu.so + /vendor/odji_*)...")
            ok_m, msg_m = self.remove_native_menu()
            if ok_m:
                removed.append("Native Settings > Analog menu (/vendor/mod_n3_menu.so & /vendor/odji_*)")
            else:
                return False, f"Remove Menu: {msg_m}"

        if has_exp:
            self.on_log("Removing legacy /vendor/mod_pc_display_exp.so...")
            self._stop_glasses_clean()
            opened_e, why_e = self._open_vendor_window()
            if not opened_e:
                errors.append(f"Remove legacy OMX mod: {why_e}")
            else:
                rc_e, err_e = 1, "interrupted"
                try:
                    rc_e, err_e = self._write_vendor("rm -f /vendor/mod_pc_display_exp.so && sync")
                finally:
                    self._close_vendor_window()
                still_exp = self.dev.shell("[ -e /vendor/mod_pc_display_exp.so ] && echo EXISTS || echo GONE").stdout
                if rc_e == 0 and "EXISTS" not in still_exp and self._vendor_is_ro():
                    removed.append("Legacy OMX mod (/vendor/mod_pc_display_exp.so)")
                else:
                    errors.append(f"Remove legacy OMX mod: rc={rc_e} {err_e}".strip())

        # Uninstall Persistent Root BEFORE wiping /data/local/tmp/odji (uninstall_persistent_root uses pchk)
        if has_persist:
            self.on_log("Removing Persistent Root (/cache/upgrade_test/)...")
            ok_p, msg_p = self.dev.uninstall_persistent_root()
            if ok_p:
                removed.append("Persistent Root (/cache/upgrade_test/)")
            else:
                errors.append(f"Remove Persistent Root: {msg_p}")
        else:
            # Its files can stay behind after it has switched itself off.
            ok_p, msg_p = self.dev.clear_persistent_root_leftovers()
            if not ok_p:
                errors.append(f"Remove what is left of Persistent Root: {msg_p}")

        if has_bundle or has_scratch or has_persist or has_menu or has_exp or has_sup:
            self.on_log("Removing /data/dji/analog/, /data/dji/on_boot.sh, and scratch files...")
            r_rm = self.dev.shell(
                "pkill -f '[n]3_menu_supervisor.sh' 2>/dev/null || true; "
                "pkill -f '[n]3_video0_rx' 2>/dev/null || true; "
                f"rm -rf {BUNDLE_LEFTOVERS} {SCRATCH_LEFTOVERS} || exit 1; "
                "[ ! -L /data/local/tmp/odji ] || exit 1; "
                "[ -d /data/local/tmp/odji ] || exit 0; cd /data/local/tmp/odji || exit 1; "
                "rmdir dvr 2>/dev/null; "  # only goes when it is empty
                'for f in ./* ./.[!.]* ./..?*; do [ "$f" = ./dvr ] || rm -rf "$f" || exit 1; done; '
                "cd .. && { rmdir odji 2>/dev/null || test -d odji/dvr; }",
                timeout=15.0,
            )
            if r_rm.returncode == 0:
                if has_bundle:
                    removed.append("Analog bundle & boot hook (/data/dji/analog, /data/dji/on_boot.sh)")
                if has_scratch:
                    removed.append("Temporary runtime files (/data/local/tmp/odji)")
            else:
                detail = (r_rm.stderr or r_rm.stdout or f"exit code {r_rm.returncode}").strip()
                errors.append(f"Remove /data files: {detail}")

        restored, restore_msg = self.dev.restore_stock_ui()
        if not restored:
            errors.append(f"Restore stock UI: {restore_msg}")

        if errors:
            summary = "Partial uninstall — some items failed."
            if removed:
                summary += "\n\nRemoved:\n• " + "\n• ".join(removed)
            return False, summary + "\n\nNot finished:\n• " + "\n• ".join(errors)  # the app shows the last line

        if not removed:
            return (
                True,
                f"Nothing of OpenN3Display is left on your goggles.{kept}\n\n"
                "You can safely disconnect USB and reboot your goggles to clear the temporary ADB session.",
            )

        items_txt = "\n".join(f"• {x}" for x in removed)
        self.on_log("Uninstall Everything complete.")
        return (
            True,
            f"Successfully removed all OpenN3Display components:\n\n{items_txt}{kept}\n\n"
            "Next step: Disconnect USB and reboot your goggles.",
        )

    def is_installed(self) -> bool:
        if not self._has_adb():
            return False
        r = self.dev.shell(f"[ -x {DEVICE_LAUNCHER} ] && echo YES || echo NO", timeout=5.0)
        return "YES" in r.stdout

    def refresh_bundle(self) -> tuple[bool, str]:
        """Make sure the files for a start from the PC are there and up to date.

        With the goggles' menu installed only a full update may change them, because
        the menu's own copies in /vendor have to match.
        """
        ok, msg = self.dev.ensure_scratch()
        if not ok:
            return False, msg
        try:
            found = self.inspect()
        except RuntimeError as exc:
            return False, str(exc)
        if found.menu == "none":
            if found.state in ("same", "newer"):
                return True, ""
            if found.state != "none":
                self.on_log("Updating the Analog files on the goggles first...")
            return self.install_bundle()
        if found.data in ("none", "damaged"):
            return False, "Analog on the goggles is damaged. Choose Repair first (or run: openn3display analog-update)."
        return True, ""

    def query_analog_status(self, *, persist_armed: bool | None = None) -> dict[str, object]:
        """Fast single-ADB query of Analog bundle, native menu, persist, Sparrow2 hook, and live renderer state."""
        res: dict[str, object] = {
            "adb_ok": False,
            "bundle_installed": False,
            "menu_installed": False,
            "persist_armed": False,
            "on_boot_menu_ok": False,
            "menu_persistent": False,
            "analog_running": False,
            "sparrow2_hook": False,
            "recording": False,
            "dvr_frames": 0,
            "dvr_file": None,
            "freq_mhz": None,
            "rssi_db": None,
        }
        if not self._has_adb():
            return res
        res["adb_ok"] = True
        r = self.dev.shell(
            f"[ -x {DEVICE_LAUNCHER} ] && echo BUNDLE=1 || echo BUNDLE=0; "
            f"[ -f {DEVICE_MENU_SO} ] && echo MENU=1 || echo MENU=0; "
            "(grep -q n3_menu_supervisor /data/dji/on_boot.sh 2>/dev/null && [ ! -f /data/local/tmp/odji/no_menu ]) "
            "&& echo BOOTMENU=1 || echo BOOTMENU=0; "
            f"{ANALOG_LIVE_CHECK} && echo DISP=1 || echo DISP=0; "
            f"({DEVICE_ANALOG_HOME}/s2_usb3_ctl ping >/dev/null 2>&1 || /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1) "
            f"&& echo HOOK=1 || echo HOOK=0; {_SHOW_AVC_STATUS}; "
            "cat /data/local/tmp/odji/analog.status 2>/dev/null",
            timeout=6.0,
        )
        out = r.stdout or ""
        if persist_armed is None:
            persist_armed, _ = self.dev.check_persistent_root()
        res["bundle_installed"] = "BUNDLE=1" in out
        res["menu_installed"] = "MENU=1" in out
        res["persist_armed"] = bool(persist_armed)
        res["on_boot_menu_ok"] = "BOOTMENU=1" in out
        res["menu_persistent"] = bool(res["menu_installed"] and res["persist_armed"] and res["on_boot_menu_ok"])
        res["analog_running"] = "DISP=1" in out
        # The streaming daemon owns the bulk interface, so a separate
        # ping may fail while the live session is healthy.
        res["sparrow2_hook"] = "HOOK=1" in out or (
            res["analog_running"] and "die=Sparrow2-Analog-RX" in out
        )
        res.update(self._parse_live(out, bool(res["analog_running"])))
        return res

    def read_live(self) -> dict[str, object] | None:
        """What Analog and the DJI screen are doing, in one short command. None without ADB."""
        try:
            r = self.dev.shell(
                f"{ANALOG_LIVE_CHECK} && echo DISP=1; "
                # Not init's service state: it says "stopped" while the UI with the Analog menu runs.
                f"[ \"$(grep -c 0x1c00 /proc/net/unix)\" != 0 ] && echo UI=1; {_SHOW_AVC_STATUS}; "
                "cat /data/local/tmp/odji/analog.status 2>/dev/null; true",
                timeout=5.0,
            )
        except (OSError, subprocess.SubprocessError):
            return None
        if r.returncode:
            return None
        lines = (r.stdout or "").splitlines()
        running = "DISP=1" in lines
        return {"analog_running": running, "dji_screen": "UI=1" in lines, **self._parse_live(r.stdout or "", running)}

    @staticmethod
    def _parse_live(out: str, running: bool) -> dict[str, object]:
        """Channel, signal and recording from the status files. They outlive a session."""
        out, text = _split_status(out)
        if text is None:
            text = "".join(re.findall(rf"^(?:{'|'.join(_AVC_KEYS)})=.*\n?", out, re.M))
        # Without a status that makes sense nothing records, as far as anybody knows: the button offers Record.
        status = _parse_avc_status(text) or {}
        res: dict[str, object] = {"recording": running and status.get("recording") == "1"}
        if "dvr_frames" in status:
            res["dvr_frames"] = int(status["dvr_frames"])
        if status.get("dvr_file"):
            res["dvr_file"] = status["dvr_file"]
        m_f = re.search(r"freq[=:]\s*(\d{4})", out)
        if m_f:
            res["freq_mhz"] = int(m_f.group(1))
        band = re.search(r"tuned_band=([0-4])\b", out)
        channel = re.search(r"tuned_ch=([1-8])\b", out)
        if running and band and channel:
            res["channel"] = f"{'ABEFR'[int(band[1])]}{channel[1]}"
            if not m_f:
                res["freq_mhz"] = channel_freq_mhz("ABEFR"[int(band[1])], int(channel[1]))
        m_r = re.search(r"(?:rssi|signal_db)[=:]\s*(-?\d+)", out)
        if m_r:
            res["rssi_db"] = int(m_r.group(1))
        return res

    def start_analog(self, band: str = "R", ch: int = 5) -> tuple[bool, str]:
        band = band.strip().upper()
        freq = channel_freq_mhz(band, ch)
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, compat.reason
        ok, msg = self.refresh_bundle()
        if not ok:
            return False, msg
        self.on_log(f"Starting native 5.8 GHz Analog on {band}{ch} ({freq} MHz). Allow up to 60s for Sparrow2.")
        # A USB reset may lose even the launch acknowledgement. Never dispatch
        # twice, and never accept a previous session's log in that case.
        session = uuid.uuid4().hex
        launch = (
            f"mkdir -p /data/local/tmp/odji || exit 1; : >{START_LOG} || exit 1; "
            f"echo {session} >{START_LOG}.id || exit 1; "
            f"nohup /system/bin/sh {DEVICE_LAUNCHER} start {band} {ch} {freq} 0 "
            f">{START_LOG} 2>&1 </dev/null &"
        )
        probe = (
            f'[ "$(cat {START_LOG}.id)" = {session} ] || exit 1; '
            f"cat {START_LOG}; echo; "
            "if pgrep -x n3_analog_disp >/dev/null 2>&1 && [ -s /data/local/tmp/odji/sdr-shm.bin ]; then echo DISP=1; fi"
        )
        deadline = time.monotonic() + 60.0
        try:
            r = self.dev.shell(launch, timeout=5.0)
            last = r.stderr.strip()
        except subprocess.TimeoutExpired:
            last = "ADB launch acknowledgement timed out"
        while (remaining := deadline - time.monotonic()) > 0:
            time.sleep(min(1.5, remaining))
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            try:
                r = self.dev.shell(probe, timeout=min(4.0, remaining))
            except subprocess.TimeoutExpired:
                continue
            if r.returncode:
                last = r.stderr.strip() or last
                continue
            out = r.stdout.strip()
            if re.search(r"\b(?:ERROR|ABORT):", out):
                return False, out
            if "ANALOG_STARTED" in out or ("SETUP OK" in out and "DISP=1" in out.splitlines()):
                msg = f"Live Analog active on {band}{ch} ({freq} MHz)"
                self.on_log(f"{msg}. Press OK for controls or hold Back to exit.")
                return True, msg
            last = out or last
        return False, f"Analog start unconfirmed after 60s. Check {START_LOG}.\n{last[-1000:]}"

    def stop_analog(self) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping Analog mode & restoring stock Digital O4 UI...")
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} stop 2>&1", timeout=150.0)
        if not r.returncode and "ANALOG_RESTARTED" in (r.stdout or ""):
            return False, "Analog was started again on the goggles, so it is still running."
        state = self.dev.shell(
            "cd /data/local/tmp/odji || exit 1; "
            "for f in analog-on analog-ack gfsk.saved media_server.saved sys_perf_log.saved avc.request djirec.active; "
            'do [ ! -e "$f" ] || exit 1; done; '
            "grep -c 0x1c00 /proc/net/unix"
        )
        if not r.returncode and not state.returncode and state.stdout.strip() == "1":
            return True, "Analog stopped and Digital O4 UI restored."
        if state.stdout.strip() == "0":
            self.dev.restore_stock_ui()
        return False, f"Analog recovery could not be verified. {(r.stdout or r.stderr).strip()}"

    def tune(self, band: str, ch: int) -> tuple[bool, str]:
        band = band.strip().upper()  # the frequency below is worked out from this cleaned band too
        freq = channel_freq_mhz(band, ch)
        if not self._has_adb():
            return False, "ADB not connected"
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} tune {band} {ch} {freq}", timeout=8.0)
        if "TUNED" in r.stdout:
            self.on_log(f"Tuned Analog RX -> {band}{ch} ({freq} MHz)")
            return True, f"Tuned to {band}{ch} ({freq} MHz)"
        return False, (r.stdout or r.stderr).strip() or "Tune failed"

    def run_synth_test(self, duration_sec: int = 6) -> tuple[bool, str]:
        if int(duration_sec) < 1:
            # n3_analog_disp --synth-test runs without an end for 0 or less: the DJI screen stays off.
            return False, f"The color bars need a length of at least 1 second, not {duration_sec}."
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, compat.reason
        ok, msg = self.refresh_bundle()
        if not ok:
            return False, msg
        self.on_log(f"Running {duration_sec}s 1080p60 synthetic color-bars test on goggles...")
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} synth {int(duration_sec)}", timeout=float(duration_sec) + 15.0)
        out = (r.stdout + "\n" + r.stderr).strip()
        if "SYNTH_DONE" in out:
            return True, out
        return False, out or "Synthetic test failed"

    def scan_raceband(self) -> tuple[bool, list[dict[str, object]], str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, [], adb_msg
        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, [], compat.reason
        ok, msg = self.refresh_bundle()
        if not ok:
            return False, [], msg
        self.on_log("Scanning 5.8 GHz Raceband R1-R8 on Sparrow2 (ANT2 + ANT3)...")
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} scan", timeout=60.0)
        rows: list[dict[str, object]] = []
        for line in r.stdout.splitlines():
            m = re.search(r"^(R\d)\s+(\d{4})\s+.*rms2=([\d.]+)\s+pk2=(\d+)\s+rms3=([\d.]+)\s+pk3=(\d+)", line.strip())
            if m:
                rows.append(
                    {
                        "channel": m.group(1),
                        "freq_mhz": int(m.group(2)),
                        "rms2": float(m.group(3)),
                        "pk2": int(m.group(4)),
                        "rms3": float(m.group(5)),
                        "pk3": int(m.group(6)),
                    }
                )
        if rows:
            return True, rows, f"Scanned {len(rows)} channels"
        return False, [], (r.stdout + "\n" + r.stderr).strip() or "No scan rows returned"

    def set_dvr(self, action: str = "toggle") -> tuple[bool, str]:
        """Start, stop, or toggle on-goggles recording during Analog."""
        act = action.strip().lower()
        if act not in ("start", "stop", "toggle"):
            return False, f"Invalid DVR action {action!r} (expected start, stop, or toggle)"
        if not self._has_adb():
            return False, "ADB not connected"
        r = self.dev.shell(
            "cd /data/local/tmp/odji || exit 1; "
            f"pgrep -x s2_sdr_daemon >/dev/null 2>&1 || {ANALOG_LIVE_CHECK} || {{ echo NO_DAEMON; exit 0; }}; "
            + (
                "" if act == "stop"
                else "grep -q '^recording=1' avc.status 2>/dev/null || "
                f"{SD_CARD_CHECK} || {{ echo NO_SD_CARD; exit 0; }}; "
            )
            # avc.status keeps the last recording's result: say so when there is none to stop now.
            # djirec.active alone: DJI's recorder failed and is being ended, before our own takes over.
            + (
                "" if act == "start"
                else "[ -f avc.request ] || [ -f djirec.active ] || grep -q -E '^recording=1|^state=starting' avc.status 2>/dev/null "
                "|| echo IDLE=1; "
            )
            + f"echo '{act}' > dvr.request.tmp && mv dvr.request.tmp dvr.request || exit 1; "
            "i=0; while [ -e dvr.request ] && [ $i -lt 20 ]; do sleep 0.1; i=$((i+1)); done; "
            "[ ! -e dvr.request ] || { rm -f dvr.request; exit 1; }; "
            "sleep 0.6; i=0; "
            + (
                # The MP4 worker reports only once the encoder is up, about a second in. DJI's recorder
                # may need 6 s to answer, and our own takes over when it does not: up to 12 s in all, but
                # after 5 s only while a recorder still starts.
                "while ! grep -q '^recording=1' avc.status 2>/dev/null && [ $i -lt 114 ] "
                "&& { [ $i -lt 50 ] || [ -f avc.request ] || [ -f djirec.active ]; }; "
                "do sleep 0.1; i=$((i+1)); done; "
                if act == "start"
                # DJI's recorder that still starts cannot be stopped before it records.
                else "while [ ! -f avc.request ] "
                "&& grep -q -E '^recording=1|^state=starting' avc.status 2>/dev/null "
                "&& [ $i -lt 64 ]; do sleep 0.1; i=$((i+1)); done; "
            )
            + _show_avc_status("avc.status")
            + ("; [ ! -f avc.request ] || echo WANTED=1" if act == "toggle" else ""),  # it still starts
            timeout=20.0 if act == "start" else 13.0,
        )
        if r.returncode:
            return False, "DVR control failed or the renderer did not acknowledge the request."
        around, text = _split_status(r.stdout or "")
        answers = around.split("\n")
        if "NO_DAEMON" in answers:
            return False, "Analog mode is not running. Start Analog first before recording."
        if "NO_SD_CARD" in answers:
            return False, "No SD card in the goggles. Put one in to record."
        if text is None:
            text = re.sub(r"^(?:IDLE|WANTED)=1\n", "", around, flags=re.M)
        status = _parse_avc_status(text) or {}  # empty: there is none, or it is damaged, and that is no answer
        is_rec = status.get("recording") == "1"
        state = status.get("state", "")
        clip = status.get("dvr_file", "")
        nfr = status.get("dvr_frames", "0")
        was_idle = "IDLE=1" in answers
        starting = "WANTED=1" in answers
        unconfirmed = "DVR state not confirmed. Check available storage and the renderer log."
        if act == "stop" and was_idle and not is_rec:
            ok, msg = True, "No recording was running."
        elif is_rec and (act == "start" or (act == "toggle" and was_idle)):
            ok, msg = True, f"DVR recording active ({clip or 'opening clip...'}, frames={nfr})"
        elif act == "toggle" and starting:
            ok, msg = True, "Recording is starting."
        elif state.startswith("error:"):
            reason = state.removeprefix("error:").strip() or "unknown"
            ok, msg = False, f"Recording ended with an error: {reason}."
        elif act == "start" or (act == "toggle" and was_idle):
            ok, msg = False, unconfirmed
        elif is_rec:
            ok, msg = False, "The recording has not ended yet, so the save is unconfirmed. Check the goggles."
        # "Saved" is only what the recorder itself said last. A file name alone proves nothing: it is also in the
        # status that a recorder leaves behind when it dies or when /data is full.
        elif state == "saved" and _clip_name(clip):
            ok, msg = True, f"Recording stopped and saved: {clip}"
        elif state == "stopped":
            ok, msg = True, "Recording stopped (no clip saved)."
        else:
            ok, msg = False, "Recording stopped (save unconfirmed)."
        self.on_log(msg)
        return ok, msg

    def list_dvr_clips(self) -> tuple[bool, list[dict[str, object]], str]:
        """List finalized clips by modification time across all supported roots."""
        if not self._has_adb():
            return False, [], "ADB not connected"
        result = self.dev.shell(
            "cd /data/local/tmp/odji || exit 1; "
            "active=$(cat avc.status 2>/dev/null); "
            "busy=$(echo \"$active\" | grep -q '^recording=1' && echo \"$active\" | sed -n 's/^dvr_file=//p'); "
            f"for d in {' '.join(DVR_ROOTS)}; do "
            '[ -d "$d" ] || continue; for f in "$d"/*.[aA][vV][iI] "$d"/*.[mM][pP]4 "$d"/*.[mM][oO][vV]; do '
            '[ -f "$f" ] && [ ! -L "$f" ] && [ "$f" != "$busy" ] || continue; '
            # DJI's own clips stay out of the list: ours carry a mark, in a .MOV of DJI's recorder at 80.
            'case "$f" in */100MEDIA/DJI_*) at=44; case "$f" in *.[mM][oO][vV]) at=80;; esac; '
            '[ "$(dd if="$f" bs=1 skip=$at count=13 2>/dev/null)" = OpenN3Display ] || continue;; esac; '
            "stat -c '%Y %s %n' \"$f\" 2>/dev/null; done; done",
            timeout=15.0,
        )
        if result.returncode:
            return False, [], "Unable to read DVR directories"
        files: dict[str, tuple[int, int]] = {}
        for line in result.stdout.splitlines():
            match = re.fullmatch(r"(?:(\d+) )?(\d+) (/\S+)", line.strip())
            if match and _clip_path(match[3]) and int(match[2]) > 0:
                files[match[3]] = (int(match[1] or 0), int(match[2]))
        clips = [
            {"path": path, "name": Path(path).name, "size_bytes": files[path][1]}
            for path in sorted(files, key=lambda key: files[key][0], reverse=True)
        ]
        return True, clips, f"Found {len(clips)} DVR clip(s)" if clips else "No DVR clips found on goggles"

    def pull_dvr_clip(
        self, remote_path: str | None = None, local_dir: Path | None = None
    ) -> tuple[bool, Path | None, str]:
        """Pull a DVR clip (MOV or MP4, or an AVI of an older version) from the goggles to the local PC."""
        if not self._has_adb():
            return False, None, "ADB not connected"
        target = remote_path
        if not target:
            ok, clips, msg = self.list_dvr_clips()
            if not ok:
                return False, None, msg
            if not clips:
                return False, None, "No DVR clips found on goggles to pull."
            target = str(clips[0]["path"])
        if not _clip_path(target):
            return False, None, f"Invalid DVR clip path: {target!r}"
        dest_dir = local_dir or (Path.home() / "Videos" / "OpenN3Display")
        try:
            dest_dir.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            return False, None, f"Could not make the folder {dest_dir}: {exc.strerror or exc}"
        dest_file = dest_dir / Path(target).name
        if dest_file.exists():
            dest_file = dest_dir / f"{dest_file.stem}-{uuid.uuid4().hex[:8]}{dest_file.suffix}"
        r = self.dev.adb("pull", target, str(dest_file), timeout=120.0)
        if r.returncode == 0 and dest_file.is_file():
            sz_mb = dest_file.stat().st_size / (1024 * 1024)
            msg = f"Pulled {dest_file.name} ({sz_mb:.2f} MiB) -> {dest_file}"
            self.on_log(msg)
            return True, dest_file, msg
        return False, None, (r.stderr or r.stdout).strip() or f"Failed to pull {target}"
