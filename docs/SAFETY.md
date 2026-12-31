# Safety, Backups & Recovery

> **Good news:** OpenN3Display's default **`VIDEO0 Zero-Copy` backend (`n3_video0_rx`)** runs 100% from `/data/local/tmp/odji/` and makes **ZERO writes to `/vendor`, `/system` or `/cache`**. Nothing of it starts at boot. The receiver and its log stay in that folder until you uninstall.

Head tracking uses one more program on the goggles. It is a file of the optional **Settings > Analog** menu, so streaming itself still writes nothing to `/vendor` ([more](#head-tracking)).

The rules below apply to everything that does write to `/vendor`: the optional **Settings > Analog** menu (part of **Install** in the app) and the legacy **`OMX` backend** (`/vendor/mod_pc_display_exp.so`, command line only). DJI Goggles N3 `/vendor` is boot-critical (its `fstab` mounts `/data`, `/blackbox`, and `/cache`). Follow every rule strictly.

---

## Non-Negotiable Safety Rules

1. **Never modify `/system`, `/boot`, `/recovery`, bootloader, partition tables, or `fstab`.**
2. **Never overwrite stock `/vendor` files** — `/vendor/mod_pc_display.so` and `/vendor/mod_display_hook.so` must remain byte-identical.
3. **Never load the OMX mod at boot.** `/vendor/mod_pc_display_exp.so` is a flat file that sits dormant until explicitly launched on demand via `run_pcd_exp.sh`.
4. **Never leave `/vendor` mounted `rw`**, and never disconnect USB or power during a `/vendor` write.
5. **Verify backups and battery (`>= 40%` or charging)** before any `/vendor` write.
6. **Never write persistent SELinux changes** or relabel `/vendor` directories. Default paths keep SELinux **Enforcing**; only the opt-in command `openn3display selinux` switches SELinux in RAM (cleared on `disable` or reboot).

---

### Opt-in RAM-only SELinux switch (`openn3display selinux`)

Default PC streaming, Analog, **Settings > Analog**, and Persistent Root all run with SELinux **Enforcing** and never call this feature. `openn3display selinux <status|enable|disable>` is an opt-in developer/bench command for `e3t_zv300` on `01.00.0900` (build `29024`) only (`[OFFLINE]` in OpenN3Display; live checklist in [AGENT_KT.md](AGENT_KT.md) §7.2 item 29):

- **Zero partition writes:** It reads `/vendor/etc/selinux/precompiled_sepolicy`, validates the v30 binary policy to exact EOF in Python, adds only the three `su` rules for `setenforce` and `selinuxfs`, stages the result temporarily in `/data/local/tmp/odji/selinux_stage` (`0700` dir, `0600` files, LF-only `.rc` with a one-time hex nonce, SHA-256 verified), loads it into kernel RAM via `init` (`ctl.loadrc`), and deletes the staged files in `finally`.
- **Clean way back:** `openn3display selinux disable` switches back to Enforcing first (`setenforce 1`, confirming the mode changed so `su` cannot lock itself out while still Permissive) and then reloads the stock `/vendor` policy into RAM. A normal reboot always restores both stock Enforcing and the stock policy.

### LCD timing

**Nothing that is on by default changes the LCD's timing**, neither through the display driver nor through its registers: it runs as DJI set it, at 60 or 59.94 Hz. Analog only pushes pictures to `VIDEO0` and reads when its VSYNCs come. Do not write the timing or the pixel clock:
an unreleased build did, and about 1 change in 100 left the panel's link failing, which hangs the goggles after some three minutes ([ANALOG_LCD_TIMING.md](ANALOG_LCD_TIMING.md#removed-the-lcd-in-step-with-the-camera)).

**One experiment is the exception: `--pll-follow` of the PC receiver** (or the file `/data/local/tmp/odji/exp_pll_follow`). It is off, the app never asks for it, and it **has never run on goggles** `[OFFLINE]`. Do not switch it on before the checks of [AGENT_KT.md](AGENT_KT.md) §7.2 item 27 and the owner's word.

- It doesn't touch the timing that broke the link. It writes one register, the fraction of the pixel clock's PLL (`0xf5e4412c`), by at most 100 ppm in steps of at most 4 ppm per 50 ms.
- It writes nothing unless the goggles are `e3t_zv300` with `01.00.09.00` and three PLL registers hold exactly the known values.
- The original value comes back when the PC goes away or pauses, and when the receiver ends, also by a crash or any other signal that can be caught.
- It is written back only over a value of ours. If one of the three registers was changed by somebody else, for example by DJI's own display code, nothing is written over that, and following stays off.
- **What it can't do:** after a `SIGKILL` that no `SIGTERM` came before, or a kernel crash, the last value stays, at most 100 ppm off, until the goggles restart. So does a library in the receiver that calls `_exit()`. A receiver that is only stopped (`SIGSTOP`) keeps its trim until it goes on. The next start then refuses, because the register is not the known one. The same goes for a register that stores something else than what was written: one step of about 4 ppm stays.
- **What we don't know:** which other clocks hang on that PLL. The eMMC's and the DSU's may.

### Head tracking

**DJI's orientation stream is never left on.** `n3_head_rx` switches it on with DJI's own command, and only while the PC app is connected. Left on with nobody listening, DJI's service writes about 300 error lines a second (3 for each message) into `system.log` on `/blackbox`.

- **Who switches it off:** the reader, when the app closes the connection or is silent for 3 s. If its worker process ends, the parent process does it. If both are gone, the menu's supervisor finds the marker file `head_on` and does it. `[LIVE]` on one N3, 2026-12-28: after Stop, the app killed, the cable pulled, Analog started over it, the worker, the parent and both ended, and a menu update right after a stream. Each time DJI's answer was `00`.
- **Only DJI's answer counts.** `dji_mb_ctrl` returns exit code 0 for a refused command too `[LIVE]`. A stop counts only with `00` as the first byte of the answer. Until then it is repeated, and `head_on` stays. `[OFFLINE]` for a refused stop.
- **If it stays on:** the app says **Restart the goggles** about a minute after the stream. Only its window looks, and only while it stays open: `openn3display stream` doesn't. To look yourself, wait a minute after the stream and run `adb shell ls /data/local/tmp/odji/head_on`. `No such file or directory` means the stream is off. (In the Portable package ADB is `bin\adb.exe`: open a terminal in the app's folder and write `bin\adb.exe` instead of `adb`.) Don't delete the file by hand: the app and the menu know only from it that the stream may still be on. A restart with the power button ended the orientation stream `[LIVE]` (left on by purpose, tried once). After a restart the file can still be there for a while, and for good with Persistent Root off. It then belongs to the earlier start of the goggles and means nothing: the app sees that and ignores it. An install, update or removal of the menu doesn't begin while it is on. An Analog start waits up to 5 s for it and then goes on. `[OFFLINE]`
- **What is written:** `/vendor/odji_n3_head_rx`, only as part of the menu's transaction described below. In `/data/local/tmp/odji/`: `head_start`, `head_stop` and `head_on` while it is used, and `head_rx.lock` and `head_rx.log` (at most about 64 KB), which stay until you uninstall. Nothing else is new.
- **Uninstall** with the version that installed it, or a newer one. The app of v0.7.0 doesn't know the file and leaves it in `/vendor`.
- **Not tested:** a linked drone, straight after an O4 link, other firmware, a second N3.

## Atomic `/vendor` Push Protocol & Built-In Safety Guards

OpenN3Display enforces five automated safety guards before any `/vendor` write:
1. **Offline ELF64/AArch64 Validation (`elf_validate.py`):** Verifies `ELF64`, little-endian, `AArch64`, `ET_DYN`, no `PT_INTERP`/`DF_1_PIE`, and exported `odji_mod_entry` before any ADB or `/vendor` I/O.
2. **Fail-Closed Active-Mapping Guard (`find_mapped_pids`):** Refuses to replace or delete `/vendor/mod_pc_display_exp.so` if any live process maps it (or if `/proc` inspection fails), preventing `mount -o remount,ro /vendor` `EBUSY` failures.
3. **Existing-Mod Skip Check:** If `/vendor/mod_pc_display_exp.so` already exists with the exact bundled MD5, `/vendor` is not touched at all.
4. **Atomic Read-Only Backup (`backup_vendor_partitions`):** Streams `vendor` and `vendor_2` via `adb exec-out` to `.tmp` files and verifies SHA-256 against the device. Only when both are good are `vendor.img`, `vendor_2.img` and `manifest.json` put in place, together. A complete backup that is already in the folder is kept.
5. **Exception-Safe Two-Domain Push (`vendor_push.py`):** Pre-flight (backups OK, `/vendor` `ro`, stock UI up, battery `>= 40%`) → stage to `/data/dji/.vendor_push_stage` → `su` `remount,rw` → `dji_services` atomic `cp → sync → mv → chmod 755 → sync → md5sum` → `su` verify MD5 + stock mods unchanged → `finally: mount -o remount,ro /vendor`.

---

## Recovery Procedures

### Restore Stock Goggle UI (if stream crashes or USB disconnects)
On the **Device** page, click **Restore** next to **DJI screen**, or run `openn3display restore`. Both bring back **Settings > Analog** too, if it is installed. Without the app, and only while the goggles show no DJI screen (with the Analog menu running, this would start a second one):
```powershell
adb shell "setprop dji.glasses_service 1"
adb shell "getprop dji.glasses_service; getprop init.svc.dji_glasses"
```
Expected output: `1` and `running`. If the PC link drops, the receiver brings the DJI screen back by itself, with Settings > Analog if it is installed: after 3 s when the connection closes, or about 15 s when it goes silent. If USB is unplugged or the receiver hangs, a normal power-cycle of the goggles always restores stock UI cleanly because nothing loads `mod_pc_display_exp.so` or `n3_video0_rx` at boot.

### Persistent Root (`/cache/upgrade_test`) Safety, Backups & Recovery
**Session ADB vs. Persistent Root:**
- **Session ADB (default):** Volatile RAM-only trigger over USB `MI_04` — leaves zero files on the goggles and clears completely on every reboot.
- **Persistent Root (privileged opt-in):** Writes self-rearming `/cache/upgrade_test/persist.sh` + trigger files (`UP_INFO_BLK_UP_TEST_SAVED_CMD`, `upgrade_info`) verified specifically for **DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`)** — **zero `/vendor` or `/system` writes and zero `devmem`**.

**Safety & Verification:**
1. **Firmware Check & Pre-Install Backup:** Before writing, OpenN3Display verifies `e3t_zv300` / `01.00.0900` compatibility (the build number `29024` decides; the version text can be out of date) and snapshots any existing `/cache/upgrade_test/` trigger files into `~/.openn3display/persist-backups/<timestamp>/` (with `manifest.json` + `RECOVERY.txt`).
2. **Post-Install Reboot Verification:** After installing, reboot your goggles once untethered, reconnect USB-C, and run `openn3display persist-status` (or click **Check again** on the **Device** page) to confirm `ARMED` and a fresh `rearmed_boot_*` entry in `persist.log`.
3. **Uninstall:** the app removes Persistent Root together with Analog (**Uninstall** on the **Device** page). To remove only Persistent Root, run:
```powershell
openn3display uninstall-persist
```
4. **Repeated short boots (boot-loop guard, v0.6.2 `PERSIST_SCRIPT` in `device.py`):** the script arms the next boot straight away and counts boots in a row that end within 60 s (`/cache/upgrade_test/early_boots`). The count is cleared only once a boot has run for 60 s, so a boot that ends while the menu attaches (15–30 s after power-on) still counts. From the third such boot on, it waits 8 s before it arms again and skips `/data/dji/on_boot.sh` (`persist.log`: `rearm_delayed_boot_*`, `on_boot_skipped_boot_*`), so a start that keeps failing ends in a stock boot. Goggles that had Persistent Root installed by an older version keep the old script until it is installed again; `openn3display persist-status` reports `older` until then. Tested on one Goggles N3 on 2026-12-22: with the count at three it armed later, skipped `on_boot.sh`, kept the DJI screen running and cleared the count after 60 s ([AGENT_KT.md](AGENT_KT.md) §7.2 item 2).
5. **Recovery if `/cache` is formatted or DJI firmware updates:** If `/cache` is wiped or a future DJI firmware update changes `upgrade_test` behavior, the goggles simply boot 100% stock (never bricking `/vendor` or `/system`). Do **not** re-install Persistent Root on an unverified firmware version until `device/compatibility.json` is updated.

### Optional Native DJI `Settings → Analog` Menu (`/vendor/mod_n3_menu.so` & `/vendor/odji_*`) Safety & Removal
PC-tethered 5.8 GHz Analog mode runs 100% from `/data/dji/analog/` with **zero `/vendor` writes**. Only the optional standalone native DJI **`Settings → Analog`** menu writes `/vendor/mod_n3_menu.so` plus flat helper binaries (`/vendor/odji_die_probe`, `/vendor/odji_s2_usb3_ctl`, `/vendor/odji_s2_sdr_daemon`, `/vendor/odji_n3_analog_disp`, `/vendor/odji_n3_lk_load`, `/vendor/odji_n3_head_rx`, required so cold-boot `u:r:start_dji_system:s0` can execute them under N3 Enforcing SELinux without a PC — never touching any stock `.so`):
- **Pre-write checks:** `device/compatibility.json` hardware/firmware compatibility check, verified `/vendor` partition backups (`C:\n3-backup`), offline ELF64/AArch64 validation (`elf_validate.py`), battery `>= 40%`, graceful `setprop dji.glasses_service 0` → `SIGTERM` stop before install, two-phase transactional staging + rollback, guaranteed `finally: mount -o remount,ro /vendor` + `_vendor_is_ro()` verification, and SHA-256/MD5 + `0x1c00` bind verification (auto-restores stock UI on any failure).
- **Interrupted install or removal:** the goggles own the `/vendor` write window. A guard script on the device remounts `/vendor` read-only when the PC reports it is done or after 180 s, and it ignores the hangup when the PC sleeps, adb restarts or the cable is pulled. The window belongs to the app that opened it: a second app can neither write in it nor close it, and the goggles check that right before each write (offline tests only). The old files stay next to the new ones as `/vendor/.odji_prev_*` until the new state passes its SHA-256 and UI checks. If a change was cut off, click **Repair** (or **Uninstall**) in the app, or run `openn3display analog-update`: the app first finishes the old change if it had been verified, or rolls it back if not. The interrupted cases are covered by offline tests and have not been tried on hardware. If the goggles lose power during the window, `/vendor` is mounted read-only again at the next boot.
- **No change while Analog runs:** menu changes are refused while an Analog or DVR process, its PID file or a fresh `analog.status` is present, and the app window will not close during a `/vendor` change.
- **One owner for the radio:** while a session started from **Settings > Analog** on the goggles is running (`menu_session`), a PC `analog-start` is refused (`n3_analog_launcher.sh` exits 3) instead of resetting the radio under it. Recovery (`do_recover`) ignores `INT`/`TERM`/`HUP` while it runs, so a second signal cannot leave it half done.
- **Menu UI that does not come up:** if the menu's UI does not bind `0x1c00` within 10 s, or a helper does not restore it within 5 s, `n3_menu_supervisor.sh` brings back the stock DJI UI instead of leaving the goggles without one.
- **DVR storage reserve guard:** A recording starts only with an SD card and about 256 MiB free on it. DJI's recorder makes the clip and finishes the file when you stop or leave Analog. If the power goes off first, the whole clip may be lost (not tested). Our own MP4 recorder, which takes over when DJI's fails, also checks the space while it records.
- **Folder label:** If the goggles' security policy blocks root from `/data/local/tmp`, the app changes the SELinux label of that folder, and of its own files in it, from `shell_data_file` to `system_data_file` (the label of the rest of `/data`). Nothing in `/vendor` or `/system` changes, and by the firmware's policy no DJI program loses access. Uninstall doesn't change the label back.
- **Runtime failsafes:** Instant kill switch (`touch /data/local/tmp/odji/no_menu` disables all hooks on next launch) + 3-restart crash guard (if `dji_glasses` restarts 3 times within 30s, hooks automatically stand down to 100% stock UI) + stale-PID fallback to `setprop dji.glasses_service 1`.
- **Updates of `/data/dji/analog`:** the new files are copied next to the old ones and checked by SHA-256 before anything is switched. The old files stay until the new menu has passed its checks, and go back if the switch fails. If the cable is pulled in between, the next install finishes or undoes the change first. The interrupted cases are covered by offline tests and have not been tried on hardware.
- **Removal:** `openn3display analog-remove-menu` removes only the menu. **Uninstall** in the app (`openn3display analog-uninstall-all`) does everything: stop active Analog, remove `/vendor/mod_n3_menu.so`, `/vendor/odji_*`, `/data/dji/analog/`, `/data/dji/on_boot.sh`, the app's files in `/data/local/tmp`, and Persistent Root in `/cache/upgrade_test` (also one that is no longer armed), verify `/vendor` `ro`, and bring back the stock DJI UI. Recordings stay. It doesn't look for other mods. In `/data/local/tmp` it removes everything named `s2_*`, `n3_*`, `sdr-*` or `pc-display*`, the names this app has used.

### Completely Remove `/vendor/mod_pc_display_exp.so` (Legacy OMX Users Only)
The app never installs this file. If you installed it from the command line, **Uninstall** in the app removes it together with everything else, and so does:
```powershell
openn3display analog-uninstall-all
```
Then check that `/vendor` is read-only and that only the stock mods are left:
```powershell
adb shell "mount | grep ' /vendor '; ls -la /vendor/mod_*.so"
```
