# ROCC Native C++ WebRTC Agent

A cross-platform C++20 native WebRTC agent (Windows x64 & macOS arm64) built on Google's precompiled `libwebrtc` (`m157.8103.4.0`). Connects to **Philips ROCC (`rocc-media-service`)** or the included local dev signaling server using Unified Plan SDP, Perfect Negotiation, adaptive screencast encoding, and a companion browser receiver console (`web/index.html`).

---

## Architecture & Key Capabilities

```text
+------------------------------------------------------------------------------------+
|                          NativeWebRtcClient (Windows / macOS)                      |
|                                                                                    |
|  +------------------------------------------------------------------------------+  |
|  | WebRtcClient / PeerSession                                                   |  |
|  |   - Perfect Negotiation (polite = myUserId < remoteUserId)                   |  |
|  |   - ScreencastTrackSource (MAINTAIN_RESOLUTION, 1080p/1440p/4K ladder)       |  |
|  |   - Capture Backends:                                                        |  |
|  |       * SyntheticPattern (--synthetic)                                       |  |
|  |       * Windows DirectShow/MF via VcmCapturer (--device <idx>)               |  |
|  |       * macOS AVFoundation Camera (--device <idx>)                           |  |
|  |       * macOS ScreenCaptureKit Display (--screen --display <idx>)            |  |
|  |   - Codecs:                                                                  |  |
|  |       * macOS: Apple VideoToolbox (H264, VP8, VP9, AV1, H265)                |  |
|  |       * Windows/Linux: libwebrtc Builtin VideoEncoder/DecoderFactory         |  |
|  |   - DataChannels: pre-negotiated "heartbeat" (id=0) + "km_control"           |  |
|  +--------------------------------------+---------------------------------------+  |
|                                         |                                          |
|  +--------------------------------------v---------------------------------------+  |
|  | SignalingClient (ROCC v1 JSON over WS/WSS + 10s Heartbeat + Origin header)   |  |
|  |   - Windows: WinHttpWsClient (winhttp.lib, Schannel, system proxy & ROOT CA) |  |
|  |   - macOS:   MacWssClient (NSURLSessionWebSocketTask + Keychain CA) / Beast  |  |
|  |   - Linux:   Boost.Beast + OpenSSL                                           |  |
|  +--------------------------------------+---------------------------------------+  |
+-----------------------------------------|------------------------------------------+
                                          | WebSocket JSON (wss:// / ws://)
                                          v
                     +----------------------------------------+
                     |  Philips ROCC Media Service (NGINX)    |
                     |  or local tools/rocc_dev_server.mjs    |
                     +--------------------+-------------------+
                                          |
                                          v
                     +----------------------------------------+
                     |  Browser Console (web/index.html)      |
                     |  - Video receiver, RTCStats, KM events |
                     |  - ROCC token gen & native launcher    |
                     +----------------------------------------+
```

---

## Repository Structure

