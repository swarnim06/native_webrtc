# ADR 0001: C++20 Requirement, Prebuilt `libwebrtc`, and Adapter ABI Boundary

- **Status**: Accepted (updated for Shiguredo M161 on Windows and macOS)

## Context
1. Windows x64 and macOS arm64 are pinned to `M161.8219.0.0`; Linux x64 remains on `M157.8103.4.0` and is outside this migration.
2. Starting with Shiguredo M156, Windows prebuilt archives use `clang-cl` and Chromium's bundled `libc++`, not the MSVC STL. Downstream Windows builds require a compatible Clang/libc++ toolchain and matching headers.
3. M160+ uses the modern PeerConnectionFactory threading API without a dedicated worker thread. ADM dispatch is routed through the network thread.
4. The SDK keeps libwebrtc types out of public headers and isolates native calls behind the internal adapter boundary.

## Decision
1. Pin Windows x64 and macOS arm64 to Shiguredo `M161.8219.0.0`.
2. Keep Linux x64 pinned to `M157.8103.4.0`; Linux is not part of this migration.
3. On Windows, use `clang-cl`, Ninja, matching Chromium libc++ headers (including `__config_site`), and static CRT (`/MT`). Set `ROCC_WEBRTC_CLANG_CL`, `ROCC_NINJA`, and `ROCC_WEBRTC_LIBCXX_INCLUDE_DIR`.
4. On macOS, retain the existing Chromium libc++ ABI isolation for adapter translation units.
5. Route ADM operations through the network thread for the modern factory API; retain the legacy worker-thread fallback only for older API builds.

## Consequences
- Windows downstream consumers must use compatible `clang-cl` + Chromium libc++ and static CRT. This is a toolchain/ABI migration, not a drop-in MSVC-STL update.
- Delete existing Windows build directories when switching from Visual Studio to Ninja.
- Validate M161 on real Windows and macOS systems before merging.
