# Third-Party Notices & Attributions

This repository (`rocc-webrtc-sdk` and companion examples) links or consumes the following third-party software components:

1. **Google `libwebrtc` (`M161.8219.0.0` on macOS arm64/Windows x64; `M157.8103.4.0` on Linux x64 via `shiguredo/webrtc-build`)**
   - License: BSD-3-Clause (plus embedded third-party components including Abseil Apache-2.0, BoringSSL, libyuv, Opus, libvpx, libaom, dav1d, etc.)
   - Full upstream attribution notice: [`third_party/webrtc/NOTICE`](third_party/webrtc/NOTICE) (packaged into `share/doc/rocc-webrtc-sdk/webrtc-NOTICE` when installed).

2. **Boost (`Boost.Beast`, `Boost.Asio`, `Boost.System`)** *(used by `examples/rocc_agent`)*
   - License: Boost Software License 1.0 (BSL-1.0)

3. **`nlohmann/json`** *(used by `examples/rocc_agent`)*
   - License: MIT License

4. **OpenSSL** *(used on Linux by `examples/rocc_agent`)*
   - License: Apache License 2.0

5. **GoogleTest** *(used by `tests/`)*
   - License: BSD-3-Clause

*(Note: A top-level proprietary/open-source repository `LICENSE` file should be explicitly confirmed and added by the repository owner prior to external distribution.)*
