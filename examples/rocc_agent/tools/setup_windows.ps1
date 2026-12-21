# ==============================================================================
# One-Shot Windows Setup, Build, and Test Script for NativeWebRtcClient
# Usage:
#   Set-ExecutionPolicy -Scope Process Bypass
#   .\tools\setup_windows.ps1
# Optional flags:
#   .\tools\setup_windows.ps1 -Generator "Visual Studio 18 2026" -Toolset "v143"
#   .\tools\setup_windows.ps1 -SkipVcpkgInstall
# ==============================================================================
param(
    [string]$VcpkgRoot = "C:\vcpkg",
    [string]$Generator = "",
    [string]$Toolset = "",
    [switch]$EnableUI,
    [switch]$SkipVcpkgInstall,
    [switch]$ForceWebRtcDownload
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$projectRoot = Split-Path -Parent $scriptDir
Set-Location $projectRoot

throw "The Windows ROCC agent build is not yet migrated to the M161 clang-cl/libc++ toolchain and compatible vcpkg triplet. Use the repository-root scripts/build_sdk.ps1 to validate the SDK; do not use this agent setup script until its vcpkg toolchain migration is complete."

Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host " ROCC Native WebRTC - Windows Build and Test Setup" -ForegroundColor Cyan
Write-Host "==========================================================" -ForegroundColor Cyan

function Assert-Tool($name, $hint) {
    if (-not (Get-Command $name -ErrorAction SilentlyContinue)) {
        throw "Required tool '$name' not found in PATH. $hint"
    }
}

function Resolve-CMakeInPath {
    if (Get-Command "cmake" -ErrorAction SilentlyContinue) {
        return
    }
    $candidates = @("$env:ProgramFiles\CMake\bin")
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsPaths = & $vswhere -all -products * -property installationPath
        foreach ($vp in $vsPaths) {
            if ($vp) {
                $candidates += (Join-Path $vp "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin")
            }
        }
    }
    foreach ($dir in $candidates) {
        $cmakeExe = Join-Path $dir "cmake.exe"
        if (Test-Path $cmakeExe) {
            Write-Host "--> Found CMake at $dir (adding to session PATH)" -ForegroundColor Cyan
            $env:PATH = "$dir;$env:PATH"
            return
        }
    }
}

Assert-Tool "git" "Install via: winget install Git.Git"
Resolve-CMakeInPath
Assert-Tool "cmake" "Run from Developer PowerShell for VS, or install via: winget install Kitware.CMake"

# 1. Setup vcpkg + static x64 dependencies
if (-not $SkipVcpkgInstall) {
    if (-not (Test-Path $VcpkgRoot)) {
        Write-Host "--> Cloning vcpkg into $VcpkgRoot..." -ForegroundColor Yellow
        git clone https://github.com/microsoft/vcpkg.git $VcpkgRoot
    }
    $vcpkgExe = Join-Path $VcpkgRoot "vcpkg.exe"
    if (-not (Test-Path $vcpkgExe)) {
        Write-Host "--> Bootstrapping vcpkg..." -ForegroundColor Yellow
        & (Join-Path $VcpkgRoot "bootstrap-vcpkg.bat")
    }
    Write-Host "--> Installing boost-beast (x64-windows); Windows uses built-in WinHTTP for WSS TLS..." -ForegroundColor Yellow
    & $vcpkgExe install boost-beast:x64-windows
    if ($LASTEXITCODE -ne 0) { throw "vcpkg install failed with exit code $LASTEXITCODE" }
}

# Ensure nlohmann/json.hpp is available without requiring vcpkg pkgconf/msys2 downloads
$vcpkgJson = Join-Path $VcpkgRoot "installed\x64-windows\include\nlohmann\json.hpp"
$fallbackJsonDir = Join-Path $projectRoot "third_party\nlohmann\include\nlohmann"
$fallbackJson = Join-Path $fallbackJsonDir "json.hpp"
if (-not (Test-Path $vcpkgJson) -and -not (Test-Path $fallbackJson)) {
    New-Item -ItemType Directory -Force -Path $fallbackJsonDir | Out-Null
    $buildTreeSrc = Join-Path $VcpkgRoot "buildtrees\nlohmann-json\src"
    $cachedJson = $null
    if (Test-Path $buildTreeSrc) {
        $cachedJson = Get-ChildItem -Path $buildTreeSrc -Filter "json.hpp" -Recurse -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "single_include" } |
            Select-Object -First 1
    }
    if ($cachedJson) {
        Write-Host "--> Copying nlohmann/json.hpp from vcpkg buildtrees cache..." -ForegroundColor Yellow
        Copy-Item -Path $cachedJson.FullName -Destination $fallbackJson -Force
    } else {
        Write-Host "--> Downloading header-only nlohmann/json.hpp (v3.12.0)..." -ForegroundColor Yellow
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $jsonUrl = "https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp"
        Invoke-WebRequest -Uri $jsonUrl -OutFile $fallbackJson -UseBasicParsing
    }
}

