# ADR 0002: Borrowed Receive Frames (`VideoFrameViewSink`)

- **Status:** Accepted (C2 implemented; C3 deferred)
- **Date:** 2026-12-22

## Context
Historically, `VideoTrack::AddSink(std::shared_ptr<VideoSink>)` always copied every incoming frame's planes into an owning `VideoFrame` buffer before invoking `VideoSink::OnFrame`. When paired with `SdkVideoSinkBridge` on macOS (C1 `MacTryMapCvPixelBufferNV12`) and Windows (`NV12Buffer`), consumers like renderers that immediately upload or convert planes paid an avoidable full-frame `memcpy` on every frame.

## Decision
1. Add an additive interface `VideoFrameViewSink` with `OnFrameView(const VideoFrameView& view)` and methods `VideoTrack::AddViewSink()` / `RemoveViewSink()`.
2. `view` is **strictly borrowed** for the synchronous duration of `OnFrameView()`. Plane pointers may back a libwebrtc buffer or a `CVPixelBuffer` locked read-only via an RAII scope guard. Consumers that need frames asynchronously must copy them before returning.
3. `VideoTrack::Impl::HandleFrame()` dispatches `view_sinks_` first (exception-guarded via `InvokeUserCallback`) and skips the owning `VideoFrame` copy entirely when no `VideoSink` is registered.
4. `VideoTrack::ClearSinks()` clears both owning and view sinks, and the underlying native sink is detached only when both lists are empty.

## Deferred: Native GPU Handles on Receive (C3)
Exposing raw `CVPixelBufferRef` / `ID3D11Texture2D*` handles directly on receive (`C3`) is intentionally **deferred** pending design sign-off:
- On Windows Media Foundation decoders, holding `IMFSample`-backed D3D11 textures past `OnFrameView()` risks stalling or exhausting the hardware decoder's DPB surface pool.
- A safe C3 design must define explicit retain/release ownership, bounded pool backpressure, and cross-adapter safety guarantees on GPU hardware.

## Consequences
- Renderers and analyzers using `VideoFrameViewSink` eliminate one full-frame plane copy per decoded frame on both macOS and Windows.
- Existing `VideoSink` callers keep identical owning semantics and ABI compatibility.
