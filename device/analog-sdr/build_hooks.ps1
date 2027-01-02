# SPDX-License-Identifier: GPL-3.0-or-later
# Build the Sparrow2 Cortex-M7 radio hooks (s2_ap_hook.bin, s2_cp_hook_n3.bin) from source.
#
# Output goes to build/hooks/ (gitignored). The shipped device/prebuilt/analog/*.bin
# are NOT touched unless -Install names the hook to ship, e.g. -Install s2_ap_hook.
#
# Provenance note: both shipped hooks come from this script (arm-none-eabi-gcc 14.2):
# s2_ap_hook.bin since 2026-12-16 (docs/ANALOG_RESEARCH.md 33.7), s2_cp_hook_n3.bin since 34.8.
# Before that the CP hook came from an unrecorded command line that no compiler here reproduces.
# Bench-verify a changed hook (n3-analog-bench) before a release.
#
# Install both at once from PowerShell (powershell -File cannot pass a list):
#   ./device/analog-sdr/build_hooks.ps1 -Install s2_ap_hook, s2_cp_hook_n3
#
# -OldQuad builds the AP hook with the 10 MHz QUAD weights of v0.6.2 and v0.6.3 (-DODJI_QUAD_OLD_WEIGHTS) to
# build/hooks/s2_ap_hook_oldquad.bin and nothing else, for comparisons on the bench: with it, no_iq_dc gives the old
# QUAD. -Install refuses to go with it.
#
# -PowerQuad builds it with the antenna weights of v0.7.0 at both bandwidths (-DODJI_QUAD_POWER_WEIGHTS) to
# build/hooks/s2_ap_hook_powerquad.bin and nothing else: the shipped hook in all but the weights, which then do not null
# an interferer. No file on the goggles is needed: the daemon sees that ODJI_CAP_LSCMA is missing. -Install refuses it too.
#
# -TargetN3_1000 builds the AP hook for N3 01.00.1000 (build 32056) and 01.00.1300 (build 38448) to
# build/hooks/s2_ap_hook_n3_1000.bin and nothing else. Its addresses come from OpenDJI; it has no CP hook, so no QUAD, no
# 20 MHz and no gain control, and we have not run it on goggles. No loader of ours takes it (they know 01.00.0900 only): for a
# bench test use OpenDJI's sdr/s2_ap_bringup.py. The words it needs are in device/compatibility.json, firmware_profiles.
#
# Flags follow the AnalG3N/analog-n3 sdr/build.sh hook recipe. The N3 AP hook needs
# -DENABLE_CP_OFFLOAD (CP offload + RFIC gain path) and -I sdr (s2_cp_offload.h).
param(
    [ValidateSet('s2_ap_hook', 's2_cp_hook_n3')]
    [string[]]$Install = @(),
    [switch]$OldQuad,
    [switch]$PowerQuad,
    [switch]$TargetN3_1000
)
$ErrorActionPreference = 'Stop'
if ($OldQuad -and $Install) { throw '-OldQuad is a bench build and cannot be installed over the shipped hooks.' }
if ($PowerQuad -and ($Install -or $OldQuad)) { throw '-PowerQuad is a bench build of its own: no -Install, no -OldQuad.' }
if ($TargetN3_1000 -and ($Install -or $OldQuad -or $PowerQuad)) { throw '-TargetN3_1000 is a bench build of its own: no -Install, no -OldQuad, no -PowerQuad.' }

$gcc = Get-Command 'arm-none-eabi-gcc.exe' -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source
if (-not $gcc) {
    $cand = Get-ChildItem "${env:ProgramFiles(x86)}\Arm GNU Toolchain arm-none-eabi\*\bin\arm-none-eabi-gcc.exe" -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($cand) { $gcc = $cand.FullName }
}
if (-not $gcc) { throw 'arm-none-eabi-gcc not found. Install: winget install Arm.GnuArmEmbeddedToolchain' }
$bin = Split-Path -Parent $gcc
$objcopy = Join-Path $bin 'arm-none-eabi-objcopy.exe'
$nm = Join-Path $bin 'arm-none-eabi-nm.exe'

