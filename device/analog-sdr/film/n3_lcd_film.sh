#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Bench only, not in the bundle: runs n3_lcd_film with DJI's UI stopped, and gives the LCD its 60 Hz and the UI back.
#
#   n3_lcd_film.sh [ROUNDS] [DELAY_US]      (over ADB, with n3_lcd_film beside this file)
#
# N3_FILM=n3_scan_film runs that tool instead, with its LOOPS and SECONDS. It leaves the LCD's timing alone.
#
# The functions are the installed launcher's: all of it up to the line that reads the command.
ROUNDS="${1:-24}"
DELAY="${2:--1}"
FILM="$(dirname "$0")/${N3_FILM:-n3_lcd_film}"
LAUNCHER=/data/dji/analog/n3_analog_launcher.sh
PART=/data/local/tmp/odji/lcd_film_part.sh
grep -q '^cmd="$1"$' "$LAUNCHER" && [ -x "$FILM" ] || { echo "ERROR: no launcher in /data/dji/analog, or no ${FILM##*/} beside this script"; exit 1; }
sed '/^cmd="$1"$/,$d' "$LAUNCHER" > "$PART"
. "$PART"
rm -f "$PART"
cmd=lcd-film

start_lock_wait start || { echo "ERROR: another Analog start is in progress"; exit 3; }
trap 'start_lock_release' EXIT
if disp_running || daemon_running || mark_is_ours "$MENU_SESSION"; then
    echo "ERROR: Analog session already active"
    exit 3
fi
disp_can_restore || { echo "ERROR: $DISP_BIN has no --lcd-restore: update Analog first"; exit 1; }
trap '' INT TERM HUP PIPE  # PIPE: the PC may be gone while the film still writes
if wait_glasses_stopped; then
    "$FILM" "$ROUNDS" "$DELAY" </dev/null 2>&1 &
    echo "$!" > "$DISP_PID"
    wait "$!"
    echo "LCDFILM exit $?"
    lcd_restore
    rm -f "$DISP_PID"
else
    echo "ERROR: dji_glasses did not stop in time"
fi
restore_glasses_ui
