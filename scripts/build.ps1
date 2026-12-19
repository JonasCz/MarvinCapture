<#
.SYNOPSIS
  Builds everything and assembles a runnable output in build\windows-<arch>\dist
  (windows-x86_64 or windows-arm64).

.DESCRIPTION
  1. (first time only) builds the minimal static FFmpeg into third_party\.
  2. Configures and builds the native core (marvin-core.dll, MarvinCaptureCLI, MarvinFpgaTool)
     with MSYS2 (x64: UCRT64 gcc, arm64: CLANGARM64 clang) into
     build\windows-<arch>\core, and runs the ctest suite.
  3. Builds the WinUI 3 app against that core (intermediates in
     build\windows-<arch>\gui). Release uses dotnet publish (trimmed, ReadyToRun,
     without the debugger DLLs and WinUI's non-English resources; see
     docs\windows-size.md), Debug a plain dotnet build.
  4. Assembles build\windows-<arch>\dist (emptied first):

       MarvinCaptureGUI.exe       the GUI
       MarvinCaptureCLI.exe       the command-line program
       MarvinFpgaTool.exe         developer tool for our own FPGA images (docs\fpga-tool.md)
       marvin-core.dll            the core library (+ libusb-1.0.dll,
                                  libwinpthread-1.dll)
       firmware\                  our FPGA images (the built ones of scripts/app-images.sh;
                                  the .rbf files are Quartus outputs, not in git)

  Build output is per platform (build\<os>-<arch>\), so a macOS or Linux build
  (scripts/build.sh) can live in the same tree.

  Requires MSYS2 (x64: UCRT64 gcc, cmake, ninja, libusb, pkgconf, nasm, make,
  diffutils; arm64: the same from CLANGARM64 with clang instead of gcc and no nasm)
  and the .NET 10 SDK. See docs\building.md.

