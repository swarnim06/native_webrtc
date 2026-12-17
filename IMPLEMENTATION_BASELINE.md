# Implementation Baseline (`rocc-webrtc-sdk`)

- **Branch / Commit:** `main` @ `49ff08f`
- **Pinned `libwebrtc`:** `M157.8103.4.0` (`third_party/webrtc/VERSIONS`)
- **Audit Environment:** macOS ARM64 (Apple Silicon), AppleClang 21.0.0 (`-Wall -Wextra -Wpedantic`), CMake 3.21+

---

## 1. Baseline Build & Test Results

| Platform / Build Config | Configure / Build | Tests (`ctest`) | Observations & Warnings |
|---|---|---|---|
| **macOS ARM64 Release** (`-DCMAKE_BUILD_TYPE=Release`) | **PASS** (exit `0`) | **PASS** (`3/3` in `3.72s`, unsandboxed) | 0 C++ compiler warnings; 1 linker path warning (`/opt/homebrew/opt/openssl@4/lib`). `rocc_sdk_unit_tests`, `rocc_sdk_integration_tests`, `rocc_shared_smoke_test` passed. *(Note: Seatbelt sandbox blocks ICE host sockets & CoreAudio ADM).* |
| **macOS ARM64 Examples Release** (`-DROCC_BUILD_EXAMPLES=ON`) | **PASS** (exit `0`) | **PASS** (`RoccUnitTests`) | Built `rocc_audio_video`, `rocc_browser_interop`, `NativeWebRtcClient`, `RoccUnitTests`. Policy `CMP0167` warning in `examples/rocc_agent/CMakeLists.txt:60`. |
| **macOS ARM64 Debug** (`-DCMAKE_BUILD_TYPE=Debug`) | **FAIL** (exit `2`) | Not run | **Link failure:** unresolved `SequenceCheckerImpl::ExpectationToString()` (Release `libwebrtc.a` lacks `RTC_DCHECK_IS_ON`) and `std::__Cr::basic_string` ABI symbols (`abi:nqe220106`) from `sdp_ice_utils.cpp.o`, `media_bridge.cpp.o`, `native_bridge.cpp.o`. |
| **macOS ARM64 Release + ASan/UBSan** (`-DROCC_ENABLE_SANITIZERS=ON`) | **FAIL** (exit `2`) | Not run | **Link failure:** unresolved `std::__Cr::basic_string` extern-template symbols when ASan/UBSan inhibits libc++ inlining. Sanitizers are currently non-functional on macOS. |
| **Windows x64 Debug / Release** | Not executed locally | Not executed locally | Host is macOS ARM64; static inspection verified `/MT` vs `/MD` CRT mismatches on `rocc_sdk_unit_tests`, `rocc_browser_interop`, `setup_windows.ps1`, stale `build_sdk.ps1` version (`155.8059.1.0`), and missing `ROCC_WEBRTC_ROOT` handling in `Config.cmake`. |
| **Linux x64 Release** | Not executed locally | Not executed locally | Host is macOS ARM64; static inspection confirms SW-only `CreateBuiltinVideo*Factory()`, synthetic-only `rocc_agent` capture, and `ExceedsMaxWsFrame` non-enforcement. |
| **Static Analysis (`clang-tidy`)** | Unavailable | N/A | `clang-tidy` is not installed in this environment. |
| **Benchmarks** | Unavailable | N/A | No throughput/latency/6-PC scaling benchmark harness exists in the repository. |

---

## 2. Verified Findings (Phase 0 Source Audit)

### Confirmed Defects (Verified Line-by-Line)
1. **F-001 (Critical) — `state_holder` Double-Free on `CreatePeerConnection` Failure**
   - *Verified:* `CreatePeerConnectionInstance` (`src/peer/peer_connection.cpp:269,308-309`) allocates `state_holder`, passes ownership to `cbs.user_data`/`release_user_data`, and calls `delete state_holder` whenever `NativePc_Create` returns `nullptr`. However, `NativePc_Create` (`src/adapters/libwebrtc/native_bridge.cpp:518-534`) already wraps `callbacks` in `NativeObserverBridge`, whose destructor (`src/adapters/libwebrtc/peer/native_observer_bridge.cpp:127-133`) invokes `release_user_data(user_data)` on `CreatePeerConnectionOrError` failure — causing a deterministic double-free.
2. **F-002 (Critical) — Missing `ConvertRtcConfigToApple()` Cleanup on macOS**
   - *Verified:* `NativePc_Create` (`src/adapters/libwebrtc/native_bridge.cpp:524-534`) calls `ConvertRtcConfigToChromium(rtc_cfg)` (`src/signaling/sdp_ice_utils.cpp:75-80`), mutating `std::vector` layouts to Chromium `{begin, size, cap}`, but never calls `ConvertRtcConfigToApple(rtc_cfg)` before `rtc_cfg` destructs on either success or failure paths.
