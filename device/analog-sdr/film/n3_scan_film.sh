#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Bench only, not in the bundle: runs n3_scan_film with DJI's UI stopped, and gives the UI back.
#
#   n3_scan_film.sh [LOOPS] [SECONDS]      (over ADB, with n3_scan_film beside this file)
#
# The functions are the installed launcher's: all of it up to the line that reads the command.
LOOPS="${1:-2}"
SECS="${2:-4}"
FILM="$(dirname "$0")/n3_scan_film"
LAUNCHER=/data/dji/analog/n3_analog_launcher.sh
PART=/data/local/tmp/odji/scan_film_part.sh
grep -q '^cmd="$1"$' "$LAUNCHER" && [ -x "$FILM" ] || { echo "ERROR: no launcher in /data/dji/analog, or no n3_scan_film beside this script"; exit 1; }
sed '/^cmd="$1"$/,$d' "$LAUNCHER" > "$PART"
. "$PART"
rm -f "$PART"
cmd=scan-film

start_lock_wait start || { echo "ERROR: another Analog start is in progress"; exit 3; }
trap 'start_lock_release' EXIT
if disp_running || daemon_running || mark_is_ours "$MENU_SESSION"; then
    echo "ERROR: Analog session already active"
    exit 3
fi
trap '' INT TERM HUP PIPE  # PIPE: the PC may be gone while the film still writes
if wait_glasses_stopped; then
    "$FILM" "$LOOPS" "$SECS" </dev/null 2>&1 &
    echo "$!" > "$DISP_PID"
    wait "$!"
    echo "SCANFILM exit $?"
    rm -f "$DISP_PID"
else
    echo "ERROR: dji_glasses did not stop in time"
fi
restore_glasses_ui
