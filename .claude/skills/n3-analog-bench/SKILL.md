---
name: n3-analog-bench
description: Safe hardware-in-the-loop (HIL) workflow for testing, debugging, and tuning 5.8 GHz Analog FPV, Sparrow2 RF/SDR, CVBS decoding, DVR recording, and guarded 5D mode on live DJI Goggles N3 (e3t_zv300, fw 01.00.0900) over ADB. Invoke whenever inspecting live goggles state, pushing tethered test binaries to /data/dji/analog, diagnosing site=5 or H-sync/DVR issues on hardware, or recovering the goggles to stock O4.
---

# N3 Analog Live Bench & Hardware Verification

Follow this workflow whenever running commands against connected DJI Goggles N3 hardware (`e3t_zv300`, `01.00.0900`). Never guess live hardware state and never leave the goggles modified.

## 1. Pre-Flight & ADB Connection (Windows PowerShell 5.1)

Locate `adb.exe` cleanly and always strip `\r` before piping multi-line shell commands:

```powershell
$adb = "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Google.PlatformTools_Microsoft.Winget.Source_8wekyb3d8bbwe\platform-tools\adb.EXE"
& $adb devices
@'
id
cat /proc/sys/kernel/random/boot_id
getprop ro.product.device
getprop ro.dji.version
getprop init.svc.dji_glasses
grep -c 0x1c00 /proc/net/unix
grep ' /vendor ' /proc/mounts
'@ -replace "`r`n", "`n" | & $adb shell sh
```

**Required pre-flight baseline:**
- `id` shows `uid=0(root)` (`u:r:su:s0` after session ADB unlock or persistent root).
- `ro.product.device` is `e3t_zv300`.
- `/vendor` is mounted `ro`.
- `@/duss/mb/0x1c00` socket count is `1` (if `0` or `>1` before starting, inspect `ps -ef` and restore stock UI cleanly first).

## 2. Non-Negotiable Bench Safety Rules

1. **Tethered deploy target:** Push experimental userspace binaries ONLY to `/data/dji/analog/` (zero `/vendor` writes). Do **not** touch `/vendor/odji_*` or `/vendor/mod_n3_menu.so` unless explicitly performing the transactional menu install flow (`analog.py`).
2. **Never reset Sparrow2 while `dji_glasses` is alive:** Dropping `2ca3:1020` while DJI's system stack holds the mailbox triggers `cp/l1c/dsp_crash_store` crash collectors and `ddr_trace_0` (`SW AP Panic`). Stop UI cleanly (`dji.glasses_service=0`) or let `n3_analog_launcher.sh` handle `guard_leave` + `wait_glasses_stopped`.
3. **Never touch `0x710xxxxx` from AP at runtime:** Causes a Sparrow2 bus fault. Only read L1C ITCM via LK fastboot UART (`dw 0x71000000 0x80000`) before DSP boot.
4. **Receive-only enforcement:** Never enable TXDFE or remove `s2_ap_hook.c` write guards.
5. **Protect `/data` (`~488 MiB` shared partition):**
   - Never copy `/blackbox/flight*/sdrs/S2Whole-*.log` (~100 MB each) onto `/data`. Stream directly to PC:
     ```powershell
     & $adb exec-out cat /blackbox/flight0273/sdrs/SDRUART-000.log > build\sdruart.log
     ```
   - Clean test clips in `/data/local/tmp/odji/dvr/` after DVR verification.
6. **Never `grep` or `pgrep` naive names under `hidepid=2`:** Remember `su` cannot see `dji_*` in `/proc` PID listings reliably in all contexts; verify UI via `getprop init.svc.dji_glasses` and `grep -c 0x1c00 /proc/net/unix`, and check renderer/daemon via `/data/local/tmp/odji/disp.pid` and `sdr_daemon.pid`.

## 3. Deploying & Testing Tethered Analog

1. **Build locally & verify tests first:**
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File device/analog-sdr/build_userspace.ps1
   .\.venv\Scripts\python.exe -m pytest -v tests
   ```
