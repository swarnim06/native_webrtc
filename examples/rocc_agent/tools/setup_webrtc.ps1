# ==============================================================================
# Setup Precompiled WebRTC SDK for Windows x86_64 (e.g. AWS EC2)
# ==============================================================================
$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$projectRoot = Split-Path -Parent $scriptDir
$targetDir = Join-Path $projectRoot "third_party\webrtc"
$thirdPartyDir = Join-Path $projectRoot "third_party"

$webrtcRelease = "m161.8219.0.0"
$archiveName = "webrtc.windows_x86_64.zip"
$downloadUrl = "https://github.com/shiguredo-webrtc-build/webrtc-build/releases/download/$webrtcRelease/$archiveName"

Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host " Setting up WebRTC SDK ($webrtcRelease) for Windows x86_64" -ForegroundColor Cyan
Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host "Target Directory: $targetDir"
Write-Host "Downloading from: $downloadUrl"

if (-not (Test-Path $thirdPartyDir)) {
    New-Item -ItemType Directory -Path $thirdPartyDir | Out-Null
}

$tempZip = Join-Path $env:TEMP $archiveName
Write-Host "--> Downloading $archiveName to $tempZip..." -ForegroundColor Yellow
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
Invoke-WebRequest -Uri $downloadUrl -OutFile $tempZip -UseBasicParsing
$expectedSha256 = "213324fe085b06c3a278d427a16a8e86ce5374924fc137f80753d054f191ed8e"
$actualSha256 = (Get-FileHash -Path $tempZip -Algorithm SHA256).Hash.ToLowerInvariant()
if ($actualSha256 -ne $expectedSha256) { throw "SHA-256 mismatch: expected=$expectedSha256 actual=$actualSha256" }

Write-Host "--> Extracting into $thirdPartyDir..." -ForegroundColor Yellow
if (Test-Path $targetDir) {
    $fullTarget = (Resolve-Path $targetDir).Path
    cmd.exe /c "rmdir /s /q `"\\?\$fullTarget`"" 2>$null
    if (Test-Path $targetDir) {
        Remove-Item -Recurse -Force $targetDir
    }
}

$tarCmd = Get-Command "tar.exe" -ErrorAction SilentlyContinue
if ($tarCmd) {
    & $tarCmd.Source -xf $tempZip -C $thirdPartyDir
    if ($LASTEXITCODE -ne 0) {
        throw "tar.exe failed to extract $tempZip (exit code $LASTEXITCODE)"
    }
} else {
    Expand-Archive -Path $tempZip -DestinationPath $thirdPartyDir -Force
}
Remove-Item -Force $tempZip

Write-Host "==========================================================" -ForegroundColor Green
Write-Host " WebRTC SDK Setup Complete for Windows!" -ForegroundColor Green
Write-Host " Next step: build the project with:" -ForegroundColor Green
Write-Host "   mkdir build; cd build"
Write-Host "   cmake .. -G `"Visual Studio 17 2022`" -A x64 -DCMAKE_TOOLCHAIN_FILE=`"C:/vcpkg/scripts/buildsystems/vcpkg.cmake`""
Write-Host "   cmake --build . --config Release"
Write-Host "==========================================================" -ForegroundColor Green