- [`CMakeLists.txt`](CMakeLists.txt): Cross-platform CMake config (`NativeWebRtcClient` & `RoccUnitTests`).
- [`include/webrtc_client.h`](include/webrtc_client.h) & [`src/webrtc_client.cpp`](src/webrtc_client.cpp): Factory lifecycle, capture backend selection, peer tracking, and periodic `RTCStats`.
- [`include/peer_session.h`](include/peer_session.h) & [`src/peer_session.cpp`](src/peer_session.cpp): Per-peer `RTCPeerConnection`, Perfect Negotiation, ROCC `tracks[]` SDP metadata, bitrate/codec configuration.
- [`include/rocc_protocol.h`](include/rocc_protocol.h), [`include/rocc_signaling_types.h`](include/rocc_signaling_types.h), [`src/rocc_protocol.cpp`](src/rocc_protocol.cpp): JWT payload parsing, ROCC v1 signaling serialization, bitrate ladder.
- [`include/capture_source.h`](include/capture_source.h) & [`src/capture_source.cpp`](src/capture_source.cpp): `ScreencastTrackSource`, `SyntheticPatternCaptureBackend`, and `VcmCaptureBackend`.
- [`include/vcm_capturer.h`](include/vcm_capturer.h) & [`src/vcm_capturer.cpp`](src/vcm_capturer.cpp): Windows/Linux C++ `VideoCaptureModule` wrapper.
- [`include/capture_macos.h`](include/capture_macos.h) & [`src/capture_macos.mm`](src/capture_macos.mm): macOS `AVFoundation` camera (`MacCameraCaptureBackend`) and `ScreenCaptureKit` display capture (`MacScreenCaptureBackend`).
- [`include/codec_factory_macos.h`](include/codec_factory_macos.h) & [`src/codec_factory_macos.mm`](src/codec_factory_macos.mm): Apple `RTCDefaultVideoEncoderFactory` / `RTCDefaultVideoDecoderFactory` bridge (enables VideoToolbox H.264 on macOS).
- [`include/signaling_client.h`](include/signaling_client.h) & [`src/signaling_client.cpp`](src/signaling_client.cpp): Cross-platform signaling client with backoff reconnect and heartbeat watchdog.
- [`include/signaling_winhttp.h`](include/signaling_winhttp.h) & [`src/signaling_winhttp.cpp`](src/signaling_winhttp.cpp): Windows-native WinHTTP/Schannel WebSocket transport (no OpenSSL dependency).
- [`include/signaling_macos.h`](include/signaling_macos.h) & [`src/signaling_macos.mm`](src/signaling_macos.mm): macOS `NSURLSessionWebSocketTask` transport for `wss://`.
- [`include/video_renderer.h`](include/video_renderer.h), [`src/video_renderer.cpp`](src/video_renderer.cpp), [`include/win32_window.h`](include/win32_window.h), [`src/win32_window.cpp`](src/win32_window.cpp): Optional Win32 video preview window (`-DENABLE_UI=ON`).
- [`src/main.cpp`](src/main.cpp): CLI entry point.
- [`tests/rocc_unit_tests.cpp`](tests/rocc_unit_tests.cpp): Unit test suite registered with CTest.
- [`web/index.html`](web/index.html): Browser receiver, ROCC token UI, native command builder, live native launcher & log viewer, and KM DataTrack tester.
- [`tools/rocc_dev_server.mjs`](tools/rocc_dev_server.mjs): Zero-dependency Node.js companion server (web UI, local mock ROCC signaling, `/proxy` Origin header forwarder, `/api/rocc/rooms` token provisioning, `/api/native/*` process launcher).
- [`tools/rocc_env.mjs`](tools/rocc_env.mjs) & [`tools/generate_rocc_tokens.mjs`](tools/generate_rocc_tokens.mjs): Standalone `.env` loader & Philips IAM/Media Service token generator.
- [`tools/verify_rocc_e2e.mjs`](tools/verify_rocc_e2e.mjs): Automated end-to-end SDP/ICE verification script.
- [`tools/setup_windows.ps1`](tools/setup_windows.ps1), [`tools/setup_webrtc.ps1`](tools/setup_webrtc.ps1), [`tools/setup_webrtc.sh`](tools/setup_webrtc.sh): Setup & build scripts.
- [`.env.example`](.env.example): Template for local `.env` ROCC credentials (keep `.env` gitignored).

---

## Building

### Option 1: macOS (Apple Silicon)

```bash
# 1. Install build tools & headers
brew install cmake boost nlohmann-json

# 2. Download precompiled arm64 libwebrtc SDK into third_party/webrtc/
./tools/setup_webrtc.sh

# 3. Configure, build (headless), and run unit tests
cmake -B build -S . -DENABLE_UI=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(sysctl -n hw.ncpu)
ctest --test-dir build --output-on-failure
```

Output binary: `./build/NativeWebRtcClient`

---

### Option 2: Windows x64 (PowerShell / Visual Studio 2022 or 2026)

Run the automated setup script from the repository root:

```powershell
.\tools\setup_windows.ps1
```

