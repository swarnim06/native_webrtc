# ==============================================================================
# Downloads pinned prebuilt libwebrtc (Shiguredo m157.8103.4.0) for Windows x64.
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

if ((-not $Force) -and (Test-Path $webrtcLib)) {
    Write-Host "Found existing libwebrtc at $webrtcLib (use -Force to re-download)." -ForegroundColor Green
    exit 0
}

$releaseTag = "m157.8103.4.0"
$archiveName = "webrtc.windows_x86_64.zip"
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
