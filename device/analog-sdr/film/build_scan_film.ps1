# SPDX-License-Identifier: GPL-3.0-or-later
# The bench tool n3_scan_film, to build/: never part of the bundle. build_userspace.ps1 would take a script from the folder above.
param([string]$Ndk = "$env:USERPROFILE\AppData\Local\Android\Sdk\ndk\26.1.10909125")
$ErrorActionPreference = 'Stop'
$bin = Join-Path $Ndk 'toolchains\llvm\prebuilt\windows-x86_64\bin'
Push-Location (Join-Path $PSScriptRoot '..\..\..')
try {
    New-Item -ItemType Directory -Force build | Out-Null
    & "$bin\aarch64-linux-android28-clang.cmd" -O2 -Wall -Wextra -Wno-unused-function -o build/n3_scan_film device/analog-sdr/film/n3_scan_film.c -ldl -lm
    if ($LASTEXITCODE) { throw 'n3_scan_film build failed' }
    Get-Item build/n3_scan_film
} finally { Pop-Location }
