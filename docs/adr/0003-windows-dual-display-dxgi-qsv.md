# ADR 0003: Dual-Display 1440p/4K Windows Screen Streaming (DXGI + Intel Quick Sync)

- **Status:** Accepted (Stage 1 implementation started; Intel QSV hardware qualification pending)
- **Date:** 2026-12-29

## Context
Target production workload:
- **Platform:** Windows, Intel CPU/iGPU (Quick Sync Video).
- **Capture:** Two independent displays / screen sources at `1440p` and `4K`, `30–60 FPS`.
- **Direction:** Outbound P2P WebRTC to the same remote viewer.
- **Priority:** Text readability, low latency, consistent frame delivery.

Second-pass source review of `main` (`9baa29d`) confirmed:
- `WinScreenCaptureBackend` ([capture_win.cpp](../../examples/rocc_agent/src/capture_win.cpp)) ignores `DXGI_OUTDUPL_FRAME_INFO` (no `GetFrameDirtyRects` / `GetFrameMoveRects` / cursor), uses a single default adapter without `VIDEO_SUPPORT | BGRA_SUPPORT`, silently falls back to output `0`, exits permanently on `DXGI_ERROR_ACCESS_LOST`, uses unsafe COM refcount recycling (`AddRef()/Release() == 1`) with `Flush()`, and falls back synchronously to a full-frame CPU readback on ring exhaustion.
- `WinMfVideoEncoder` ([win_codec_factory.cpp](../../src/platform/windows/win_codec_factory.cpp)) uses `refs <= 2` on `gpu_nv12_pool_`, recreates `OpenSharedResource` / `ID3D11VideoProcessorInputView` / `IMFSample` / `D3D11_USAGE_STAGING` every frame, calls `Flush()` unconditionally, and silently disables `supports_d3d11_input_` on failures without logging the reason or `HRESULT`.
- `WinHardwareVideoEncoderFactory::Create` wraps MF in `CreateVideoEncoderSoftwareFallbackWrapper`, and `WinProbeHardwareCodecSupport` only inspects enumeration attributes (not active D3D11 encoding).
- `examples/rocc_agent` currently instantiates only one screen capture source (`video_source_`) on `RoccSessionRole::Console`.

## Decisions

### 1. Wire Protocol: Standard WebRTC (No Custom Tile Protocol)
- Continue using standard WebRTC video encoding with inter-frame delta coding and PLI/FIR keyframes, paired with DXGI dirty/move-rect preprocessing to cut GPU memory bandwidth.
- **Distinction:** DXGI dirty/move rects reduce **pre-encoder GPU copy/conversion work**; WebRTC inter-frame coding reduces **network bitrate**. They complement each other.
- Do not introduce a custom tile/rectangle wire protocol unless a measured Intel QSV benchmark proves WebRTC cannot meet latency or text-readability targets.

### 2. PeerConnection Topology: 1 `Console` PC, 2 Video Tracks
- Send both displays as two independent video tracks (`display-0`, `display-1`) on a single `RoccSessionRole::Console` `PeerConnection` to the same remote viewer.
- **Why:** Shared GCC/TWCC bandwidth estimation dynamically allocates uplink headroom between an idle display and an active display, halves ICE/DTLS/TURN overhead, and fits the existing `RoccSessionRole::Console` signaling model.
- **Isolation:** Each display keeps its own capture thread, mailbox, `VideoSource`, `SdkVideoFramePool`, and libwebrtc `VideoStreamEncoder`. Transport failure affects both displays; mitigate with `GatherContinually` (`B1`) and `IceRecoveryPolicy` (`B2`).
- Revisit 2 PCs only if displays must target different viewers, different relay policies, or independent signaling lifecycles.

### 3. D3D11 Resource Ownership & Synchronisation
- **Primary (same adapter LUID — preferred on Intel iGPU):** One multithread-protected `ID3D11Device` per adapter (`D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT`, `ID3D10Multithread::SetMultithreadProtected(TRUE)`) shared by capture and `WinMfVideoEncoder`. No `OpenSharedResource`, no keyed mutex, no unconditional `Flush()`.
- **Explicit recycling (no COM refcount heuristics):**
  - Capture BGRA snapshot ring uses explicit `SlotState { Free, Queued, InUseByPreprocessor }` transitions released via `VideoFrameBuffer` teardown after `VideoProcessorBlt` submission.
  - Encoder NV12 pool uses explicit free-index ring returned via `IMFTrackedSample` / allocator callback when the MFT releases the sample (paired with `D3D11_QUERY_EVENT` / `ID3D11Fence` polling if driver qualification shows early release).
- **Fallback (cross-adapter hybrid laptops):** `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`, cached opened handles, explicit `IDXGIKeyedMutex::AcquireSync`/`ReleaseSync`, and `cross_adapter_copy = true` telemetry.

### 4. Incremental Dirty/Move-Rect Capture Pipeline
- Maintain a persistent BGRA desktop texture per display.
- Apply `GetFrameMoveRects` **first** (via scratch texture when source/destination overlap), then `GetFrameDirtyRects` (`CopySubresourceRegion`).
- Composite cursor shape onto the per-frame snapshot (never onto the persistent texture), adding old/new cursor bounds to dirty rects.
- Fall back to full `CopyResource` on first frame, `DXGI_ERROR_ACCESS_LOST`, resolution/mode change, or dirty area `> 55%`.
- **What stays full-frame:** Media Foundation `ProcessInput` expects a complete NV12 surface (unless vendor-specific ROI APIs are qualified later), and IDR/PLI keyframes encode the full frame. Dirty-rect BGRA→NV12 requires even 2×2 chroma-aligned bounds.

