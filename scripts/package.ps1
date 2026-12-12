# Assemble the Windows package: deluge.exe + emulator core + assets.
# Usage: pwsh scripts/package.ps1 -Exe build\deluge.exe [-Out dist]
param(
    [string]$Exe = "build\deluge.exe",
    [string]$Out = "dist",
    [string]$EmuUrl = "https://github.com/SynthstromAudible/delugemu/releases/download/nightly/DelugEmu-windows-x86_64.zip"
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = Split-Path -Parent $PSScriptRoot
$pkg = Join-Path $Out 'deluge'
if (Test-Path $Out) { Remove-Item $Out -Recurse -Force }
New-Item -ItemType Directory -Force -Path $pkg, "$pkg\assets", "$pkg\firmware", "$pkg\sdcard_rw" | Out-Null

$tmp = Join-Path ([IO.Path]::GetTempPath()) ("deluge-emu-" + [IO.Path]::GetRandomFileName())
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
Invoke-WebRequest -Uri $EmuUrl -OutFile "$tmp\emu.zip" -UseBasicParsing
Expand-Archive "$tmp\emu.zip" -DestinationPath "$tmp\x" -Force
$inner = Get-ChildItem "$tmp\x" -Directory | Select-Object -First 1
Move-Item $inner.FullName "$pkg\emulator"
Remove-Item $tmp -Recurse -Force

Copy-Item $Exe "$pkg\deluge.exe"
Copy-Item "$root\assets\panel_black.png" "$pkg\assets\"
Copy-Item "$root\README.md" "$pkg\README.md"
Copy-Item "$root\firmware\README.txt" "$pkg\firmware\README.txt"
Write-Host "package assembled in $pkg"
