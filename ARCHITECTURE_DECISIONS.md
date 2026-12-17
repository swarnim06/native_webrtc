# Architecture Decisions (`native_webrtc`)

This document records significant technical decisions discovered or established while implementing the audit remediation roadmap.

---

## ADR-001: Isolate `std::__Cr` ABI Translation Units Strictly Behind POD/C Interfaces on macOS (Resolves F-006)

- **Context:** Prebuilt Google `libwebrtc.a` (`M157.8103.4.0`) on macOS is compiled with Chromium's bundled libc++ (`_LIBCPP_ABI_NAMESPACE __Cr`, `-DNDEBUG`). Previously, `src/platform/common/abi_compat.h` was force-included into `libwebrtc` adapter TUs (`native_bridge.cpp`, `media_bridge.cpp`, `native_observer_bridge.cpp`, `sdp_ice_utils.cpp`, `mac_codec_factory.mm`) while those files also included public `rocc/webrtc/*.h` headers containing `std::string` and `std::vector` parameters. Public SDK core TUs (`src/core/*`, `src/peer/*`) used Apple system libc++ (`std::__1`), causing cross-ABI ODR violations and link failures in `Debug` (`SequenceCheckerImpl`, `std::__Cr::basic_string` extern templates) and `-DROCC_ENABLE_SANITIZERS=ON`.
- **Decision:**
  1. Remove all `rocc/webrtc/*.h` public header includes from `ROCC_WEBRTC_ADAPTER_SOURCES` (`native_bridge.h` exposes only C-style POD structs `NativePcConfig`, `NativeStatus`, and pure-POD enum constants in `src/adapters/libwebrtc/native_enums.h`).
  2. Move `webrtc_types` enum helpers and `sdp_ice_utils` public SDK signatures out of adapter ABI scope; verify 1:1 enum equivalence with `static_assert` in `src/core/webrtc_types.cpp`.
  3. Define `_LIBCPP_DISABLE_EXTERN_TEMPLATE=1` and `NDEBUG=1` inside `abi_compat.h` for `__APPLE__` adapter TUs, and explicitly instantiate non-inline `std::__Cr::basic_string<char>` extern-template members + `operator+` in `src/platform/macos/abi_string_compat.cpp`.
- **Consequences:** Both `Debug`, `Debug+ASan+UBSan`, and `Release` targets build and link cleanly on macOS ARM64 with zero STL cross-ABI ODR violations. When upgrading `libwebrtc.a` in the future, `abi_string_compat.cpp` should be re-checked against any new `__Cr` template symbols referenced at `-O0`.

---

## ADR-002: Keep `RTCConfiguration` in Chromium Vector Layout Through Out-of-Line Destruction on macOS (Revises F-002)

- **Context:** Audit finding `F-002` flagged that `NativePc_Create()` called `ConvertRtcConfigToChromium(rtc_cfg)` without calling `ConvertRtcConfigToApple(rtc_cfg)` before `rtc_cfg` went out of scope.
- **Empirical Finding Under ASan:** Calling `ConvertRtcConfigToApple(rtc_cfg)` before `rtc_cfg` destruction caused an immediate ASan segmentation fault inside `webrtc::PeerConnectionInterface::RTCConfiguration::~RTCConfiguration()` and `IceServer::~IceServer()`. Disassembly/source inspection confirms those destructors live out-of-line inside `libwebrtc.a` (`peer_connection_interface.cc`), compiled with Chromium `__Cr` `std::vector` (`{__begin_, __end_, __cap_}`). `ConvertRtcConfigToChromium` converts Apple's compressed-pair layout in-place so `CreatePeerConnectionOrError` AND out-of-line `~RTCConfiguration()` read matching Chromium pointers.
- **Decision:** Keep `ConvertRtcConfigToChromium(rtc_cfg)` once in `NativePc_Create()` (including all error paths via stack unwind of `rtc_cfg` matching `libwebrtc.a` destructors) and explicitly document why `ConvertRtcConfigToApple()` must NOT be called before `~RTCConfiguration()`. Remove unused `ScopedRtcConfigChromiumGuard` restoration.
- **Consequences:** Prevents double/corrupt vector pointer frees on ICE server configs with multiple STUN/TURN URLs under ASan/UBSan. Any future `libwebrtc` upgrade compiled with a different `libc++` layout must re-verify `abi_compat.h` vector field offsets.