What `setup_windows.ps1` handles automatically:
- Locates `cmake.exe` (including Visual Studio's bundled CMake) and auto-detects Visual Studio 2026 / 2022.
- Installs only `boost-beast:x64-windows-static` via `vcpkg` (TLS/WSS uses Windows built-in `winhttp.lib`/Schannel, avoiding OpenSSL link collisions and MSYS2/pkgconf corporate proxy errors).
- Populates header-only `third_party\nlohmann\include\nlohmann\json.hpp` cleanly without MSYS2 downloads.
- Downloads `webrtc.windows_x86_64.zip` (`m157.8103.4.0`, ~770 MiB) into `third_party\webrtc\` via [`tools/setup_webrtc.ps1`](tools/setup_webrtc.ps1).
- Builds `Release` targets and runs `RoccUnitTests` via `ctest`.

Optional flags: `-SkipVcpkgInstall`, `-ForceWebRtcDownload`, `-EnableUI`, `-Toolset v143`.

Output binary: `.\build\Release\NativeWebRtcClient.exe`

---

## Running & Testing with the Browser Console

### 1. Configure `.env` (for real ROCC Dev / Staging)

Copy `.env.example` to `.env` (already gitignored):

```bash
cp .env.example .env
```

Fill in your ROCC values in `.env`:
```env
MEDIA_SERVICE_URL=https://rocc-media-service-dev.rnd-radcc-pci.hsp.philips.com
HSDP_IAM_URL=https://iam-client-test.us-east.philips-healthsuite.com
ROCC_ORIGIN=https://ipl.rnd-radcc-pci.hsp.philips.com
SERVICE_AUTH_ISSUER=<your-service-issuer>
SERVICE_AUTH_PRIVATE_KEY=<your-rsa-private-key>
# Optional behind corporate SSL inspection (e.g. Zscaler) for Node /proxy & token calls:
# ALLOW_INSECURE_TLS=1
```

### 2. Start the Companion Server & Web UI

```bash
node tools/rocc_dev_server.mjs
```

Open `http://localhost:8480/` in Chrome/Edge:
1. Click **Create ROCC Room (.env)** (uses `.env` to provision a real ROCC room & both JWTs) **or** **Create Local Room** (offline local signaling test without Philips backend).
2. Click **Connect Browser to Room** (the **NGINX Origin Header** is pre-filled from `ROCC_ORIGIN` in `.env` when using ROCC).
3. Under **2. Native Agent Token & Launch Command**, pick **Capture Source**, **Resolution**, **FPS**, and **Codec** (`H.264`), then click **Launch Native App** — stdout/stderr streams live into **Native Agent Console Output**.

---

## CLI Usage & Flags

You can also mint tokens via CLI (`node tools/generate_rocc_tokens.mjs`) and run the binary directly:

### macOS Examples
```bash
# Synthetic 1080p pattern (H.264)
./build/NativeWebRtcClient \
  --token "<NATIVE_TOKEN>" \
  --origin "https://ipl.rnd-radcc-pci.hsp.philips.com" \
  --synthetic --width 1920 --height 1080 --fps 30 --codec H264 --headless

# macOS Camera (--device 0)
./build/NativeWebRtcClient \
  --token "<NATIVE_TOKEN>" \
  --origin "https://ipl.rnd-radcc-pci.hsp.philips.com" \
  --device 0 --width 1280 --height 720 --fps 30 --codec H264 --headless

# macOS Display / Screen Capture (--screen)
./build/NativeWebRtcClient \
  --token "<NATIVE_TOKEN>" \
  --origin "https://ipl.rnd-radcc-pci.hsp.philips.com" \
  --screen --display 0 --width 1920 --height 1080 --fps 30 --codec H264 --headless
```

### Windows Example (PowerShell)
```powershell
.\build\Release\NativeWebRtcClient.exe `
  --token "<NATIVE_TOKEN>" `
  --origin "https://ipl.rnd-radcc-pci.hsp.philips.com" `
  --device 0 --width 1920 --height 1080 --fps 30 --codec H264 --headless
```

> **macOS Permissions Note:** When running `--device 0` or `--screen` on macOS, ensure your terminal app (or VS Code / Node) has **Camera** and **Screen & System Audio Recording** enabled in **System Settings → Privacy & Security**. If hardware/screen capture cannot open, the agent logs a warning and falls back to `SyntheticPattern`.

### Full Option List

| Flag | Description |
|---|---|
| `--token <jwt>` | ROCC room JWT (auto-extracts `roomId`, `signalingUrl`, `userUniqueName`, TLS mode) |
| `--room <uuid>` | Override ROCC `roomId` |
| `--user <name>` | Override local participant `uniqueName` |
| `--host <host>` | Signaling server host |
| `--port <port>` | Signaling port (default: `443` for `wss`, `8080` for `ws`) |
| `--path <path>` | Signaling path (default: `/philips/rocc/mediaService/signaling`) |
| `--origin <url>` | HTTP `Origin` header on WebSocket upgrade (for NGINX routing) |
| `--header <Key:Value>` | Extra WebSocket handshake header (repeatable) |
| `--no-tls` | Use `ws://` instead of `wss://` |
| `--insecure-tls` | Disable TLS certificate verification (local dev only) |
| `--caller` | Legacy non-ROCC mode: send SDP offer immediately on connect |
| `--codec <name>` | Preferred video codec: `H264` (default), `VP9`, `VP8`, `AV1` |
| `--width <px>` / `--height <px>` / `--fps <n>` | Capture resolution and frame rate (default: `1920x1080@30`) |
| `--max-bitrate <bps>` | Max bitrate bps (`0` = ROCC auto ladder `10M`/`15M`/`20M`) |
| `--track-name <name>` | ROCC track metadata name (default: `Display 1`) |
| `--stats-interval <sec>` | `RTCStats` print interval in seconds (`0` = off, default: `5`) |
| `--synthetic` | Use built-in high-contrast synthetic grid pattern |
| `--screen` / `--display <idx>` | Capture desktop display (`macOS` ScreenCaptureKit, default display: `0`) |
| `--device <idx>` | Camera / capture device index (`Windows` DirectShow/MF, `macOS` AVFoundation) |
| `--stun <url>` / `--turn <url>` | Extra STUN / TURN server URI |
| `--turn-user <user>` / `--turn-pass <pass>` | Extra TURN credentials |
| `--force-relay` | Force ICE `relay` (TURN only) |
| `--headless` | Run without Win32 UI window |

---

## Automated Verification

```bash
# C++ unit tests (ROCC protocol, JWT parsing, Perfect Negotiation, bitrate ladder)
ctest --test-dir build --output-on-failure

# Local end-to-end WebSocket + NativeWebRtcClient SDP/ICE offer test
node tools/verify_rocc_e2e.mjs
```