3. **F-003 (Critical) — `FactoryResourceRegistry` Shutdown Use-After-Free**
   - *Verified:* `FactoryResourceRegistry::ReleaseAllBeforeThreadShutdown()` (`src/adapters/libwebrtc/native_internal_handles.h:56-70`) swaps `releasers` into local `pending` and unlocks `mutex` before calling `fn(key)`. A concurrent `DestroyHandle()` (`L43-54`) removes nothing from empty `releasers`, runs `release_fn(handle)`, and executes `delete handle;` while `ReleaseAllBeforeThreadShutdown()` calls `fn(key)` on the deleted pointer.
4. **F-004 (Critical) — Unsynchronized `RoccNativePc::pc` Read/Write Race**
   - *Verified:* `RoccNativePc` (`src/adapters/libwebrtc/native_internal_handles.h:93-102`) lacks a mutex protecting `pc` and `factory`. `NativePc_Close()` (`src/adapters/libwebrtc/native_bridge.cpp:560-582`) sets `pc->pc = nullptr;` concurrently with `NativePc_CreateOffer/Answer/Set*Description/AddIceCandidate/RestartIce/DataChannel/GetStatsSummary` and `media_bridge.cpp` track/transceiver calls.
5. **F-005 (High) — `SdkAudioSource::PushPcm16` Sink Use-After-Free**
   - *Verified:* `SdkAudioSource::PushPcm16` (`src/adapters/libwebrtc/media/media_bridge.cpp:1305-1313`) snapshots raw `AudioTrackSinkInterface*` pointers under `sink_mutex_`, unlocks, and calls `sink->OnData(...)`. Concurrently, `NativeTrack_SetAudioSink` (`L1939-1954`) calls `RemoveSink()` and immediately `track->audio_sink.reset()`, destroying the `SdkAudioSinkBridge` while `PushPcm16` may invoke it.
6. **F-006 (High) — macOS `std::__1` vs `std::__Cr` ODR Violation & Broken Debug/ASan Builds**
   - *Verified:* `CMakeLists.txt:56-59` force-includes `abi_compat.h` (`_LIBCPP_ABI_NAMESPACE __Cr`) on `sdp_ice_utils.cpp`, `native_bridge.cpp`, `media_bridge.cpp`, `native_observer_bridge.cpp`, and `mac_codec_factory.mm`. Those files instantiate `rocc::webrtc::*` types (`Error`, `Result<T>`, `PeerConnectionConfig`, `IceCandidate`, `SessionDescription`) with `std::__Cr` STL layouts while `src/core/` & `src/peer/` compile identical signatures with `std::__1`. Empirically causes link failures in both Debug and ASan/UBSan builds.
7. **F-007 (High) — `SdkAudioDeviceModule::platform_adm_` & `audio_transport_` Synchronization Gaps**
   - *Verified:* `media_bridge.cpp:399-413, 569-734` reads `platform_adm_` (`scoped_refptr`) without `ctrl_mutex_` concurrently with `EnsurePlatformAdmLocked()` / `Terminate()`. `PushRecordedPcm16` (`L938-939`) modifies `external_pcm_only_` / `platform_mic_enabled_` without `ctrl_mutex_` or stopping HW recording, and `Terminate()` never clears `audio_transport_`.
8. **F-011 (Medium) — Windows Build CRT Mismatches, Stale Scripts, & Packaging Gaps**
   - *Verified:* `tests/CMakeLists.txt:7,17,35-40` & `examples/browser_interop/CMakeLists.txt:16-21` link `/MT` `rocc_webrtc_static` into `/MD` executables when `ROCC_BUILD_STATIC=ON`; `setup_windows.ps1` uses `x64-windows-static` (`/MT`) vs `rocc_agent` `/MD`; `scripts/build_sdk.ps1:44` checks `155.8059.1.0` against `157.8103.4.0`; `rocc-webrtc-sdkConfig.cmake.in` fails `find_package()` without `ROCC_WEBRTC_ROOT` when static target is exported; `WebRtcDependency.cmake:21` passes `$<CONFIG>` to `find_library(PATHS)`; root `LICENSE` and `NOTICE` installation are missing.
9. **F-012 (Medium) — Signaling, TLS, Enum, Integer Bounds & Checksum Gaps**
   - *Verified:* `SignalingClient::DispatchIncomingMessage` (`signaling_client.cpp:768-776`) throws uncaught JSON `type_error`; `signaling_winhttp.cpp:139,151-191` ignores `WinHttpSetOption` errors, bypasses HTTP 101 check if `WinHttpQueryHeaders` fails, and lacks CRLF validation / timeouts; Linux WS path sends `>32000` B frames (`signaling_client.cpp:614-620`); `NativePc_Set*Description` (`native_bridge.cpp:624,644`) passes unchecked `int sdp_type`; `VideoFrame` & `PushRecordedPcm16` perform unchecked signed `int` size math; `sync_webrtc.*` & `FetchContent` lack SHA-256 verification.

