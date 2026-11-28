# ==============================================================================
# One-Shot Windows Setup, Build & Test Script for NativeWebRtcClient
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

Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host " ROCC Native WebRTC — Windows Build & Test Setup" -ForegroundColor Cyan
Write-Host "==========================================================" -ForegroundColor Cyan

function Assert-Tool($name, $hint) {
    if (-not (Get-Command $name -ErrorAction SilentlyContinue)) {
        throw "Required tool '$name' not found in PATH. $hint"
    }
}

Assert-Tool "git" "Install via: winget install Git.Git"
Assert-Tool "cmake" "Install CMake or Visual Studio C++ workload."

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
    Write-Host "--> Installing boost-beast, nlohmann-json, openssl (x64-windows-static)..." -ForegroundColor Yellow
    & $vcpkgExe install boost-beast:x64-windows-static nlohmann-json:x64-windows-static openssl:x64-windows-static
    if ($LASTEXITCODE -ne 0) { throw "vcpkg install failed with exit code $LASTEXITCODE" }
}

$toolchainFile = Join-Path $VcpkgRoot "scripts\buildsystems\vcpkg.cmake"
if (-not (Test-Path $toolchainFile)) {
    throw "vcpkg toolchain file not found at $toolchainFile"
}

# 2. Download precompiled WebRTC SDK if missing
$webrtcLib = Join-Path $projectRoot "third_party\webrtc\lib\webrtc.lib"
if ($ForceWebRtcDownload -or (-not (Test-Path $webrtcLib))) {
    Write-Host "--> Setting up precompiled WebRTC SDK..." -ForegroundColor Yellow
    & (Join-Path $scriptDir "setup_webrtc.ps1")
} else {
    Write-Host "--> Found existing WebRTC SDK at $webrtcLib (skipping download)." -ForegroundColor Green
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

# 4. Configure, Build (Release) & Run Unit Tests
$enableUiFlag = if ($EnableUI) { "ON" } else { "OFF" }
$cmakeArgs = @(
    "-B", "build",
    "-S", ".",
    "-G", $Generator,
    "-A", "x64",
    "-DCMAKE_TOOLCHAIN_FILE=$toolchainFile",
    "-DVCPKG_TARGET_TRIPLET=x64-windows-static",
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
Write-Host " Build & Tests Passed!" -ForegroundColor Green
Write-Host " Binary: .\build\Release\NativeWebRtcClient.exe" -ForegroundColor Green
Write-Host ""
Write-Host " Example local test command:" -ForegroundColor Cyan
Write-Host "   .\build\Release\NativeWebRtcClient.exe --token `"<TOKEN>`" --room `"<ROOM_ID>`" --host <SERVER_IP> --port 8480 --path `"/philips/rocc/mediaService/signaling`" --no-tls --synthetic --headless"
Write-Host "==========================================================" -ForegroundColor Green

