# Native Windows C++ WebRTC Client (1-to-1 Web Browser Connection)

A production-ready native Windows C++ client using Google's native `libwebrtc` C++ API. Establishes bi-directional Audio, Video, and Data Channel streams with any standard web browser using modern Unified Plan SDP semantics and WebSocket signaling.

---

## Architecture Overview

```
+-----------------------------------------------------------------------------------+
|                            Native Windows C++ Client                              |
|                                                                                   |
|  +-----------------------------------------------------------------------------+  |
|  | WebRtcClient                                                                |  |
|  |   - Threading: NetworkThread, WorkerThread, SignalingThread                 |  |
|  |   - PeerConnectionFactory (Builtin Codecs: Opus, VP8/VP9/H.264)             |  |
|  |   - Unified Plan RTCPeerConnection                                          |  |
|  |   - Audio Track (Microphone via CoreAudio ADM)                              |  |
|  |   - Video Track (Webcam via VcmCapturer / DirectShow / MediaFoundation)      |  |
|  |   - DataChannel (Text & Binary payloads)                                    |  |
|  +----------------------+-------------------------------+----------------------+  |
|                         |                               |                         |
|           [Frames]      v                  [Frames]     v                         |
|     +-----------------------+             +-----------------------+               |
|     | Local VideoRenderer   |             | Remote VideoRenderer  |               |
|     | (I420 -> ARGB / BGRA) |             | (I420 -> ARGB / BGRA) |               |
|     +-----------+-----------+             +-----------+-----------+               |
|                 |                                     |                           |
|                 +------------------+------------------+                           |
|                                    v                                              |
|                  +-----------------------------------+                            |
|                  | Win32Window (Desktop UI)          |  <-- Can be stripped for   |
|                  | (GDI Double-buffered Split View)  |      Headless Architecture |
|                  +-----------------------------------+                            |
|                                                                                   |
|  +-----------------------------------------------------------------------------+  |
|  | SignalingClient (Boost.Beast WebSocket)                                     |  |
|  |   - Exchanges JSON SDP Offers/Answers & ICE Candidates with Java Server     |  |
|  +-------------------------------------+---------------------------------------+  |
+----------------------------------------|------------------------------------------+
                                         | WebSocket JSON
                                         v
                         +-------------------------------+
                         |  Custom Java Signaling Server |
                         +---------------+---------------+
                                         | WebSocket JSON
                                         v
                         +-------------------------------+
                         |   Standard Web Browser Client |
                         |   (Chrome / Edge / Firefox)   |
                         +-------------------------------+
```

---

## File Structure

- [`CMakeLists.txt`](CMakeLists.txt): Configures MSVC compiler flags (`WEBRTC_WIN`, `_ITERATOR_DEBUG_LEVEL=0`, `/permissive-`, etc.), Windows system SDK libraries (`ws2_32`, `d3d11`, `dxgi`, etc.), and links precompiled `webrtc.lib`.
- [`include/webrtc_client.h`](include/webrtc_client.h) & [`src/webrtc_client.cpp`](src/webrtc_client.cpp): WebRTC initialization, thread setup, Unified Plan SDP negotiation, track transceivers, and Data Channel management.
- [`include/vcm_capturer.h`](include/vcm_capturer.h) & [`src/vcm_capturer.cpp`](src/vcm_capturer.cpp): Windows-specific webcam capture using `webrtc::VideoCaptureFactory` and `webrtc::VideoTrackSource`.
- [`include/video_renderer.h`](include/video_renderer.h) & [`src/video_renderer.cpp`](src/video_renderer.cpp): Implements `rtc::VideoSinkInterface<webrtc::VideoFrame>`, converts incoming I420 frames to 32-bit ARGB/BGRA for Windows rendering.
- [`include/signaling_client.h`](include/signaling_client.h) & [`src/signaling_client.cpp`](src/signaling_client.cpp): Boost.Beast WebSocket client for communicating with your Java signaling server.
- [`include/win32_window.h`](include/win32_window.h) & [`src/win32_window.cpp`](src/win32_window.cpp): Modular Win32 split-panel video window using flicker-free double buffering.
- [`src/main.cpp`](src/main.cpp): Application entry point supporting both GUI and Headless daemon operation.
- [`web/index.html`](web/index.html): HTML5/JavaScript companion test client to verify 1-to-1 WebRTC video/audio and Data Channels against the Java signaling server.

---

## Prerequisites & Dependencies

