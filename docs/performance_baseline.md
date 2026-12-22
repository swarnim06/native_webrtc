# Performance Baseline & Benchmarking (`rocc-webrtc-sdk`)

This document records verified benchmark and soak results for `libwebrtc M161.8219.0.0` (Windows x64 & macOS ARM64), alongside the historical pre-M161 baseline (`M157.8103.4.0` macOS / `M155.8059.1.0` Windows).

## 1. Benchmark & Soak Commands

```bash
# 1. Source microbenchmarks + 3-console fan-out + GPU buffer submission + connected 6-PC ROCC transport
./build/macos-release/tests/rocc_media_benchmark

# 2. Codec qualification matrix
./build/macos-release/tests/rocc_media_benchmark --matrix --codec H264 --case 1080p30 --repeats 3 --duration-ms 1500

# 3. Configurable 6-PC endurance soak (3 Console + 3 Call PeerConnections)
#    Tiers: smoke (60s), extended (3600s / 1h), prerelease (14400s / 4h), release (28800s / 8h)
./build/macos-release/tests/rocc_6pc_soak --tier smoke --interval-sec 5 --ice-restart-sec 30
./build/macos-release/tests/rocc_6pc_soak --tier extended --console-1080p --max-rss-growth-pct 25
```

```powershell
# Windows x64 Release (Ninja + clang-cl + Chromium libc++ for M161)
.\build\windows-x64-release\tests\rocc_media_benchmark.exe --matrix --codec H264 --case 720p30 --repeats 3 --duration-ms 1500
.\build\windows-x64-release\tests\rocc_media_benchmark.exe --matrix --codec H264 --case 1080p30 --repeats 3 --duration-ms 1500
.\build\windows-x64-release\tests\rocc_6pc_soak.exe --tier smoke --interval-sec 5 --ice-restart-sec 30
```

## 2. Measured M161.8219.0.0 Results (21 Dec 2026)

### macOS ARM64 (`AppleClang 21`, VideoToolbox HW)
- **Phase 1 (decoder H.264 Level 5.2 parity):**
  - `H264 1080p30` (6-PC, 1s): Console switched from `H265` (`codecMatch=NO`, `dec=5–27/26–27`, `encAvgMs=15.4–16.3 ms`, CPU `45.4%`) to **`H264` (`codecMatch=yes`, `dec=31/31`, `encAvgMs=12.4–12.9 ms`, CPU `37.0%`)**.
  - `H264 1080p60` (6-PC, 1s): Console switched from `H265` (`codecMatch=NO`, `dec=8–56/56`, `decAvgMs=4.4–18.0 ms`, CPU `57.8%`, tick mean `2088 us`) to **`H264` (`codecMatch=yes`, `dec=60/60`, `decAvgMs=2.2–2.4 ms`, CPU `44.5%`, tick mean `1256 us`)**.
- **Phase 2 (`SdkVideoFramePool` 192 MiB total cap + best-fit, BGRA pool, `libyuv::CopyPlane`):**
  - `1080p NV12 + local sink`: `378.0 us` → **`92.9 us`** (`−75%`)
  - `1080p I420 + local sink`: `477.1 us` → **`115.7 us`** (`−76%`)
  - `3x 1080p NV12 fanout (active Copy)`: `376.6 us` → **`290.4 us`** (`−23%`)
  - `3x 2160p NV12 fanout (active Copy)`: `1818.6 us` → **`1463.2 us`** (`−20%`)
  - `3x 2160p NV12 fanout (SharedBuf)`: `802.7 us` → **`538.6 us`** (`−33%`)
  - `3x 1080p / 2160p GPU CVPixelBuffer + CPU sink`: `427.8 / 2039.6 us` → **`389.7 / 1829.5 us`** (`−9% / −10%`)
  - `6-PC connected (1080p@30)`: RSS `254 MiB` → **`186 MiB`** (`−68 MiB`), allocs/tick `1644.0` → **`1595.7`**, bytes/tick `818,161` → **`803,700`**.
