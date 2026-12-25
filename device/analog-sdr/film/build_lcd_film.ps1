# SPDX-License-Identifier: GPL-3.0-or-later
# The bench tools n3_lcd_film and n3_scan_film, to build/: never part of the bundle. build_userspace.ps1 would take a script from the folder above.
param([string]$Ndk = "$env:USERPROFILE\AppData\Local\Android\Sdk\ndk\26.1.10909125")
$ErrorActionPreference = 'Stop'
$bin = Join-Path $Ndk 'toolchains\llvm\prebuilt\windows-x86_64\bin'
Push-Location (Join-Path $PSScriptRoot '..\..\..')
try {
    New-Item -ItemType Directory -Force build | Out-Null
    foreach ($name in 'n3_lcd_film', 'n3_scan_film') {
        & "$bin\aarch64-linux-android28-clang.cmd" -O2 -Wall -Wextra -Wno-unused-function -o build/$name device/analog-sdr/film/$name.c -ldl -lm
        if ($LASTEXITCODE) { throw "$name build failed" }
        Get-Item build/$name
    }
} finally { Pop-Location }
