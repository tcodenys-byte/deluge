# Assemble the Windows package: deluge.exe + emulator core + assets.
# Usage: pwsh scripts/package.ps1 -Exe build\deluge.exe [-Out dist]
param(
    [string]$Exe = "build\deluge.exe",
    [string]$Out = "dist",
    [string]$EmuUrl = "https://github.com/SynthstromAudible/delugemu/releases/download/nightly/DelugEmu-windows-x86_64.zip",
    # The delugemu bundle ships sdl2-compat as SDL2.dll, which needs SDL3.dll at
    # start-up but does not include it ("Failed loading SDL3 library").
    [string]$Sdl3Url = "https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22-win32-x64.zip"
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
if (-not (Test-Path "$pkg\emulator\SDL3.dll")) {
    Invoke-WebRequest -Uri $Sdl3Url -OutFile "$tmp\sdl3.zip" -UseBasicParsing
    Expand-Archive "$tmp\sdl3.zip" -DestinationPath "$tmp\sdl3" -Force
    Copy-Item "$tmp\sdl3\SDL3.dll" "$pkg\emulator\SDL3.dll"
    Copy-Item "$tmp\sdl3\LICENSE.txt" "$pkg\emulator\SDL3-LICENSE.txt"
}
Remove-Item $tmp -Recurse -Force

Copy-Item $Exe "$pkg\deluge.exe"
Copy-Item "$root\assets\panel_black.png" "$pkg\assets\"
Copy-Item "$root\assets\qemu" "$pkg\assets\qemu" -Recurse
Copy-Item "$root\README.md" "$pkg\README.md"
Copy-Item "$root\firmware\README.txt" "$pkg\firmware\README.txt"
Write-Host "package assembled in $pkg"