- **720p30 codec matrix (`M161`, 1s, 6-PC):**
  - `H264` (VideoToolbox HW): `0.4` cores, `66.4 MB` RSS, `codecMatch=yes`
  - `H265` (VideoToolbox HW): `0.4` cores, `70.5 MB` RSS, `codecMatch=yes`
  - `VP8` (`libvpx` SW): `0.9` cores, `133.4 MB` RSS, `codecMatch=yes`
  - `VP9` (`libvpx` SW): `0.9` cores, `294.1 MB` RSS, `codecMatch=yes`
  - `AV1` (`libaom`/`dav1d` SW): `0.8` cores, `405.3 MB` RSS, `codecMatch=yes`

### Windows x64 (`clang-cl 24.0.0` + Chromium `libc++`, EC2 `t3.large`, 2 vCPU, no GPU)
- **Phase 3 (`MF_LOW_LATENCY`, MF sample pooling, keyframe single-copy, `ICodecAPI` diagnostics):**
  - `H264 720p30` (3 repeats, 1.5s): Console `encAvgMs` `131.1–131.9 ms` → **`9.5–15.1 ms`**, Call `encAvgMs` `409.5–409.8 ms` → **`1.8–11.9 ms`**, Console `decAvgMs` `9.8–10.6 ms` → **`4.8–6.9 ms`**, peak RSS `322 MiB` → **`198 MiB` (−39%)**, CPU `105.1%` → **`63.5–90.8%`**.
  - `H264 1080p30` (3 repeats, 1.5s): Console `encAvgMs` `198.5–199.7 ms` → **`17.7–27.3 ms`**, Call `encAvgMs` `615.8–616.3 ms` → **`8.9–68.2 ms`**, Console `decAvgMs` `18.8–20.2 ms` → **`10.2–14.5 ms`**, peak RSS `556 MiB` → **`339–342 MiB` (−39%)**, CPU `142.1%` → **`120.9–132.9%`**.
  - All 36 PC runs: `MediaFoundation-SW`, `encHw=0`, `decCodec=H264`, `codecMatch=yes`, `decDropped=0`.

## 3. Historical Baseline — macOS ARM64 (`m157.8103.4.0`, Release, 18 Dec 2026)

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


## 4. Push-to-Receiver Latency Instrumentation

The connected 6-PC benchmark reports per-receiver frame delivery latency using a 32-bit sequence marker encoded into the luma plane of each measured input frame. The sender records a monotonic submission timestamp for each sequence; the receiver sink decodes the marker and matches it to that timestamp.

Reported values:
- `e2eP50Ms`, `e2eP95Ms`, and `e2eMaxMs`: measured `VideoSource::PushFrame()` submission to remote `VideoSink::OnFrame()` callback latency.
- `ttffMs`: start of the measured submission window to the first matched frame at that receiver.
- `setupMs`: start of offer creation to the first Connected state on the sending PeerConnection.
- `samples` and `markerMisses`: matched latency samples and non-zero markers that could not be matched to a submitted sequence.

**Interpretation:** this is push-to-receiver-sink latency in the same process using local loopback PeerConnections. It is not physical capture-to-display glass-to-glass latency and does not include an external capture device, remote network path, or final renderer presentation. The sequence marker modifies the first 16 luma rows and can affect encoder behaviour; validate marker recovery and compare repeated runs before treating the values as a stable baseline.

### Measured Post-M161 Follow-Up Results (22 Dec 2026)