$toolchainFile = Join-Path $VcpkgRoot "scripts\buildsystems\vcpkg.cmake"
if (-not (Test-Path $toolchainFile)) {
    throw "vcpkg toolchain file not found at $toolchainFile"
}

# 2. Download precompiled WebRTC SDK if missing or mismatched version
$webrtcLib = Join-Path $projectRoot "third_party\webrtc\lib\webrtc.lib"
$versionsFile = Join-Path $projectRoot "third_party\webrtc\VERSIONS"
$versionMatches = (Test-Path $versionsFile) -and [bool](Select-String -Path $versionsFile -Pattern "^WEBRTC_BUILD_VERSION=161\.8219\.0\.0$" -Quiet)
if ($ForceWebRtcDownload -or (-not (Test-Path $webrtcLib)) -or (-not $versionMatches)) {
    Write-Host "--> Setting up precompiled WebRTC SDK (m161.8219.0.0)..." -ForegroundColor Yellow
    & (Join-Path $scriptDir "setup_webrtc.ps1")
} else {
    Write-Host "--> Found existing WebRTC SDK (m161.8219.0.0) at $webrtcLib (skipping download)." -ForegroundColor Green
}

# 3. Auto-detect Visual Studio generator if not specified
if ([string]::IsNullOrWhiteSpace($Generator)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsVersion = & $vswhere -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationVersion
        if ($vsVersion -match "^18\.") {
            $Generator = "Visual Studio 18 2026"
        } elseif ($vsVersion -match "^17\.") {
            $Generator = "Visual Studio 17 2022"
        }
    }
    if ([string]::IsNullOrWhiteSpace($Generator)) {
        $Generator = "Visual Studio 17 2022"
    }
}

Write-Host "--> Using CMake Generator: $Generator" -ForegroundColor Cyan

# 4. Configure, Build (Release), and Run Unit Tests
$enableUiFlag = if ($EnableUI) { "ON" } else { "OFF" }
$cmakeArgs = @(
    "-B", "build",
    "-S", ".",
    "-G", $Generator,
    "-A", "x64",
    "-DCMAKE_TOOLCHAIN_FILE=$toolchainFile",
    "-DVCPKG_TARGET_TRIPLET=x64-windows",
    "-DENABLE_UI=$enableUiFlag"
)
if (-not [string]::IsNullOrWhiteSpace($Toolset)) {
    $cmakeArgs += @("-T", $Toolset)
}

Write-Host "--> Configuring CMake..." -ForegroundColor Yellow
cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) {
    Write-Host "Tip: If using VS 2026 and toolset ABI mismatches webrtc.lib, retry with: -Toolset v143" -ForegroundColor DarkYellow
    throw "CMake configure failed."
}

Write-Host "--> Building Release targets..." -ForegroundColor Yellow
cmake --build build --config Release --parallel
if ($LASTEXITCODE -ne 0) { throw "CMake build failed." }

Write-Host "--> Running RoccUnitTests via CTest..." -ForegroundColor Yellow
ctest --test-dir build -C Release --output-on-failure
if ($LASTEXITCODE -ne 0) { throw "Unit tests failed." }

Write-Host ""
Write-Host "==========================================================" -ForegroundColor Green
Write-Host " Build and Tests Passed!" -ForegroundColor Green
Write-Host " Binary: .\build\Release\NativeWebRtcClient.exe" -ForegroundColor Green
Write-Host ""
Write-Host " Example ROCC run command:" -ForegroundColor Cyan
Write-Host '   .\build\Release\NativeWebRtcClient.exe --token "<NATIVE_TOKEN>" --origin "https://ipl.rnd-radcc-pci.hsp.philips.com" --synthetic --headless'
Write-Host "==========================================================" -ForegroundColor Green