.PARAMETER Config     Release (default) or Debug.
.PARAMETER SkipTests  Don't run ctest.
.PARAMETER SkipGui    Build the native core and CLI only.
.PARAMETER Clean      Delete build\windows-<arch>\ first (other platforms' output is kept).
.PARAMETER NoSourceImages  The core does not look for FPGA images in the source tree
                      (PIN_IMAGES_FROM_SOURCE=OFF; package-windows.ps1 passes it).
.PARAMETER Arch       x64 or arm64 (default: this machine's).
.PARAMETER Msys2      MSYS2 root (default C:\msys64).
#>
[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')] [string]$Config = 'Release',
    [switch]$SkipTests,
    [switch]$SkipGui,
    [switch]$Clean,
    [switch]$NoSourceImages,
    [string]$Msys2 = 'C:\msys64',
    [ValidateSet('x64', 'arm64')] [string]$Arch = $(if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'arm64' } else { 'x64' })
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
# x64: MSYS2 UCRT64 (gcc); arm64: CLANGARM64 (clang, MSYS2 has no gcc for Windows on Arm)
if ($Arch -eq 'arm64') {
    $platform = 'windows-arm64'; $msysEnv = 'clangarm64'; $msystem = 'CLANGARM64'; $cc = 'clang'; $dotnetPlatform = 'ARM64'
} else {
    $platform = 'windows-x86_64'; $msysEnv = 'ucrt64'; $msystem = 'UCRT64'; $cc = 'gcc'; $dotnetPlatform = 'x64'
}
# per-platform output dir, named like third_party\ffmpeg-windows-x86_64
$build = Join-Path $root "build\$platform"
$core = Join-Path $build 'core'
$dist = Join-Path $build 'dist'

function Step($msg) { Write-Host "`n== $msg" -ForegroundColor Cyan }
function Run {
    # Run a native command, stop on a non-zero exit code.
    param([string]$Exe, [string[]]$Arguments)
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Exe failed with exit code $LASTEXITCODE" }
}

# Our FPGA images: the PowerShell side of scripts/app-images.sh (keep the two in step). The names
# are the APP_IMAGES="..." line of that script, the path of each its entry in the hash manifest
# src\core\pin_images_manifest.c (`{ "name", PIN_IMAGE_FPGA, ..., "fpga/.../x.rbf", ...`). The
# .rbf files are Quartus outputs and not in git: an image missing from the manifest or not built
# gives a warning, never an error. Copies each built one into $Dest (created, emptied first).
function Copy-AppImages([string]$Root, [string]$Dest) {
    $script = Join-Path $Root 'scripts\app-images.sh'
    $manifest = Join-Path $Root 'src\core\pin_images_manifest.c'
    if (Test-Path $Dest) { Remove-Item -Recurse -Force $Dest }
    New-Item -ItemType Directory -Force $Dest | Out-Null
    $line = Get-Content $script | Where-Object { $_ -match '^APP_IMAGES="([^"]*)"' } | Select-Object -First 1
    if (-not $line -or $line -notmatch '^APP_IMAGES="([^"]*)"') {
        Write-Warning "no APP_IMAGES line in $script`: no FPGA images copied"
        return
    }
    $names = $Matches[1] -split '\s+' | Where-Object { $_ -ne '' }
    if (-not (Test-Path $manifest)) {
        Write-Warning "$manifest not found: no FPGA images copied"
        return
    }
    $entries = @{}
    foreach ($l in Get-Content $manifest) {
        if ($l -match '^\s*\{\s*"([^"]*)",\s*PIN_IMAGE_FPGA,[^"]*"([^"]*)"') {
            if (-not $entries.ContainsKey($Matches[1])) { $entries[$Matches[1]] = $Matches[2] }
        }
    }
    foreach ($n in $names) {
        if (-not $entries.ContainsKey($n)) {
            Write-Warning "FPGA image '$n' is not in the manifest: not shipped"
            continue
        }
        $src = Join-Path $Root ($entries[$n] -replace '/', '\')
        if (-not (Test-Path $src)) {
            Write-Warning "FPGA image '$n' is not built ($($entries[$n]); fpga/<image>/build.sh builds it)"
            continue
        }
        Copy-Item $src $Dest -Force
    }
}

$ucrt = Join-Path $Msys2 "$msysEnv\bin"
if (-not (Test-Path (Join-Path $ucrt "$cc.exe"))) {
    throw "MSYS2 $msystem $cc not found in $ucrt (use -Msys2 <root>; see docs\building.md)"
}
$env:PATH = "$ucrt;$env:PATH"
$env:CC = $cc

if ($Clean -and (Test-Path $build)) {
    Step "Cleaning build\$platform\"
    Remove-Item -Recurse -Force $build
}

# --- 1. FFmpeg ---------------------------------------------------------------
$ffPrefix = Join-Path $root "third_party\ffmpeg-$platform"
$ffmpeg = Join-Path $ffPrefix 'lib\pkgconfig'
# rebuilt when scripts\build-ffmpeg.sh changed since the installed build (a component was added)
$ffStamp = Join-Path $ffPrefix 'build-script.sha256'
$ffHash = (Get-FileHash (Join-Path $root 'scripts\build-ffmpeg.sh') -Algorithm SHA256).Hash.ToLower()
$ffStale = (Test-Path $ffmpeg) -and -not ((Test-Path $ffStamp) -and ((Get-Content $ffStamp -Raw).Trim() -eq $ffHash))
if ($ffStale -or -not (Test-Path $ffmpeg)) {
    Step 'Building the minimal static FFmpeg (first time, or build-ffmpeg.sh changed)'
    $sh = Join-Path $Msys2 'usr\bin\bash.exe'
    $env:MSYSTEM = $msystem
    $env:CHERE_INVOKING = '1'
    Run $sh @('-lc', 'scripts/build-ffmpeg.sh')
}

# --- 2. Native core, CLIs, tests -----------------------------------------------
Step "Configuring the native core ($Config)"
# PIN_FFMPEG_PREFIX: CMake's processor detection is unreliable under MSYS2 (see src\sinks\CMakeLists.txt)
# (the compiler comes from $env:CC, set above)
# PIN_IMAGES_FROM_SOURCE always explicit: a package build (OFF) must not stick to the next dev build
$sourceImages = if ($NoSourceImages) { 'OFF' } else { 'ON' }
Run cmake @('-G', 'Ninja', '-S', $root, '-B', $core, "-DCMAKE_BUILD_TYPE=$Config",
            "-DPIN_FFMPEG_PREFIX=$($ffPrefix -replace '\\', '/')", "-DPIN_IMAGES_FROM_SOURCE=$sourceImages")
Step 'Building the native core'
Run cmake @('--build', $core)

if (-not $SkipTests) {
    Step 'Running tests'
    Run ctest @('--test-dir', $core, '--output-on-failure')
}

# --- 3. Assemble build\windows-<arch>\dist -------------------------------------
Step "Assembling build\$platform\dist"
# MarvinCaptureCLI.exe goes next to the GUI: they share marvin-core.dll and firmware\
# (the GUI build below copies the same files again).
# Start from an empty dist\: the installer packs everything in it, so files from an older
# build (e.g. DLLs that are no longer published) must not survive.
if (Test-Path $dist) { Remove-Item -Recurse -Force $dist }
New-Item -ItemType Directory -Force $dist | Out-Null
Copy-Item (Join-Path $core 'MarvinCaptureCLI.exe') $dist -Force
Copy-Item (Join-Path $core 'MarvinFpgaTool.exe') $dist -Force     # developer tool for own FPGA images (docs\fpga-tool.md)
Copy-Item (Join-Path $core 'marvin-core.dll') $dist -Force
# The software video decoder, one DLL per CPU level (x86-64-v3 / v2); only built when rustup with a
# nightly toolchain and the x86_64-pc-windows-gnu target is there (CMake option PIN_BUILD_DECODER).
$decoderDlls = Get-ChildItem -Path $core -Filter 'marvindecode-*.dll' -ErrorAction SilentlyContinue
if ($decoderDlls) {
    $decoderDlls | ForEach-Object { Copy-Item $_.FullName $dist -Force }
} else {
    Write-Host "note: no software decoder DLL (rustup / nightly / x86_64-pc-windows-gnu missing?); the Software decoder choice will say so"
}
Copy-Item (Join-Path $core 'libusb-1.0.dll') $dist -Force
Copy-Item (Join-Path $ucrt 'libwinpthread-1.dll') $dist -Force
# The CLI needs the DLLs copied above to start, so its help text is read only now.
# The help text lives in src\engine\pin_script.c; docs\cli.md is generated from docs\cli.md.template.
$helpLines = & (Join-Path $dist 'MarvinCaptureCLI.exe') --help-text
if ($LASTEXITCODE -ne 0 -or -not $helpLines) { throw "MarvinCaptureCLI.exe --help-text failed (exit code $LASTEXITCODE); docs\cli.md left as it was" }
$helpText = $helpLines -join "`n"
$tmpl = [IO.File]::ReadAllText((Join-Path $root 'docs\cli.md.template'))
$new = $tmpl.Replace('@CLI_HELP@', "``````text`n$helpText`n``````")
$helpDoc = Join-Path $root 'docs\cli.md'
if (-not (Test-Path $helpDoc) -or [IO.File]::ReadAllText($helpDoc) -ne $new) { [IO.File]::WriteAllText($helpDoc, $new) }
Copy-AppImages $root (Join-Path $dist 'firmware')

# --- 4. GUI --------------------------------------------------------------------
if (-not $SkipGui) {
    $proj = Join-Path $root 'gui\windows\MarvinCaptureGUI\MarvinCaptureGUI.csproj'
    if ($Config -eq 'Release') {
        # publish, not build: trimming, ReadyToRun and the pruning of debug DLLs and WinUI
        # languages only happen on publish (see the csproj and docs\windows-size.md)
        Step 'Publishing the GUI (trimmed, ReadyToRun)'
        Run dotnet @('publish', $proj, '-c', $Config, "-p:Platform=$dotnetPlatform",
                     "-p:PinnacleCoreDir=$core", "-p:PinnacleRuntimeDllDir=$ucrt", '-o', "$dist\")
    } else {
        Step 'Building the GUI'
        Run dotnet @('build', $proj, '-c', $Config, "-p:Platform=$dotnetPlatform",
                     "-p:PinnacleCoreDir=$core", "-p:PinnacleRuntimeDllDir=$ucrt", "-p:OutDir=$dist\")
    }
}

# --- Check ---------------------------------------------------------------------
Step "Checking build\$platform\dist"
# (the FPGA images are not checked: Copy-AppImages has warned about any that are not built)
$expect = @('MarvinCaptureCLI.exe', 'MarvinFpgaTool.exe', 'marvin-core.dll', 'libusb-1.0.dll', 'libwinpthread-1.dll',
            'firmware')
if (-not $SkipGui) {
    # the .pri holds the compiled XAML: without it the GUI exits at start without a window
    $expect += 'MarvinCaptureGUI.exe', 'MarvinCaptureGUI.pri'
}
$missing = $expect | Where-Object { -not (Test-Path (Join-Path $dist $_)) }
if ($missing) { throw "missing from build\$platform\dist: $($missing -join ', ')" }

Write-Host "`nDone: $dist" -ForegroundColor Green