### 5. Bounded Latest-Frame-Wins Scheduling
- Per-display capture thread never blocks on encoder or CPU readback.
- Handoff through a 1-slot overwriting `LatestFrameMailbox` (drop oldest, increment counter).
- On ring exhaustion, drop frame and increment `ring_exhausted_count` instead of stalling on synchronous 4K CPU readback.

### 6. Intel Quick Sync Qualification (5-Layer Proof)
1. Log exact `MFT_FRIENDLY_NAME_Attribute`, `MFT_ENUM_ADAPTER_LUID`, `DXGI_ADAPTER_DESC1` (`VendorId`, `Description`), and driver version.
2. Log `MF_SA_D3D11_AWARE`, `MFT_MESSAGE_SET_D3D_MANAGER`, `MF_LOW_LATENCY`, `CODECAPI_AVLowLatencyMode`, and `SetInputType(NV12)` `HRESULT`s.
3. Track `d3d11_samples_accepted`, `cpu_fallback_samples`, `d3d11_fallback_reason`, and `sw_encoder_fallback_active`.
4. Confirm non-zero Intel **Video Encode** engine utilization during streaming (`\GPU Engine(*engtype_VideoEncode*)\Utilization Percentage`).
5. Validate negative paths (`ROCC_WIN_CPU_CAPTURE=1` and forced `ProcessInput` failure) trigger explicit fallback telemetry.

### 7. Benchmark-Driven GOP & Rate-Control Tuning
- Do **not** hardcode 10s GOP without measurement. Sweep `3s` (current) vs `10s` vs `30s` (PLI-driven) under `0%`, `1%`, and `3%` packet loss, plus CBR vs PeakConstrainedVBR and QP/speed settings.
- Measure IDR byte size, IDR p95 spike, PLI recovery time, and time-to-crisp text after scroll→stop.

## API Boundaries
- **Internal (Windows / `rocc_agent`):** Multi-adapter DXGI enum, `VIDEO_SUPPORT|BGRA_SUPPORT`, `ACCESS_LOST` recovery, drop-on-ring-exhaustion, dirty/move rects, persistent BGRA, cursor, `LatestFrameMailbox`, `IMFTrackedSample` pool, view/handle/staging caching, detailed fallback logs & counters, dual-display CLI.
- **Public cross-platform SDK (additive, deferred until Stage 2–4 need it):** Opaque sync descriptor / optional dirty-rect metadata on `FromD3D11Texture2D`, new `OutboundVideoTrackStats` telemetry fields (`d3d11_input_active`, `d3d11_fallback_reason`, `cpu_readback_count/ms`, `gpu_convert_ms`, `capture_to_encode_p50/p95_ms`, `ring_exhausted_count`, `dirty_area_pct`), optional screen-content `keyframe_interval_sec` / `rate_control_mode` hints.

## Implementation Sequence
1. **Stage 1 (this branch):** ADR-0003, DXGI multi-adapter enum + `VIDEO_SUPPORT|BGRA_SUPPORT` + `ACCESS_LOST` recovery + drop-on-ring-exhaustion + `sink` snapshot, WinMF D3D11/QSV fallback telemetry & counters, `1440p30` matrix case.
2. **Stage 2:** Shared `ID3D11Device` per adapter (+ keyed-mutex cross-adapter fallback), explicit `SlotState` / `IMFTrackedSample` pools (+ event/fence check), cached `OpenSharedResource` / `VideoProcessorInputView` / staging pool, bypass `VideoProcessorBlt` for same-device NV12, remove unconditional `Flush()`.
3. **Stage 3:** Dual independent display tracks on 1 `Console` PC + `LatestFrameMailbox` + FPS-aware bitrate ladder.
4. **Stage 4:** DXGI `GetFrameMoveRects` / `GetFrameDirtyRects` + persistent BGRA + snapshot cursor compositing; benchmark dirty-rects OFF vs ON before adding incremental NV12 shader/blit.
5. **Stage 5:** Full Intel QSV benchmark matrix & 1h/4h soak.

## Benchmark Matrix (Target Intel iGPU Windows Machine)
60s warm (5s warmup), 3 repeats, both **(A) static desktop + typing/cursor** and **(B) active scroll/video**:
- Single: `1440p30`, `1440p60`, `4K30`, `4K60`
- Dual (1 PC, 2 tracks): `1440p30 × 2`, `1440p60 × 2`, `4K30 × 2`, `4K60 × 2` (ceiling check), `4K30 + 1440p60`
- Loss/GOP sweep: `4K30 + 1440p60` @ `0% / 1% / 3%` loss, GOP `3s / 10s / 30s`
- Soak: 1h minimum (4h release) on `1440p60 × 2` or `4K30 + 1440p60`

## Acceptance Criteria
- `MediaFoundation-HW` Intel QSV active, `power_efficient_encoder == true`, `d3d11_input_active == true`, `sw_encoder_fallback_active == false`, non-zero Video Encode engine utilization.
- Steady-state same-adapter: `cpu_readback_count == 0`, `ring_exhausted_count == 0`.
- Target FPS sustained within ±5% on `1440p30 × 2`, `1440p60 × 2`, `4K30 × 2`, and `4K30 + 1440p60`; throttling one display impacts the other by `< 5%`.
- `DXGI_ERROR_ACCESS_LOST` recovers in `< 2 s`; forced PLI recovers crisp text in `< 250 ms` (or agreed SLA).
- 1h/4h soak: zero crashes/hangs/handle leaks, RSS & VRAM growth `< 10%` after 5m warmup.
