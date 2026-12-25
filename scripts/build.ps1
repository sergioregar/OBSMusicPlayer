$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RootDir "build"
$DistDir = Join-Path $RootDir "dist\obs_music_player"

Push-Location $RootDir
try {
    Write-Host "[1/3] Building Rust core (music_player_core)..."
    & cargo build --release
    if ($LASTEXITCODE -ne 0) { throw "cargo build --release failed" }

    $VsRoot = $null
    $VsWhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $VsWhere) {
        $found = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($found -and (Test-Path (Join-Path $found "VC\Auxiliary\Build\vcvars64.bat"))) {
            $VsRoot = $found.Trim()
        }
    }
    if (-not $VsRoot) {
        foreach ($cand in @(
            "C:\Program Files\Microsoft Visual Studio\18\Community",
            "C:\Program Files\Microsoft Visual Studio\2022\Community",
            "C:\Program Files\Microsoft Visual Studio\2022\Professional",
            "C:\Program Files\Microsoft Visual Studio\2022\Enterprise",
            "C:\Program Files\Microsoft Visual Studio\2022\BuildTools"
        )) {
            if (Test-Path (Join-Path $cand "VC\Auxiliary\Build\vcvars64.bat")) {
                $VsRoot = $cand
                break
            }
        }
    }
    if (-not $VsRoot) { throw "Visual Studio C++ build environment not found." }

    $VcVars = Join-Path $VsRoot "VC\Auxiliary\Build\vcvars64.bat"
    $CmakeExe = Join-Path $VsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    $NinjaExe = Join-Path $VsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    if (-not (Test-Path $CmakeExe)) { $CmakeExe = (Get-Command cmake).Source }
    if (-not (Test-Path $NinjaExe)) { $NinjaExe = (Get-Command ninja -ErrorAction SilentlyContinue).Source }

    Write-Host "[2/3] Compiling OBS 30-33 compatible plugin (obs_music_player.dll against OBS 30.0.0 + Qt 6.5.3)..."
    $PluginSrc = Join-Path $RootDir "plugin"
    $Qt30Dir = (Join-Path $RootDir ".deps\qt6-obs30") -replace '\\', '/'
    $Obs30Dir = (Join-Path $RootDir ".deps\obs-studio-30.0.0") -replace '\\', '/'
    $Cmd = "`"$VcVars`" && `"$CmakeExe`" -S `"$PluginSrc`" -B `"$BuildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$NinjaExe`" -DCMAKE_BUILD_TYPE=Release -DQT6_DIR=`"$Qt30Dir`" -DOBS_HEADERS_DIR=`"$Obs30Dir`" && `"$CmakeExe`" --build `"$BuildDir`""
    & cmd.exe /c $Cmd
    if ($LASTEXITCODE -ne 0) { throw "CMake/Ninja build failed" }

    Write-Host "[3/3] Staging OBS plugin bundle in $DistDir..."
    $BinOut = Join-Path $DistDir "bin\64bit"
    $LocaleOut = Join-Path $DistDir "data\locale"
    New-Item -ItemType Directory -Force -Path $BinOut, $LocaleOut | Out-Null
    Copy-Item -Force (Join-Path $BuildDir "obs_music_player.dll") (Join-Path $BinOut "obs_music_player.dll")
    Copy-Item -Force (Join-Path $RootDir "data\locale\en-US.ini") (Join-Path $LocaleOut "en-US.ini")

    Write-Host "Build succeeded: $(Join-Path $BinOut 'obs_music_player.dll')"
} finally {
    Pop-Location
}
