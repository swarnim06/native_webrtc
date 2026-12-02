# ==============================================================================
# One-shot Windows x64 build and test script for rocc-webrtc-sdk.
# Usage:
#   Set-ExecutionPolicy -Scope Process Bypass
#   .\scripts\build_sdk.ps1
# Optional:
#   .\scripts\build_sdk.ps1 -WithExamples
# ==============================================================================
param(
    [switch]$WithExamples,
    [switch]$ForceWebRtcDownload
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$rootDir = Split-Path -Parent $scriptDir
Set-Location $rootDir

if (-not (Get-Command "cmake" -ErrorAction SilentlyContinue)) {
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
        if (Test-Path (Join-Path $dir "cmake.exe")) {
            $env:PATH = "$dir;$env:PATH"
            break
        }
    }
}

if (-not (Get-Command "cmake" -ErrorAction SilentlyContinue)) {
    throw "CMake not found in PATH. Run from Developer PowerShell for Visual Studio or install CMake."
}

$versionsFile = Join-Path $rootDir "third_party\webrtc\VERSIONS"
$expectedVersion = "WEBRTC_BUILD_VERSION=155.8059.1.0"
$hadExpectedVersion = (Test-Path $versionsFile) -and [bool](Select-String -Path $versionsFile -Pattern "^$([regex]::Escape($expectedVersion))$" -Quiet)

& (Join-Path $scriptDir "sync_webrtc.ps1") -Force:$ForceWebRtcDownload

$windowsBuildDir = Join-Path $rootDir "build\windows-x64-release"
if ((-not $hadExpectedVersion) -and (Test-Path $windowsBuildDir)) {
    Write-Host "Clearing stale build/windows-x64-release after libwebrtc update..." -ForegroundColor Yellow
    Remove-Item -Recurse -Force $windowsBuildDir
}

$examplesFlag = if ($WithExamples) { "ON" } else { "OFF" }
cmake --preset windows-x64-release "-DROCC_BUILD_EXAMPLES=$examplesFlag"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed." }

cmake --build --preset windows-x64-release --parallel
if ($LASTEXITCODE -ne 0) { throw "CMake build failed." }

ctest --preset windows-x64-release
if ($LASTEXITCODE -ne 0) { throw "CTest failed." }

Write-Host "rocc-webrtc-sdk Windows x64 build and tests succeeded!" -ForegroundColor Green
