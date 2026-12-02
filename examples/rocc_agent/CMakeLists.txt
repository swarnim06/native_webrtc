cmake_minimum_required(VERSION 3.16)
project(NativeWebRtcClient LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Add Homebrew search paths on macOS
if(APPLE)
    list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew" "/usr/local")
endif()

# ==============================================================================
# Configuration Options
# ==============================================================================
option(ENABLE_UI "Build with Win32 UI video display (Windows only, disable for headless mode)" ON)
if(NOT DEFINED WEBRTC_ROOT_DIR)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/webrtc/include/api/peer_connection_interface.h")
        set(WEBRTC_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/webrtc" CACHE PATH "Path to precompiled libwebrtc SDK directory")
    else()
        set(WEBRTC_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webrtc" CACHE PATH "Path to precompiled libwebrtc SDK directory")
    endif()
endif()

# ==============================================================================
# Platform Definitions & Compiler Flags
# ==============================================================================
if(WIN32)
    # Critical WebRTC flags for Windows MSVC:
    # 1. WEBRTC_WIN: Required for WebRTC platform abstraction layers.
    # 2. NOMINMAX & WIN32_LEAN_AND_MEAN: Prevent Windows.h from defining min/max macros that break std::min/std::max.
    # 3. _ITERATOR_DEBUG_LEVEL=0: WebRTC precompiled static binaries (e.g. from Shiguredo)
    #    are almost universally compiled with _ITERATOR_DEBUG_LEVEL=0. Mixing IDL levels causes link-time mismatch errors (LNK2038).
    # 4. _CRT_SECURE_NO_WARNINGS: Suppress MSVC deprecation warnings for standard C functions.
    add_compile_definitions(
        WEBRTC_WIN
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
    )

    if(MSVC)
        # Match runtime library to your libwebrtc build (Typically /MT for static standalone WebRTC builds or /MD for dynamic)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")
        # Enable multi-processor compilation and standards conformance
        add_compile_options(/MP /permissive- /utf-8)
    endif()
elseif(APPLE)
    # Critical WebRTC flags for macOS:
    add_compile_definitions(
        WEBRTC_POSIX
        WEBRTC_MAC
    )
    add_compile_options(
        -fvisibility=hidden 
        -Wno-deprecated-declarations 
        -Wno-nullability-completeness
        -include ${CMAKE_CURRENT_SOURCE_DIR}/include/mac_libcxx_abi.h
    )
    if(EXISTS "/opt/homebrew/opt/openssl@3")
        set(OPENSSL_ROOT_DIR "/opt/homebrew/opt/openssl@3")
    endif()
endif()

# ==============================================================================
# Dependency Resolution: WebRTC Precompiled SDK
# ==============================================================================
# Expected directory layout for WEBRTC_ROOT_DIR:
#   WEBRTC_ROOT_DIR/
#     ├── include/             (webrtc headers, e.g., api/, rtc_base/, etc.)
#     │     └── third_party/   (abseil-cpp, libyuv, etc.)
#     └── lib/
#           └── webrtc.lib (Windows) or libwebrtc.a (macOS)

find_path(WEBRTC_INCLUDE_DIR
    NAMES "api/peer_connection_interface.h"
    PATHS "${WEBRTC_ROOT_DIR}/include"
    DOC "WebRTC headers directory"
)

find_library(WEBRTC_LIBRARY
    NAMES webrtc libwebrtc
    PATHS 
        "${WEBRTC_ROOT_DIR}/lib"
        "${WEBRTC_ROOT_DIR}/lib/x64/$<CONFIG>"
        "${WEBRTC_ROOT_DIR}/obj"
    DOC "WebRTC static library"
)

# ==============================================================================
# Dependencies: Boost (Beast/Asio), OpenSSL & nlohmann_json
# ==============================================================================
find_package(Boost 1.70 REQUIRED COMPONENTS system)
find_package(nlohmann_json CONFIG QUIET)
find_path(NLOHMANN_JSON_FALLBACK_INCLUDE_DIR
    NAMES "nlohmann/json.hpp"
    PATHS
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/nlohmann/include"
)
if(UNIX AND NOT APPLE)
    find_package(OpenSSL REQUIRED)
endif()

# ==============================================================================
# Target Definition
# ==============================================================================
set(CORE_SOURCES
    src/rocc_protocol.cpp
    src/peer_session.cpp
    src/capture_source.cpp
    src/webrtc_client.cpp
    src/vcm_capturer.cpp
    src/video_renderer.cpp
    src/signaling_client.cpp
)

if(APPLE)
    list(APPEND CORE_SOURCES
        src/signaling_macos.mm
        src/capture_macos.mm
        src/codec_factory_macos.mm
    )
    list(APPEND HEADERS
        include/signaling_macos.h
        include/capture_macos.h
        include/codec_factory_macos.h
    )
    set_source_files_properties(
        src/signaling_macos.mm
        src/capture_macos.mm
        src/codec_factory_macos.mm
        PROPERTIES COMPILE_FLAGS "-x objective-c++ -fobjc-arc"
    )
elseif(WIN32)
    list(APPEND CORE_SOURCES src/signaling_winhttp.cpp)
    list(APPEND HEADERS include/signaling_winhttp.h)
endif()

set(SOURCES
    src/main.cpp
    ${CORE_SOURCES}
)

set(HEADERS
    include/rocc_signaling_types.h
    include/rocc_protocol.h
    include/peer_session.h
    include/capture_source.h
    include/webrtc_client.h
    include/vcm_capturer.h
    include/video_renderer.h
    include/signaling_client.h
)

if(WIN32 AND ENABLE_UI)
    list(APPEND SOURCES src/win32_window.cpp)
    list(APPEND HEADERS include/win32_window.h)
    add_compile_definitions(ENABLE_WIN32_UI=1)
else()
    add_compile_definitions(ENABLE_WIN32_UI=0)
endif()

add_executable(NativeWebRtcClient ${SOURCES} ${HEADERS})

target_include_directories(NativeWebRtcClient PRIVATE
    include
    ${WEBRTC_INCLUDE_DIR}
    ${WEBRTC_INCLUDE_DIR}/third_party/abseil-cpp
    ${WEBRTC_INCLUDE_DIR}/third_party/libyuv/include
    ${Boost_INCLUDE_DIRS}
)

if(APPLE)
    target_include_directories(NativeWebRtcClient PRIVATE
        ${WEBRTC_INCLUDE_DIR}/sdk/objc
        ${WEBRTC_INCLUDE_DIR}/sdk/objc/base
        /opt/homebrew/include
        /usr/local/include
    )
    target_link_directories(NativeWebRtcClient PRIVATE
        /opt/homebrew/lib
        /usr/local/lib
    )
endif()

# ==============================================================================
# Link Libraries
# ==============================================================================
if(WIN32)
    set(WEBRTC_WIN_SYS_LIBS
        ws2_32.lib        # Winsock networking
        secur32.lib       # Security / TLS
        crypt32.lib       # Windows Cryptography API
        iphlpapi.lib      # IP Helper API (network adapter discovery)
        dmoguids.lib      # DirectX Media Objects GUIDs
        wmcodecdspuuid.lib # Windows Media Codec DSP UUIDs
        amstrmid.lib      # ActiveMovie stream interfaces
        msdmo.lib         # DMO runtime
        strmiids.lib      # DirectShow filter & interface GUIDs
        d3d11.lib         # Direct3D 11 (hardware acceleration / capture)
        dxgi.lib          # DirectX Graphics Infrastructure
        user32.lib        # Win32 Windowing & messages
        gdi32.lib         # Win32 GDI (used by renderer/window)
        winmm.lib         # Windows Multimedia timer & audio
        winhttp.lib       # Native Windows Schannel WebSocket client
    )

    target_link_libraries(NativeWebRtcClient PRIVATE
        ${WEBRTC_LIBRARY}
        ${WEBRTC_WIN_SYS_LIBS}
        Boost::system
    )
elseif(APPLE)
    find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
    find_library(AVFOUNDATION_FRAMEWORK AVFoundation REQUIRED)
    find_library(COREAUDIO_FRAMEWORK CoreAudio REQUIRED)
    find_library(AUDIOTOOLBOX_FRAMEWORK AudioToolbox REQUIRED)
    find_library(COREVIDEO_FRAMEWORK CoreVideo REQUIRED)
    find_library(COREMEDIA_FRAMEWORK CoreMedia REQUIRED)
    find_library(COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
    find_library(APPKIT_FRAMEWORK AppKit REQUIRED)
    find_library(QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
    find_library(IOSURFACE_FRAMEWORK IOSurface REQUIRED)
    find_library(METAL_FRAMEWORK Metal REQUIRED)
    find_library(METALKIT_FRAMEWORK MetalKit REQUIRED)
    find_library(SCREENCAPTUREKIT_FRAMEWORK ScreenCaptureKit REQUIRED)
    find_library(VIDEOTOOLBOX_FRAMEWORK VideoToolbox REQUIRED)
    find_library(SECURITY_FRAMEWORK Security REQUIRED)
    find_library(SYSTEMCONFIGURATION_FRAMEWORK SystemConfiguration REQUIRED)

    target_link_libraries(NativeWebRtcClient PRIVATE
        ${WEBRTC_LIBRARY}
        ${FOUNDATION_FRAMEWORK}
        ${APPKIT_FRAMEWORK}
        ${QUARTZCORE_FRAMEWORK}
        ${IOSURFACE_FRAMEWORK}
        ${METAL_FRAMEWORK}
        ${METALKIT_FRAMEWORK}
        ${AVFOUNDATION_FRAMEWORK}
        ${COREAUDIO_FRAMEWORK}
        ${AUDIOTOOLBOX_FRAMEWORK}
        ${COREVIDEO_FRAMEWORK}
        ${COREMEDIA_FRAMEWORK}
        ${COREGRAPHICS_FRAMEWORK}
        ${SCREENCAPTUREKIT_FRAMEWORK}
        ${VIDEOTOOLBOX_FRAMEWORK}
        ${SECURITY_FRAMEWORK}
        ${SYSTEMCONFIGURATION_FRAMEWORK}
        Boost::system
        pthread
        dl
    )
    target_link_options(NativeWebRtcClient PRIVATE "-Wl,-ObjC")
endif()

if(UNIX AND NOT APPLE AND OpenSSL_FOUND)
    target_link_libraries(NativeWebRtcClient PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_include_directories(NativeWebRtcClient PRIVATE ${OPENSSL_INCLUDE_DIR})
    target_compile_definitions(NativeWebRtcClient PRIVATE HAVE_OPENSSL=1)
endif()

if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(NativeWebRtcClient PRIVATE nlohmann_json::nlohmann_json)
elseif(NLOHMANN_JSON_FALLBACK_INCLUDE_DIR)
    target_include_directories(NativeWebRtcClient PRIVATE ${NLOHMANN_JSON_FALLBACK_INCLUDE_DIR})
endif()

enable_testing()
add_executable(RoccUnitTests
    tests/rocc_unit_tests.cpp
    src/rocc_protocol.cpp
    src/peer_session.cpp
)
target_include_directories(RoccUnitTests PRIVATE
    include
    ${WEBRTC_INCLUDE_DIR}
    ${WEBRTC_INCLUDE_DIR}/third_party/abseil-cpp
)
if(APPLE)
    target_include_directories(RoccUnitTests PRIVATE
        /opt/homebrew/include
        /usr/local/include
    )
    target_link_libraries(RoccUnitTests PRIVATE
        ${WEBRTC_LIBRARY}
        ${FOUNDATION_FRAMEWORK}
        ${AVFOUNDATION_FRAMEWORK}
        ${COREAUDIO_FRAMEWORK}
        ${AUDIOTOOLBOX_FRAMEWORK}
        ${COREVIDEO_FRAMEWORK}
        ${COREMEDIA_FRAMEWORK}
        ${COREGRAPHICS_FRAMEWORK}
        ${SECURITY_FRAMEWORK}
        ${SYSTEMCONFIGURATION_FRAMEWORK}
        pthread
        dl
    )
elseif(WIN32)
    target_link_libraries(RoccUnitTests PRIVATE ${WEBRTC_LIBRARY} ${WEBRTC_WIN_SYS_LIBS})
endif()
if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(RoccUnitTests PRIVATE nlohmann_json::nlohmann_json)
elseif(NLOHMANN_JSON_FALLBACK_INCLUDE_DIR)
    target_include_directories(RoccUnitTests PRIVATE ${NLOHMANN_JSON_FALLBACK_INCLUDE_DIR})
endif()
add_test(NAME RoccUnitTests COMMAND RoccUnitTests)