2. **Push tethered bundle files to `/data/dji/analog/`** (never push CRLF `.sh` files — always push from `device/prebuilt/analog/`). The radio hooks and the daemon belong together, and the loader checks the hooks against `SHA256SUMS.txt`:
   ```powershell
   @("s2_sdr_daemon","n3_analog_disp","n3_lk_load","n3_head_rx","mod_n3_menu.so","s2_ap_hook.bin","s2_cp_hook_n3.bin","analog.stamp","s2_rf_switch.sh","n3_analog_launcher.sh","n3_menu_supervisor.sh","SHA256SUMS.txt") | ForEach-Object {
       & $adb push "device\prebuilt\analog\$_" "/data/dji/analog/$_"
   }
   @'
   chmod 755 /data/dji/analog/*
   '@ -replace "`r`n", "`n" | & $adb shell sh
   ```
   `n3_head_rx` is the exception: here it only completes the bundle. Head tracking always runs `/vendor/odji_n3_head_rx`, so a changed reader is tested only after a menu update (`openn3display analog-update`).
3. **Verify checksums on device match `device/prebuilt/analog/SHA256SUMS.txt`.**
4. **Start & monitor a bounded live run** (example: `A1 5865 MHz`):
   - Trigger start cleanly (the first field arrives ~11.9 s after the trigger and the guarded UI attaches at ~24 s; ~21.6 s and ~34 s on the shell path, which is used for cold-boot menu starts when `/vendor/odji_n3_lk_load` is missing, with `no_native_loader` set, or after a loader failure since power-on; `docs/ANALOG_RESEARCH.md` §22.4):
     ```powershell
     @'
     /system/bin/sh /data/dji/analog/n3_analog_launcher.sh start A 1 5865
     '@ -replace "`r`n", "`n" | & $adb shell sh
     ```
   - Inspect live telemetry (`/data/local/tmp/odji/analog.status`, `avc.status`, `sdr_daemon.log`, `analog_disp.log`, `rf-switch.log`):
     - Healthy lock: `59.4–60.0 FPS`, `hsync=100%`, `holes` flat or 0, `conc=0%`, `dec_us` about 10 ms with QUAD at 20 MHz. In the renderer's log `timing=rows rows=ahead`, `behind_rows=0` (menu closed). Judge by the shown frames (`shm3:` `fps=`).
     - Note `analog.cmd` accepts runtime commands (`set-preset 0|1`, `set-auto-level 0|1`, `readmem 712070a0 8` for L1C `0xc001` produced/consumed counters).
   - **Remember known bench limits (`docs/ANALOG_RESEARCH.md` §18, §20.3):**
     - 20 MHz (`bw=5`) is the default since 2026-12-26; for a 10 MHz run send `set-bw 4` before the start or save `rf_bw=4` under `conf_v=4`; live switching to `bw=5` (20 MHz) stalled L1C `0xc001` ~1 in 3–5 switches and was removed. `set-bw` only picks the next start; the shipped hooks run 20 MHz (`docs/ANALOG_RESEARCH.md` §39.4, §42; the selected antennas run there, the file `no_bw5_multi` puts one antenna back; checklist in `docs/AGENT_KT.md` §7.2 item 10).
     - Keep `N3_FAST_GAIN_BENCH` disabled and `shadd16` enabled. The DC tracker is on by default with the shipped hook (`dcfit=1` in `[perf]`); never turn it on with an older `s2_ap_hook.bin` (`docs/ANALOG_RESEARCH.md` §33.7).

## 4. Mandatory End-of-Session Stock Restore & Verification

Even if a test fails mid-run, always stop cleanly and verify stock Digital O4 state before handing back:

```powershell
@'
/system/bin/sh /data/dji/analog/n3_analog_launcher.sh stop
rm -f /data/local/tmp/odji/dvr/*.mp4
grep ' /vendor ' /proc/mounts
echo "glasses=$(getprop init.svc.dji_glasses) prop=$(getprop dji.glasses_service) sock=$(grep -c 0x1c00 /proc/net/unix)"
echo "gfsk=$(getprop init.svc.dji_gfsk_agent) perf=$(getprop init.svc.sys_perf_log) media=$(getprop init.svc.dji_media_server)"
[ -e /data/local/tmp/odji/head_on ] && echo "head_on=THERE: $(cat /data/local/tmp/odji/head_on)" || echo "head_on=gone"
'@ -replace "`r`n", "`n" | & $adb shell sh
```

Confirm before finishing:
- `/vendor` is `ro`
- `sock=1` always, and one of these two:
  - without the **Settings > Analog** menu: `glasses=running`, `prop=1`
  - with the menu: `glasses=stopped`, `prop=0`. The menu's supervisor runs the DJI screen, not `init`. This is normal: do **not** run `setprop dji.glasses_service 1`, it would start a second `dji_glasses`
- `gfsk=running`, `perf=running`, `media=running`
- `/data/local/tmp/odji/head_on` is gone (DJI's orientation stream is off). If it is still there a minute after the stream, don't delete it: the app and the menu know only from this file that the stream may still be on. Restart the goggles with the power button (they refuse `adb reboot`); that ends the stream
- No leftover `.saved` pause markers in `/data/local/tmp/odji/` unless intentional.
