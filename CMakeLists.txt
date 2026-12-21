cmake_minimum_required(VERSION 3.21)
cmake_policy(SET CMP0091 NEW)
project(rocc_webrtc_sdk VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(APPLE)
    list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew" "/usr/local")
endif()

option(ROCC_BUILD_STATIC "Build static rocc_webrtc_static library" ON)
option(ROCC_BUILD_SHARED "Build shared rocc_webrtc_shared library" ON)
option(ROCC_BUILD_TESTS "Build GoogleTest unit and integration suite" ON)
option(ROCC_BUILD_EXAMPLES "Build example applications (including examples/rocc_agent)" OFF)
option(ROCC_ENABLE_SANITIZERS "Enable ASan/UBSan on non-MSVC targets" OFF)
set(ROCC_SANITIZER_MODE "" CACHE STRING "Sanitizer mode on non-MSVC targets (NONE, ASAN_UBSAN, ASAN, UBSAN, TSAN)")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(PlatformConfig)
include(CompilerOptions)
include(Sanitizers)
include(WebRtcDependency)
include(ExportTargets)
include(Packaging)

set(ROCC_WEBRTC_PUBLIC_CORE_SOURCES
    src/common/logger.cpp
    src/core/advanced_native_access.cpp
    src/core/webrtc_client.cpp
    src/core/webrtc_types.cpp
    src/core/webrtc_version.cpp
    src/media/media_stream.cpp
    src/media/audio/audio_source.cpp
    src/media/audio/audio_track.cpp
    src/media/video/video_frame.cpp
    src/media/video/video_source.cpp
    src/media/video/video_track.cpp
    src/peer/data_channel.cpp
    src/peer/peer_connection.cpp
    src/peer/rtp_objects.cpp
)

set(ROCC_WEBRTC_ADAPTER_SOURCES
    src/signaling/sdp_ice_utils.cpp
    src/adapters/libwebrtc/native_bridge.cpp
    src/adapters/libwebrtc/media/media_bridge.cpp
    src/adapters/libwebrtc/peer/native_observer_bridge.cpp
)

if(WIN32)
    list(APPEND ROCC_WEBRTC_ADAPTER_SOURCES src/platform/windows/win_codec_factory.cpp)
elseif(APPLE)
    list(APPEND ROCC_WEBRTC_ADAPTER_SOURCES
        src/platform/macos/mac_codec_factory.mm
        src/platform/macos/abi_string_compat.cpp
    )
    set_source_files_properties(
        src/platform/macos/mac_codec_factory.mm
        PROPERTIES COMPILE_FLAGS "-x objective-c++ -fobjc-arc"
    )
    # Apply Chromium libc++ ABI namespace bridge strictly to adapter translation units.
    set_source_files_properties(
        ${ROCC_WEBRTC_ADAPTER_SOURCES}
        PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/platform/common/abi_compat.h"
    )
elseif(UNIX)
    # Prebuilt libwebrtc.a is built in Release mode (RTC_DCHECK_IS_ON=0).
    set_source_files_properties(
        ${ROCC_WEBRTC_ADAPTER_SOURCES}
        PROPERTIES COMPILE_DEFINITIONS "NDEBUG=1"
    )
endif()

function(rocc_configure_sdk_target target_name is_shared)
    target_include_directories(${target_name}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
    )

    if(is_shared)
        target_compile_definitions(${target_name} PRIVATE ROCC_WEBRTC_EXPORTS)
    else()
        target_compile_definitions(${target_name} PUBLIC ROCC_WEBRTC_STATIC)
    endif()

    rocc_apply_compiler_options(${target_name})
    rocc_apply_platform_options(${target_name})
    rocc_apply_sanitizers(${target_name})

    if(WIN32 AND is_shared)
        # On Windows, prebuilt webrtc.lib uses /MT, so isolate libwebrtc + adapters
        # inside rocc_webrtc_native.dll (/MT, pure C ABI) and build rocc_webrtc.dll
        # with /MD so STL public API objects share one heap with /MD callers.
        target_sources(${target_name} PRIVATE ${ROCC_WEBRTC_PUBLIC_CORE_SOURCES})
        set_target_properties(${target_name} PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
        )
        target_link_libraries(${target_name} PRIVATE rocc_webrtc_native)
    else()
        target_sources(${target_name} PRIVATE
            ${ROCC_WEBRTC_PUBLIC_CORE_SOURCES}
            ${ROCC_WEBRTC_ADAPTER_SOURCES}
        )
        # LibWebRTC is linked strictly PRIVATE so no libwebrtc headers/macros leak to consumers.
        if(WIN32)
            rocc_apply_windows_libwebrtc_options(${target_name} TRUE)
        endif()
        target_link_libraries(${target_name} PRIVATE LibWebRTC::LibWebRTC)
    endif()
endfunction()

if(ROCC_BUILD_STATIC)
    add_library(rocc_webrtc_static STATIC)
    rocc_configure_sdk_target(rocc_webrtc_static FALSE)
    if(WIN32)
        set(_rocc_static_output_name rocc_webrtc_static)
        # Prebuilt webrtc.lib on Windows uses static /MT CRT.
        set_target_properties(rocc_webrtc_static PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    else()
        set(_rocc_static_output_name rocc_webrtc)
    endif()
    set_target_properties(rocc_webrtc_static PROPERTIES
        OUTPUT_NAME ${_rocc_static_output_name}
        EXPORT_NAME webrtc_static
    )
    add_library(rocc::webrtc_static ALIAS rocc_webrtc_static)
endif()

if(ROCC_BUILD_SHARED)
    if(WIN32)
        add_library(rocc_webrtc_native SHARED ${ROCC_WEBRTC_ADAPTER_SOURCES})
        target_include_directories(rocc_webrtc_native PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/src
        )
        target_compile_definitions(rocc_webrtc_native
            PUBLIC ROCC_NATIVE_SHARED
            PRIVATE ROCC_NATIVE_EXPORTS
        )
        set_target_properties(rocc_webrtc_native PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
        rocc_apply_compiler_options(rocc_webrtc_native)
        rocc_apply_platform_options(rocc_webrtc_native)
        rocc_apply_windows_libwebrtc_options(rocc_webrtc_native FALSE)
        target_link_libraries(rocc_webrtc_native PRIVATE LibWebRTC::LibWebRTC)
    endif()

    add_library(rocc_webrtc_shared SHARED)
    rocc_configure_sdk_target(rocc_webrtc_shared TRUE)
    set_target_properties(rocc_webrtc_shared PROPERTIES
        OUTPUT_NAME rocc_webrtc
        EXPORT_NAME webrtc_shared
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
    )
    add_library(rocc::webrtc_shared ALIAS rocc_webrtc_shared)
endif()

if(TARGET rocc_webrtc_static)
    add_library(rocc::webrtc ALIAS rocc_webrtc_static)
elseif(TARGET rocc_webrtc_shared)
    add_library(rocc::webrtc ALIAS rocc_webrtc_shared)
endif()

function(rocc_copy_windows_runtime_dlls target_name)
    if(WIN32)
        if(CMAKE_CONFIGURATION_TYPES)
            set(_dest_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
        else()
            set(_dest_dir "${CMAKE_CURRENT_BINARY_DIR}")
        endif()
        string(MD5 _dir_hash "${CMAKE_CURRENT_BINARY_DIR}")
        set(_copy_target "rocc_copy_dlls_${_dir_hash}")
        if(NOT TARGET ${_copy_target})
            set(_copy_cmds)
            set(_copy_deps)
            if(TARGET rocc::webrtc_shared)
                list(APPEND _copy_deps rocc_webrtc_shared)
                list(APPEND _copy_cmds
                    COMMAND ${CMAKE_COMMAND} -E make_directory "${_dest_dir}"
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        $<TARGET_FILE:rocc::webrtc_shared>
                        "${_dest_dir}"
                )
            endif()
            if(TARGET rocc_webrtc_native)
                list(APPEND _copy_deps rocc_webrtc_native)
                list(APPEND _copy_cmds
                    COMMAND ${CMAKE_COMMAND} -E make_directory "${_dest_dir}"
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        $<TARGET_FILE:rocc_webrtc_native>
                        "${_dest_dir}"
                )
            endif()
            if(_copy_cmds)
                add_custom_target(${_copy_target} ${_copy_cmds} DEPENDS ${_copy_deps})
            endif()
        endif()
        if(TARGET ${_copy_target})
            add_dependencies(${target_name} ${_copy_target})
        endif()
    endif()
endfunction()

rocc_configure_install()

if(ROCC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    enable_testing()
    add_subdirectory(tests)
endif()

if(ROCC_BUILD_EXAMPLES)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/audio_video/CMakeLists.txt")
        add_subdirectory(examples/audio_video)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/browser_interop/CMakeLists.txt")
        add_subdirectory(examples/browser_interop)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/rocc_agent/CMakeLists.txt")
        add_subdirectory(examples/rocc_agent)
    endif()
endif()