#### macOS ARM64 (`AppleClang 21`, VideoToolbox HW, single-run unless noted)
- **C5 (`WeakSinkList` immutable snapshot reuse):**
  - `1080p BGRA/RGBA/I420/NV12 + local sink`: `2.0 allocs` (`96 B`) → **`1.0 alloc`** (`80 B`, −50%).
  - `3x 1080p NV12/I420 fanout (SharedBuf)`: `6.0 allocs` (`312 B`) → **`3.0 allocs`** (`264 B`, −50%).
  - `3x 2160p NV12 fanout (active Copy)`: `6.0 allocs` (`240 B`) → **`3.0 allocs`** (`192 B`, −50%).
  - `6-PC connected tick`: `1630.6` → **`1599.4` allocs/tick** (−31.2 allocs/tick).
- **C1 (`MacTryMapCvPixelBufferNV12` direct mapping, bypassing `ToI420()`):**
  - `3x 1080p GPU CVPixelBuffer + CPU sink`: `411.4 us`, `9.0 allocs` (`336 B`) → **`127.1 us`, `3.0 allocs` (`96 B`)** (**3.2× faster, −69% CPU, −67% allocs**).
  - `3x 2160p GPU CVPixelBuffer + CPU sink`: `1916.2 us`, `9.0 allocs` (`336 B`) → **`785.2 us`, `3.0 allocs` (`96 B`)** (**2.4× faster, −59% CPU, −67% allocs**).
  - `6-PC connected (1080p@30)`: `1590.3 allocs/tick`, Console `e2eP50Ms` `13.99–16.35 ms`, `e2eP95Ms` `21.23–21.65 ms`, `setupMs` `2.8–4.1 ms` (Call `3.8–73.1 ms`), `markerMisses=0`, `decDropped=0`, `freezes=0`.
- **D1 (`libyuv::ARGBScale` prescale on ≥2× BGRA/RGBA downscales, standalone `libwebrtc.a` micro-benchmark):**
  - `2160p → 1080p`: `3036.0 us` → **`1301.3 us`** (**2.33× faster**).
  - `1080p → 540p`: `278.4 us` → **`181.2 us`** (**1.54× faster**).
  - `1080p → 720p`: `483.9 us` vs `572.9 us` (0.84× slower — kept on `ToI420+I420Scale` via the `>= 2x` guard).

#### Windows x64 (`clang-cl 24.0.0`, EC2 `t3.large`, 2 vCPU, SW MFT, `H264 720p30`, 3 repeats, 1.5s)
- `wall`: `3.35 / 3.03 / 2.92 s` (was `3.50 s` in Phase 3).
- `6-PC connected tick`: mean `29.2 / 27.5 / 24.6 ms` (was `30.8 ms`), p50 `26.8 / 24.2 / 22.5 ms` (was `28.9 ms`), p95 `38.6 / 46.7 / 36.9 ms` (was `52.2 ms`).
- `allocs/tick`: `2028.9 / 1952.8 / 1954.7` (was `2053.5`).
- `freezes`: **`0 / 0 / 0`** across all 9 Console and 9 Call streams (was `1 / 1 / 1` on Console).
- `rss`: `199–200 MiB` steady-state (`+0.8 / +0.3 MB` delta on repeats 2–3), `decDropped=0`, `markerMisses=0`, `codecMatch=yes`.
- `setupMs`: `11.7–65.7 ms`.
- `e2eP50Ms` (Console 0/1/2): repeat 1 `102.9 / 143.5 / 145.4 ms` (cold), repeat 2 **`59.5 / 51.7 / 62.6 ms`**, repeat 3 **`48.0 / 48.1 / 56.5 ms`**.
- `e2eP95Ms` (Console 0/1/2): repeat 1 `132.0 / 154.5 / 162.5 ms`, repeat 2 `92.0 / 91.7 / 82.6 ms`, repeat 3 `77.1 / 142.6 / 81.4 ms`.
- `ttffMs` (Console 0/1/2): repeat 1 `462.6 / 466.2 / 400.7 ms`, repeat 2 `181.6 / 213.6 / 133.1 ms`, repeat 3 `226.2 / 293.4 / 149.5 ms`.