Push-Location (Join-Path $PSScriptRoot '..\..')
try {
    $d = 'device/analog-sdr'
    $out = 'build/hooks'
    New-Item -ItemType Directory -Force $out | Out-Null
    $common = @('-mcpu=cortex-m7', '-mthumb', '-Os', '-ffreestanding', '-fno-builtin', '-nostdlib',
                '-Wall', '-Wextra', '-Wno-attributes', '-I', "$d/sdr", '-I', $d)

    $hooks = @(
        @{ Name = 's2_ap_hook';    Src = "$d/s2_ap_hook.c";    Ld = "$d/s2_ap_hook.ld";    Extra = @('-DENABLE_CP_OFFLOAD'); Entry = 'odji_omc_hook' },
        @{ Name = 's2_cp_hook_n3'; Src = "$d/s2_cp_hook_n3.c"; Ld = "$d/s2_cp_hook_n3.ld"; Extra = @();                       Entry = $null }
    )
    if ($OldQuad) {
        $hooks = @(
            @{ Name = 's2_ap_hook_oldquad'; Src = "$d/s2_ap_hook.c"; Ld = "$d/s2_ap_hook.ld"; Extra = @('-DENABLE_CP_OFFLOAD', '-DODJI_QUAD_OLD_WEIGHTS'); Entry = 'odji_omc_hook' }
        )
    }
    if ($PowerQuad) {
        $hooks = @(
            @{ Name = 's2_ap_hook_powerquad'; Src = "$d/s2_ap_hook.c"; Ld = "$d/s2_ap_hook.ld"; Extra = @('-DENABLE_CP_OFFLOAD', '-DODJI_QUAD_POWER_WEIGHTS'); Entry = 'odji_omc_hook' }
        )
    }
    if ($TargetN3_1000) {
        $hooks = @(
            @{ Name = 's2_ap_hook_n3_1000'; Src = "$d/s2_ap_hook.c"; Ld = "$d/s2_ap_hook.ld"; Extra = @('-DTARGET_N3_1000'); Entry = 'odji_omc_hook'; RamEnd = 0x611c0000 }
        )
    }
    foreach ($h in $hooks) {
        $elf = "$out/$($h.Name).elf"
        $binf = "$out/$($h.Name).bin"
        & $gcc @common @($h.Extra) -T $h.Ld $h.Src -o $elf
        if ($LASTEXITCODE) { throw "$($h.Name) build failed" }
        & $objcopy -O binary $elf $binf
        if ($LASTEXITCODE) { throw "$($h.Name) objcopy failed" }
        $syms = & $nm $elf
        if (($syms | Select-String -Pattern '__aeabi_' -Quiet)) { throw "$($h.Name) needs libgcc helpers (64-bit division?)" }
        if ($h.Entry -and -not ($syms | Select-String -Pattern " T $($h.Entry)$" -Quiet)) { throw "$($h.Name): entry $($h.Entry) missing" }
        if ($h.RamEnd) {   # the RAM that OpenDJI's linker script reserves on this firmware
            $end = [Convert]::ToInt64((($syms | Select-String -Pattern ' __bss_end$').Line -split ' ')[0], 16)
            if ($end -gt $h.RamEnd) { throw ("{0}: .bss ends at 0x{1:x}, above 0x{2:x}" -f $h.Name, $end, $h.RamEnd) }
        }
        $sha = (Get-FileHash $binf -Algorithm SHA256).Hash.ToLowerInvariant()
        Write-Host ("{0,-22} {1,6} B  {2}" -f "$($h.Name).bin", (Get-Item $binf).Length, $sha)
    }

    if ($OldQuad) {
        Write-Host 'Comparison hook built into build/hooks/ only. device/prebuilt/analog/ unchanged.'
        Write-Host 'The old QUAD needs /data/local/tmp/odji/no_iq_dc too, made before the daemon starts.'
        return
    }
    if ($PowerQuad) {
        Write-Host 'Comparison hook built into build/hooks/ only. device/prebuilt/analog/ unchanged.'
        return
    }
    if ($TargetN3_1000) {
        Write-Host 'Bench hook for N3 01.00.1000 and 01.00.1300 built into build/hooks/ only. device/prebuilt/analog/ unchanged.'
        return
    }
    if (-not $Install) {
        Write-Host 'Built into build/hooks/ only. device/prebuilt/analog/ unchanged (pass -Install <hook> after a bench check).'
        return
    }
    $prebuilt = 'device/prebuilt/analog'
    foreach ($name in $Install) { Copy-Item -LiteralPath "$out/$name.bin" -Destination $prebuilt -Force }
    $manifest = (Resolve-Path "$prebuilt/SHA256SUMS.txt").Path
    $lines = foreach ($line in Get-Content $manifest) {
        $name = ($line -split '\s+')[1]
        "$((Get-FileHash "$prebuilt/$name" -Algorithm SHA256).Hash.ToLowerInvariant())  $name"
    }
    [IO.File]::WriteAllText($manifest, ($lines -join "`n") + "`n", [Text.Encoding]::ASCII)
    Write-Host "Installed $($Install -join ', ') into $prebuilt and refreshed SHA256SUMS.txt"
} finally {
    Pop-Location
}
