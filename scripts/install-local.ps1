param(
    [string]$TargetDir = "C:\ProgramData\obs-studio\plugins\obs_music_player"
)

$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$DistPlugin = Join-Path $RootDir "dist\obs_music_player"
$Dll = Join-Path $DistPlugin "bin\64bit\obs_music_player.dll"

if (-not (Test-Path $Dll)) {
    throw "Missing $Dll. Run .\scripts\build.ps1 first."
}

if (Get-Process -Name "obs64" -ErrorAction SilentlyContinue) {
    throw "OBS Studio (obs64.exe) is currently running. Please close OBS Studio first."
}

New-Item -ItemType Directory -Force -Path (Join-Path $TargetDir "bin\64bit"), (Join-Path $TargetDir "data\locale") | Out-Null
Copy-Item -Force $Dll (Join-Path $TargetDir "bin\64bit\obs_music_player.dll")
Copy-Item -Force (Join-Path $DistPlugin "data\locale\en-US.ini") (Join-Path $TargetDir "data\locale\en-US.ini")

Write-Host "Installed OBS Music Player to: $TargetDir"
