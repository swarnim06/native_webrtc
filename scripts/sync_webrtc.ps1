# ==============================================================================
# Downloads pinned prebuilt libwebrtc (Shiguredo m155.8059.1.0) for Windows x64.
# ==============================================================================
param(
    [switch]$Force
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$rootDir = Split-Path -Parent $scriptDir
$thirdPartyDir = Join-Path $rootDir "third_party"
$targetDir = Join-Path $thirdPartyDir "webrtc"
$webrtcLib = Join-Path $targetDir "lib\webrtc.lib"
$versionsFile = Join-Path $targetDir "VERSIONS"

$expectedBuildVersion = "155.8059.1.0"
$releaseTag = "m$expectedBuildVersion"
$archiveName = "webrtc.windows_x86_64.zip"

$versionMatches = $false
if (Test-Path $versionsFile) {
    $versionMatches = [bool](Select-String -Path $versionsFile -Pattern "^WEBRTC_BUILD_VERSION=$([regex]::Escape($expectedBuildVersion))$" -Quiet)
}

if ((-not $Force) -and (Test-Path $webrtcLib) -and $versionMatches) {
    Write-Host "Found libwebrtc ($releaseTag) at $webrtcLib (use -Force to re-download)." -ForegroundColor Green
    exit 0
}

if ((Test-Path $targetDir) -and (-not $versionMatches)) {
    Write-Host "Existing libwebrtc does not match $releaseTag; replacing with $releaseTag..." -ForegroundColor Yellow
}

$url = "https://github.com/shiguredo-webrtc-build/webrtc-build/releases/download/$releaseTag/$archiveName"

Write-Host "Downloading $url -> $targetDir" -ForegroundColor Cyan
New-Item -ItemType Directory -Force -Path $thirdPartyDir | Out-Null

$tempZip = Join-Path $env:TEMP $archiveName
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
Invoke-WebRequest -Uri $url -OutFile $tempZip -UseBasicParsing

if (Test-Path $targetDir) {
    Remove-Item -Recurse -Force $targetDir
}

Expand-Archive -Path $tempZip -DestinationPath $thirdPartyDir -Force
Remove-Item -Force $tempZip

if (-not (Test-Path $webrtcLib)) {
    throw "Extraction finished, but $webrtcLib was not found."
}

Write-Host "Installed libwebrtc ($releaseTag) in $targetDir" -ForegroundColor Green