### 1. Precompiled WebRTC SDK
You can obtain precompiled static libraries without compiling depot_tools:
- **Option A (Recommended)**: [Shiguredo webrtc-build releases](https://github.com/shiguredo-webrtc-build/webrtc-build/releases) (e.g. `m120` or `m114` for `windows_x86_64`).
- **Option B**: Extract headers and static library into `third_party/webrtc/`:
  ```
  native_webrtc/third_party/webrtc/
    ├── include/
    │     ├── api/
    │     ├── rtc_base/
    │     └── third_party/
    └── lib/
          └── webrtc.lib
  ```

### 2. Boost (Beast & Asio) and nlohmann/json
Using [vcpkg](https://github.com/microsoft/vcpkg):
```powershell
vcpkg install boost-beast:x64-windows nlohmann-json:x64-windows
```

---

## Building & Testing

The client is designed to compile and run seamlessly on **both macOS (for rapid local developer testing)** and **Windows (for final deployment on Windows EC2 instances)**.

### 🍎 Option 1: macOS Local Developer Build (Headless / CLI)

#### Step 1: Install Dependencies via Homebrew
```bash
brew install cmake boost nlohmann-json openssl@3
```

#### Step 2: Download & Setup Precompiled WebRTC SDK
Run our automated setup script to download and extract the matching `arm64` WebRTC precompiled SDK into `third_party/webrtc`:
```bash
./tools/setup_webrtc.sh
```

#### Step 3: Configure and Build
```bash
mkdir -p build && cd build
cmake .. -DENABLE_UI=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build . -j$(sysctl -n hw.ncpu)
```

The resulting binary `./NativeWebRtcClient` runs headlessly, connects to your signaling server (`ws://` or `wss://`), streams audio/video in the background, and allows interactive DataChannel messaging via the CLI terminal.

---

### 🪟 Option 2: Windows Production Build (Visual Studio 2022 / EC2)

#### Step 1: Install Dependencies via vcpkg
```powershell
vcpkg install boost-beast:x64-windows nlohmann-json:x64-windows openssl:x64-windows
```

#### Step 2: Download & Setup Precompiled WebRTC SDK
Run the automated PowerShell script to install `webrtc.windows_x86_64.zip` into `third_party/webrtc`:
```powershell
.\tools\setup_webrtc.ps1
```

#### Step 3: Configure and Build
```powershell
mkdir build
cd build

# Generate Visual Studio 2022 solution with vcpkg integration:
cmake .. -G "Visual Studio 17 2022" -A x64 `
    -DCMAKE_TOOLCHAIN_FILE="C:/vcpkg/scripts/buildsystems/vcpkg.cmake" `
    -DENABLE_UI=ON

# Compile in Release mode:
cmake --build . --config Release
```

The resulting binary `.\Release\NativeWebRtcClient.exe` opens the dual-panel Win32 webcam/browser preview window (or runs headlessly when `--headless` is passed).

---

## STUN & TURN NAT Traversal Configuration

The client supports all standard STUN & TURN transports (UDP, TCP, and TLS/TURNS) to bypass enterprise firewalls and symmetric NATs:

### 1. Command-Line Parameters
```powershell
./Release/NativeWebRtcClient.exe `
    --host 127.0.0.1 --port 8080 --path /webrtc `
    --stun stun:stun.l.google.com:19302 `
    --turn turn.mycompany.com --turn-port 3478 `
    --turn-user testuser --turn-pass testpassword `
    --turn-transport all
```

* `--stun <url>`: Register custom STUN servers (can be specified multiple times).
* `--turn <host or url>`: Target TURN server hostname or full URI.
* `--turn-port <port>`: Port number (default: `3478`, or `5349` for TLS).
* `--turn-user <username>`: TURN username / credential ID.
* `--turn-pass <password>`: TURN password / shared secret.
* `--turn-transport <udp|tcp|tls|all>`: 
  * `all` (default): Automatically registers **UDP** (`turn:...:3478?transport=udp`), **TCP** (`turn:...:3478?transport=tcp`), and **TURNS/TLS** (`turns:...:5349?transport=tcp`).
  * `udp`: Standard fast UDP packet relay.
  * `tcp`: TCP fallback when hospital/corporate firewalls block outbound UDP.
  * `tls`: Encrypted TLS on port 5349 or 443 to bypass Deep Packet Inspection (DPI) proxies.
* `--force-relay`: Forces `IceTransportsType::kRelay` (blocks direct host and STUN reflexive candidates, forcing all media through TURN to test firewall relaying).

### 2. Dynamic Configuration via Java Signaling Server
Your Java WebSocket server can dynamically push ICE servers down to the client upon connection:
```json
{
  "type": "config",
  "iceServers": [
    { "urls": "stun:stun.l.google.com:19302" },
    {
      "urls": [
        "turn:turn.mycompany.com:3478?transport=udp",
        "turn:turn.mycompany.com:3478?transport=tcp",
        "turns:turn.mycompany.com:5349?transport=tcp"
      ],
      "username": "ephemeral_user",
      "credential": "ephemeral_password"
    }
  ]
}
```

---

## Testing with Philips ROCC (`rocc-media-service` & `rocc-media-client-sdk`)

The native Windows C++ client includes native support for the **Philips ROCC Media Protocol**:
* Automatically performs the `AUTH` handshake with `roomId` and JWT `token`.
* Runs the mandatory **5-second WebSocket keep-alive `HEARTBEAT` loop**.
* Dynamically extracts and configures **Twilio / Coturn STUN/TURN credentials** sent by the server.
* Wraps all SDP offers/answers and ICE candidates in the routed ROCC envelope (`receiverId` and `sender`).
* Pre-negotiates the `"heartbeat"` WebRTC Data Channel (ID: `0`, `negotiated: true`).

### 1. Generate Test Tokens & Room
We provided a dedicated script [`tools/generate_rocc_tokens.mjs`](tools/generate_rocc_tokens.mjs) that uses your existing Playwright `.env` credentials to mint tokens from HSDP IAM:

```bash
node tools/generate_rocc_tokens.mjs
```

This will output:
1. A newly created **Room ID (UUID)** in `rocc-media-service-dev`.
2. A **Browser Operator Token** (for `rocc-media-client-sdk` / web test harness).
3. A **Native Client Token** (for `NativeWebRtcClient.exe`).
4. The exact CLI command to run.

### 2. Run the Windows Native Client with ROCC Auth
```powershell
./Release/NativeWebRtcClient.exe `
    --host rocc-media-service-dev.rnd-radcc-pci.hsp.philips.com `
    --port 443 `
    --path "/philips/rocc/mediaService/signaling" `
    --room "<ROOM_UUID>" `
    --token "<NATIVE_JWT_TOKEN>" `
    --user "windows_native_client"
```

### 3. Join from the Browser Test Harness
1. Start the Playwright test app from `rocc-media-client-sdk/playwright-test`:
   ```bash
   cd /path/to/rocc-media-client-sdk/playwright-test
   npm run dev
   ```
2. Open [http://localhost:3000](http://localhost:3000) in Chrome/Edge.
3. Paste the **Browser Operator Token** into the input field and click **Join**.
4. Bi-directional WebRTC video, audio, and data channel communication will establish immediately between the browser and the Windows C++ desktop client!

---

## Running the Application (Generic WebRTC Mode)

### 1. Desktop UI Mode
```powershell
# Connect to generic WebSocket signaling server and wait for browser call
./Release/NativeWebRtcClient.exe --host 127.0.0.1 --port 8080 --path /webrtc

# Connect using custom STUN and TURN servers:
./Release/NativeWebRtcClient.exe --turn turn.mycompany.com --turn-user user --turn-pass pass

# Or initiate call from Windows client (sends Offer first):
./Release/NativeWebRtcClient.exe --host 127.0.0.1 --port 8080 --path /webrtc --caller
```

### 2. Headless Mode (Zero UI)
Run with the `--headless` CLI flag, or configure CMake with `-DENABLE_UI=OFF`:
```powershell
./Release/NativeWebRtcClient.exe --headless --host 127.0.0.1 --port 8080 --path /webrtc
```
In headless mode, you can type directly into standard input to send text messages over the WebRTC Data Channel.

---

## Signaling Protocol (Java Server JSON Format)

The client expects and sends standard WebRTC JSON payloads:

### 1. SDP Offer / Answer
```json
{
  "type": "offer",
  "sdp": "v=0\r\no=- 42... \r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0 1 2\r\n..."
}
```

### 2. ICE Candidates
```json
{
  "type": "candidate",
  "sdpMid": "0",
  "sdpMLineIndex": 0,
  "candidate": "candidate:12345 1 udp 2122260223 192.168.1.100 54321 typ host..."
}
```

---

## Transitioning to a Headless Architecture

To strip out the UI completely:
1. **CMake**: Set `-DENABLE_UI=OFF` in [`CMakeLists.txt`](CMakeLists.txt). This excludes `win32_window.cpp` and all GDI window dependencies.
2. **Video Decoding Optimization**: In [`src/webrtc_client.cpp`](src/webrtc_client.cpp), inside `OnTrack()`, if your headless server does not need to analyze video frames, do not call `AddOrUpdateSink()`. WebRTC will avoid decoding video packets.
3. **Local Webcam**: In [`src/main.cpp`](src/main.cpp), call `webrtc_client->Initialize(false)` to omit camera initialization.
4. **Execution Loop**: In [`src/main.cpp`](src/main.cpp), replace the Win32 message loop with a standard termination signal listener (`std::condition_variable` or Windows service `SERVICE_CONTROL_STOP` handler).
