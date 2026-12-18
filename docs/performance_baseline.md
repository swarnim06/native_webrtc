# Performance Baseline & Benchmarking (`rocc-webrtc-sdk`)

This document records historical benchmark and soak data captured before the M161 migration. The measurements below are not M161 results: macOS data used M157.8103.4.0 and Windows data used M155.8059.1.0. Re-run the same matrix on M161 before comparing performance.

## 1. Benchmark & Soak Commands

```bash
# 1. Source microbenchmarks + 3-console fan-out + GPU buffer submission + connected 6-PC ROCC transport
./build/macos-release/tests/rocc_media_benchmark

# 2. Configurable 6-PC endurance soak (3 Console + 3 Call PeerConnections)
#    Tiers: smoke (60s), extended (3600s / 1h), prerelease (14400s / 4h), release (28800s / 8h)
./build/macos-release/tests/rocc_6pc_soak --tier smoke --interval-sec 5 --ice-restart-sec 30
./build/macos-release/tests/rocc_6pc_soak --tier extended --console-1080p --max-rss-growth-pct 25
```

```powershell
# Windows x64 Release
.\build\windows-x64-release\tests\Release\rocc_media_benchmark.exe
.\build\windows-x64-release\tests\Release\rocc_6pc_soak.exe --tier smoke --interval-sec 5 --ice-restart-sec 30
```

## 2. Measured Baseline — macOS ARM64 (`m157.8103.4.0`, Release, 18 Dec 2026)

### Source Submission & Zero-Copy Frame Sharing (`rocc_media_benchmark`)
- **Single `VideoSource` (no active sink -> lazy drop)**: `720p`–`2160p` (`BGRA`/`RGBA`/`I420`/`NV12`): `mean = 0.1 us`, `p95 = 0.1 us`, `allocs = 0.0`, `bytes = 0`.
- **Single `VideoSource` (with active local `VideoSink`)**:
  - `1080p NV12`: `mean = 74.6 us`, `p95 = 86.7 us`, `allocs = 2.0`, `bytes = 80`
  - `2160p NV12`: `mean = 459.9 us`, `p95 = 476.8 us`, `allocs = 2.0`, `bytes = 80`
- **3-Console `VideoSource` Fan-Out (`1080p NV12` vs `2160p NV12`)**:
  - `3x 1080p NV12` (`active Copy`): `mean = 261.0 us`, `p95 = 287.2 us`, `allocs = 6.0`, `bytes = 240`
  - `3x 1080p NV12` (`SharedBuf`): `mean = 104.4 us`, `p95 = 108.8 us`, `allocs = 6.0`, `bytes = 312`
  - `3x 2160p NV12` (`active Copy`): `mean = 1450.9 us`, `p95 = 1719.7 us`, `allocs = 6.0`, `bytes = 240`
  - `3x 2160p NV12` (`SharedBuf`): `mean = 525.2 us`, `p95 = 649.0 us`, `allocs = 6.0`, `bytes = 312`
- **macOS `VideoToolbox` GPU `CVPixelBuffer` vs CPU `NV12` -> H264 PC**:
  - `1080p CPU NV12 -> H264 PC`: `mean = 0.4 us`, `p95 = 0.6 us`
  - `1080p GPU CVPixel -> H264 PC`: `mean = 0.5 us`, `p95 = 0.8 us`
  - `2160p CPU NV12 -> H264 PC`: `mean = 0.3 us`, `p95 = 0.5 us`
  - `2160p GPU CVPixel -> H264 PC`: `mean = 0.6 us`, `p95 = 0.8 us`
- **Audio `ExternalPcm` (`48kHz stereo`, unaligned `441` samples)**:
  - No PC: `mean = 0.0 us`, `allocs = 0.0`
  - Active PC: `mean = 0.2 us`, `allocs = 1.1`, `bytes = 15453`

### Connected 6-PC ROCC Transport (`3 Console 1080p@30 + 3 Call 480p+Audio + DataChannels`)
Measured over `1.75s` connected localhost ICE loopback (`Console-1` capped independently to `500 kbps` via `SetEncodingConfig`):
- Process CPU time: `0.76s` (`43.2%` of 1 core), RSS `255 MiB` (startup + warmup delta `+29376 KiB`).
- **`Console-0`**: `enc=49`, `dec=49`, `fps=26.0`, `txB=25304`, `targetKbps=3333`, `dcRx=45`, `rttMs=0.00`, `impl=VideoToolbox`, `hw=1`
- **`Console-1`**: `enc=49`, `dec=49`, `fps=26.0`, `txB=12243`, `targetKbps=416` *(independently capped)*, `dcRx=45`, `rttMs=5.00`, `impl=VideoToolbox`, `hw=1`
- **`Console-2`**: `enc=50`, `dec=50`, `fps=26.0`, `txB=22662`, `targetKbps=4000`, `dcRx=45`, `rttMs=0.00`, `impl=VideoToolbox`, `hw=1`
- **`Call-0..2`**: `enc=16`, `dec=16`, `fps=8.0`, `txB=514`, `targetKbps=193-194`, `audB=9916`, `impl=VideoToolbox`, `hw=1`

### 6-PC Endurance Soak Smoke Check (`rocc_6pc_soak --duration-sec 6`)
- `t=2.0s` (warmup baseline): `rss=86.3 MiB` (`0.0%` growth), `consoleDec=153`, `callDec=156`, `audCb=609`, `dcRx=15`, `iceRestarts=0`, `errs=0`
- `t=4.0s`: `rss=89.8 MiB` (`+4.1%` / `3.5 MiB`), `consoleDec=315`, `callDec=318`, `audCb=1215`, `dcRx=30`, `iceRestarts=1`, `errs=0` (`PASSED`)

## 3. Release Qualification Status Notes
- Windows x64 EC2 (`t3.large`, no hardware GPU encoder) previously verified `rocc_media_benchmark` submission/fan-out microbenchmarks (`m155.8059.1.0`), `MediaFoundation-SW`, and `RoccUnitTests`; extended 1h–8h soak tiers (`rocc_6pc_soak --tier extended|prerelease|release`) and Windows connected 6-PC + hardware GPU encoder runs require dedicated target hardware / release-qualification runs using the commands in Section 1.