---

## ADR-003: Transfer Single Ownership of `state_holder` / `user_data` Unconditionally to `NativePc_Create` (Resolves F-001)

- **Context:** `CreatePeerConnectionInstance()` allocated `PeerConnectionObserverStateHolder*`, populated `callbacks.user_data`, and called `delete state_holder` if `NativePc_Create()` returned `nullptr`. Meanwhile `NativePc_Create()` already passed `callbacks` into `rtc::make_ref_counted<NativeObserverBridge>(callbacks)`, whose destructor freed `callbacks.user_data` on failure — double-freeing `state_holder`.
- **Decision:** Wrap `callbacks->user_data` in a `ScopedUserDataGuard` at entry of `NativePc_Create()`. If `NativePc_Create` fails before handing `callbacks` to `NativeObserverBridge`, the guard calls `release_user_data`. Once `NativeObserverBridge` constructs, the guard releases ownership so `NativeObserverBridge` alone destroys `user_data`. Callers (`peer_connection.cpp`) never delete `state_holder` after calling `NativePc_Create`.
- **Consequences:** Exactly one owner exists along every success and failure edge.

---

## ADR-004: Per-Handle `in_flight` Teardown Barrier in `FactoryResourceRegistry` Instead of Global Destruction Lock (Resolves F-003, R-002)

- **Context:** Swapping all releasers out of `FactoryResourceRegistry` and releasing them unlocked allowed `DestroyHandle()` to `delete` a handle concurrently while `ReleaseAllBeforeThreadShutdown()` invoked its releaser on the raw pointer. Conversely, holding `registry->mutex` during `pc->Close()` or `Factory` release would risk lock-inversion deadlocks with re-entrant observers (`R-001`).
- **Decision:** Store per-entry `{releaser, in_flight}` records under `FactoryResourceRegistry::mutex` plus a `std::condition_variable`. `ReleaseAllBeforeThreadShutdown()` marks one handle `in_flight = true`, unlocks `mutex`, invokes `releaser(key)`, re-locks to erase `key`, and notifies `cv`. `DestroyHandle(key)`:
  - Waits on `cv` while `key` is `in_flight` (wait runs only against the specific handle being released outside `mutex`),
  - If still present in `releasers`, takes ownership and runs `release_fn(key)` outside `mutex`, then deletes `key`;
  - If already erased by shutdown, skips `release_fn` and safely deletes `key`.
  Register `RoccNativeVideoSource` and `RoccNativeAudioSource` in `FactoryResourceRegistry` as well (`SdkAudioSource::DetachAdm()` clears `adm_`).
- **Consequences:** Zero UAFs, zero double releases, zero locks held across libwebrtc teardown calls, and `WebRtcClient::Shutdown()` releases `lifecycle_mutex` before closing PCs or calling `NativeFactory_Destroy()`.

---

## ADR-005: Non-Blocking Real-Time Audio Paths via `atomic<int>` In-Flight Dispatch Tracking & Control Snapshot Locking (Resolves F-005, F-007)

- **Context:** `SdkAudioSource::PushPcm16()` iterates registered `AudioTrackSinkInterface*` objects, while `NativeTrack_SetAudioSink()` removes and resets the sink. Acquiring `sink_mutex_` across `sink->OnData()` or `ctrl_mutex_` inside OS real-time CoreAudio/WASAPI callbacks (`RecordedDataIsAvailable` / `NeedMorePlayData`) violates real-time audio constraints (`Rule 4`).
- **Decision:**
  1. `SdkAudioSource` holds `sink_mutex_` only long enough to copy its sink vector and increment `active_dispatches_` (saving `dispatch_thread_`), then invokes `sink->OnData()` unlocked. `RemoveSink()` waits on `sink_cv_` until `active_dispatches_ == 0` (guarded against deadlocking if invoked re-entrantly from `OnData` on the same thread).
  2. `SdkAudioDeviceModule` protects `platform_adm_` and `audio_transport_` state transitions with `ctrl_mutex_` + `CopyPlatformAdm()`, waits for `active_pcm_pushes_` to drain in `Terminate()` before clearing `audio_transport_` and shutting down `platform_adm_` unlocked, and uses lock-free atomics inside CoreAudio/WASAPI callbacks. `PushRecordedPcm16()` takes `ctrl_mutex_` only in its external-PCM producer path to stop hardware recording once on transition.