### Potential Risks Verified as Real Implementation Concerns
- **R-001 (High) — `WebRtcClient::Shutdown()` Lock Inversion & `AttachDataChannel` Lock Scope**:
  - `WebRtcClient::Impl::Shutdown()` (`src/core/webrtc_client.cpp:61-87`) holds `lifecycle_mutex` while calling `pc->Close()` and `NativeFactory_Destroy()` (thread joins). Re-entrant observer callbacks calling `WebRtcClient` methods will deadlock. `AttachDataChannel` (`native_observer_bridge.cpp:155-158`) calls `UnregisterObserver()` inside `dc_mutex_`.
- **R-002 (Medium) — `dc_registrar_` Raw Capture & Unregistered `VideoSource`/`AudioSource`**:
  - `dc_registrar_` (`native_bridge.cpp:544-551`) captures raw `RoccNativePc*`. `RoccNativeVideoSource`/`RoccNativeAudioSource` are excluded from `FactoryResourceRegistry`, letting `SdkAudioSource` retain terminated `adm_` beyond `WebRtcClient::Shutdown()`.

### Findings Reserved for Later Phases (Out of Phase 1 Scope)
- **Phase 2:** VideoFrame pipeline copy/ordering optimizations (`F-008`), `VideoFrameView`/`VideoFrameBuffer` pool, NV12 macOS capture, ADM Global/ExternalPcm decoupling for 6-PC (`A-001`), per-PC Console adaptation (`A-002`).
- **Phase 3:** Removing `Native*Handle()` from core headers (`F-009`), first-class `DataChannel` handle (`F-010`), expanded `DiagnosticsSnapshot` & codec capability APIs (`F-013`).
- **Phase 4:** GPU-native `CVPixelBufferRef` & `ID3D11Texture2D`, Windows decoder NV12 & fallback fixes (`F-013`).
- **Phase 5:** `examples/rocc_agent` 6-PC refactor, 8h endurance soak, multi-PC benchmark suite.

---

## 3. Proposed Phase 1 Implementation Order & Dependencies

1. **Group 1A — macOS `abi_compat` ODR Separation + Debug/ASan Build Fix + `ConvertRtcConfigToApple` (`F-006`, `F-002`)**
   - *Rationale:* Restoring `macos-debug` and `-DROCC_ENABLE_SANITIZERS=ON` first allows ASan+UBSan validation on every subsequent Phase 1 concurrency fix. Separating C-ABI POD structs from `abi_compat.h` (`__Cr`) also fixes `ConvertRtcConfigToApple()` cleanly by eliminating `std::vector` layout swizzling or enclosing it cleanly inside a single non-ODR C-ABI leaf.
2. **Group 1B — `PeerConnection` Creation Ownership & `RoccNativePc` Mutexing (`F-001`, `F-004`)**
   - *Dependencies:* Group 1A (for ASan validation).
3. **Group 1C — `FactoryResourceRegistry` Safe Teardown + `WebRtcClient::Shutdown` Lock Release + `dc_registrar_`/Source Registry (`F-003`, `R-001`, `R-002`)**
   - *Dependencies:* Group 1B.
4. **Group 1D — `SdkAudioSource` Sink Lifetime & `SdkAudioDeviceModule` Synchronization (`F-005`, `F-007`)**
   - *Dependencies:* Group 1C (`AudioSource` registry safety).
5. **Group 1E — Windows CRT/Packaging/Version Scripts + Notices (`F-011`)**
   - *Dependencies:* Group 1A (`CMakeLists.txt` tidy).
6. **Group 1F — Signaling, TLS, Input Validation, Integer Bounds & Download Integrity (`F-012`)**
   - *Dependencies:* Independent of SDK bridge changes; can validate cleanly in parallel tests.
7. **Group 1G — Phase 1 Concurrency & Regression Tests + Full macOS Release/Debug/ASan Verification + Reports**

---

## 4. Key Architectural Risks & Constraints
- **`abi_compat.h` vs `libwebrtc.a` (`__Cr`) on macOS**: Because prebuilt `libwebrtc.a` hides Chromium LLVM `libc++` symbols (`std::__Cr`), `extern template class std::basic_string<char>` in Apple's `<string>` generates undefined external references under `-O0` (Debug) or `-fsanitize=address`. Defining `_LIBCPP_DISABLE_EXTERN_TEMPLATE` and matching `-DNDEBUG` on the isolated `libwebrtc` adapter TUs (while ensuring adapter TUs NEVER expose or share `std::string`/`std::vector` types with core `std::__1` TUs) solves both ODR and Debug/ASan linking without recompiling `libwebrtc.a`.
- **Real-Time Audio Path Safety (`F-005`, `F-007`)**: Any synchronization added to `SdkAudioSource::PushPcm16` or `SdkAudioDeviceModule` must **never** acquire blocking control mutexes inside CoreAudio/WASAPI `RecordedDataIsAvailable` / `NeedMorePlayData` callbacks.
- **Cross-Platform Test Limits**: Windows x64 and Linux x64 changes in Group 1E/1F will be verified carefully by inspection and cross-platform CMake rules on macOS, and explicitly marked as needing native Windows/Linux CI execution (`Rule 7`).
