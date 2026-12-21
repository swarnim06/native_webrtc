# Resolves prebuilt libwebrtc artifacts and exposes LibWebRTC::LibWebRTC.

if(NOT ROCC_WEBRTC_ROOT)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libwebrtc/include/api/peer_connection_interface.h")
        set(ROCC_WEBRTC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libwebrtc" CACHE PATH "Path to prebuilt libwebrtc")
    else()
        set(ROCC_WEBRTC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webrtc" CACHE PATH "Path to prebuilt libwebrtc")
    endif()
endif()

find_path(ROCC_WEBRTC_INCLUDE_DIR
    NAMES "api/peer_connection_interface.h"
    PATHS "${ROCC_WEBRTC_ROOT}/include"
    NO_DEFAULT_PATH
)

find_library(ROCC_WEBRTC_LIBRARY
    NAMES webrtc libwebrtc
    PATHS
        "${ROCC_WEBRTC_ROOT}/lib"
        "${ROCC_WEBRTC_ROOT}/lib/x64/Release"
        "${ROCC_WEBRTC_ROOT}/lib/x64/Debug"
        "${ROCC_WEBRTC_ROOT}/obj"
    NO_DEFAULT_PATH
)

if(NOT ROCC_WEBRTC_INCLUDE_DIR OR NOT ROCC_WEBRTC_LIBRARY)
    message(FATAL_ERROR
        "Prebuilt libwebrtc not found under ROCC_WEBRTC_ROOT='${ROCC_WEBRTC_ROOT}'. "
        "Run scripts/sync_webrtc.sh (macOS/Linux) or scripts/sync_webrtc.ps1 (Windows), "
        "or pass -DROCC_WEBRTC_ROOT=/path/to/libwebrtc.")
endif()

message(STATUS "[rocc-webrtc] Using libwebrtc headers: ${ROCC_WEBRTC_INCLUDE_DIR}")
message(STATUS "[rocc-webrtc] Using libwebrtc library: ${ROCC_WEBRTC_LIBRARY}")

if(NOT TARGET LibWebRTC::LibWebRTC)
    add_library(LibWebRTC::LibWebRTC INTERFACE IMPORTED)

    set(_rocc_webrtc_includes
        "${ROCC_WEBRTC_INCLUDE_DIR}"
        "${ROCC_WEBRTC_INCLUDE_DIR}/third_party/abseil-cpp"
        "${ROCC_WEBRTC_INCLUDE_DIR}/third_party/libyuv/include"
    )

    if(APPLE)
        list(APPEND _rocc_webrtc_includes
            "${ROCC_WEBRTC_INCLUDE_DIR}/sdk/objc"
            "${ROCC_WEBRTC_INCLUDE_DIR}/sdk/objc/base"
        )
    endif()

    set_target_properties(LibWebRTC::LibWebRTC PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_rocc_webrtc_includes}"
    )

    set(_rocc_webrtc_links "${ROCC_WEBRTC_LIBRARY}")
    set(_rocc_webrtc_defs "")

    if(WIN32)
        list(APPEND _rocc_webrtc_defs
            WEBRTC_WIN
            NOMINMAX
            WIN32_LEAN_AND_MEAN
            _CRT_SECURE_NO_WARNINGS
        )
        list(APPEND _rocc_webrtc_links
            ws2_32.lib
            secur32.lib
            crypt32.lib
            iphlpapi.lib
            dmoguids.lib
            wmcodecdspuuid.lib
            amstrmid.lib
            msdmo.lib
            strmiids.lib
            d3d11.lib
            dxgi.lib
            mf.lib
            mfplat.lib
            mfreadwrite.lib
            mfuuid.lib
            user32.lib
            gdi32.lib
            winmm.lib
            ole32.lib
            oleaut32.lib
            synchronization.lib
        )
    elseif(APPLE)
        list(APPEND _rocc_webrtc_defs WEBRTC_POSIX WEBRTC_MAC)
        set(_mac_frameworks
            Foundation
            AppKit
            QuartzCore
            IOSurface
            Metal
            MetalKit
            AVFoundation
            CoreAudio
            AudioToolbox
            CoreVideo
            CoreMedia
            CoreGraphics
            ScreenCaptureKit
            VideoToolbox
            Security
            SystemConfiguration
        )
        foreach(_fw IN LISTS _mac_frameworks)
            find_library(_fw_path_${_fw} ${_fw} REQUIRED)
            list(APPEND _rocc_webrtc_links "${_fw_path_${_fw}}")
        endforeach()
        # M161's prebuilt libwebrtc.a references __cxa_rethrow_primary_exception from libc++abi.
        list(APPEND _rocc_webrtc_links c++abi pthread dl)
        set_target_properties(LibWebRTC::LibWebRTC PROPERTIES
            INTERFACE_LINK_OPTIONS "-Wl,-ObjC"
        )
    elseif(UNIX)
        list(APPEND _rocc_webrtc_defs WEBRTC_POSIX WEBRTC_LINUX)
        list(APPEND _rocc_webrtc_links pthread dl)
    endif()

    set_target_properties(LibWebRTC::LibWebRTC PROPERTIES
        INTERFACE_COMPILE_DEFINITIONS "${_rocc_webrtc_defs}"
        INTERFACE_LINK_LIBRARIES "${_rocc_webrtc_links}"
    )
endif()