- **Consequences:** Sink destruction never races with concurrent `OnData()` execution, while real-time OS audio callbacks remain free of mutex waits.

---

## ADR-006: Bounded CPU VideoFrame Allocation Guard (Part of F-012)

- **Context:** While testing overflow rejection in `VideoFrame`, `100000 x 100000` `RGBA` passed signed `int` overflow checks (`100000 * 4` fits `int`, `40 GB` fits 64-bit `size_t`), triggering a 40 GB `std::vector::resize` hang.
- **Decision:** Cap `VideoFrame::PrepareI420`/`PrepareNV12`/`PreparePacked` dimensions at `16384` per axis (`ValidI420Dims`) and total frame allocation at `512 MiB` (`kMaxPreparedFrameBytes`), using `CheckedMulSize` and `CheckedAddSize` across all three prepare helpers and `IsValid()`.
- **Consequences:** Supports up to 16K/8K packed or planar frames cleanly while failing fast (`IsValid() == false`, empty buffer) on malformed or DoS-sized dimensions.

---

## ADR-007: Windows CRT Alignment — Static Native Core (`/MT`) Paired With Dynamic SDK DLL Boundary (`/MD`) (Resolves F-011)

- **Context:** Prebuilt Windows `libwebrtc.lib` uses `/MT` (`LIBCMT`), whereas downstream MSVC applications typically link `/MD` (`MSVCRT`). Linking `/MT` `rocc_webrtc_static` directly into `/MD` test/example targets caused `LNK2038` mismatches.
- **Decision:** When `ROCC_BUILD_SHARED=ON`, Windows tests, examples, and `rocc-webrtc-sdkConfig.cmake.in` (`find_package(rocc-webrtc-sdk)` without `ROCC_WEBRTC_ROOT`) link `rocc::webrtc_shared` (`/MD` DLL encapsulating `/MT` `libwebrtc.lib`), avoiding propagating `LibWebRTC::LibWebRTC` as a required transitive dependency of installed shared consumers. When only static builds are configured on MSVC, tests align `CMAKE_MSVC_RUNTIME_LIBRARY` and `gtest_force_shared_crt` to `/MT`. `setup_windows.ps1` uses `x64-windows` (`/MD`) triplet consistent with `NativeWebRtcClient`.
- **Consequences:** Downstream shared consumers need only SDK headers + import library/DLL without needing `libwebrtc` headers or matching `/MT`.

---

## ADR-008: Pin Windows Prebuilt `libwebrtc` to `M155.8059.1.0` While Retaining `M157.8103.4.0` on macOS/Linux

- **Context:** Live Windows EC2 compilation on MSVC 2022 (`cl.exe` `14.44.35207`) confirmed that `shiguredo/webrtc-build` `m157.8103.4.0` (`webrtc.windows_x86_64.zip`) compiles `webrtc.lib` with `clang-cl` and Chromium's bundled `libc++` (`std::__Cr`), causing 20 `LNK2019` unresolved externals when linked against MSVC STL in `rocc_webrtc_native.dll` (`ADR 0001`).
- **Decision:** Keep Windows x64 pinned to `M155.8059.1.0` (built with `use_custom_libcxx=false`, MSVC STL compatible) across `scripts/sync_webrtc.ps1`, `scripts/build_sdk.ps1`, `examples/rocc_agent/tools/setup_webrtc.ps1`, `examples/rocc_agent/tools/setup_windows.ps1`, and `src/core/webrtc_version.cpp`, while retaining `M157.8103.4.0` on macOS/Linux.
- **Consequences:** Both `rocc_webrtc_static.lib` (`/MT`) and `rocc_webrtc_native.dll` + `rocc_webrtc.dll` (`/MD`) compile and link cleanly with standard Visual Studio `cl.exe` without requiring `clang-cl`.
