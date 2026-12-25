$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$DistDll = Join-Path $RootDir "dist\obs_music_player\bin\64bit\obs_music_player.dll"
$IssFile = Join-Path $PSScriptRoot "installer.iss"
$CargoToml = Join-Path $RootDir "Cargo.toml"

if (!(Test-Path $DistDll)) {
    throw "Missing built plugin at $DistDll. Run .\scripts\build.ps1 first."
}

$versionMatch = Select-String -Path $CargoToml -Pattern '^\s*version\s*=\s*"([^"]+)"' | Select-Object -First 1
$AppVersion = if ($versionMatch) { $versionMatch.Matches[0].Groups[1].Value } else { "0.1.0" }

$IsccCandidates = @(
    (Join-Path $RootDir ".deps\inno-setup\ISCC.exe"),
    "C:\Program Files (x86)\Inno Setup 6\ISCC.exe",
    "C:\Program Files\Inno Setup 6\ISCC.exe",
    "C:\Program Files\Inno Setup 7\ISCC.exe",
    (Join-Path $env:LOCALAPPDATA "Programs\Inno Setup 6\ISCC.exe")
)

$Iscc = $null
foreach ($c in $IsccCandidates) {
    if (Test-Path $c) {
        $Iscc = $c
        break
    }
}
if (!$Iscc) {
    $cmd = Get-Command iscc -ErrorAction SilentlyContinue
    if ($cmd) { $Iscc = $cmd.Source }
}
if (!$Iscc) {
    throw "Inno Setup compiler (ISCC.exe) not found."
}

Write-Host "Building OBS Music Player $AppVersion Windows Installer via $Iscc..."
& $Iscc "/DMyAppVersion=$AppVersion" $IssFile
if ($LASTEXITCODE -ne 0) {
    throw "ISCC failed with exit code $LASTEXITCODE"
}

$SetupExe = Join-Path $RootDir "dist\OBSMusicPlayer-$AppVersion-OBS30-33-Setup.exe"
if (!(Test-Path $SetupExe)) {
    throw "Expected installer output not found: $SetupExe"
}

Write-Host "Installer ready: $SetupExe ($((Get-Item $SetupExe).Length) bytes)"
