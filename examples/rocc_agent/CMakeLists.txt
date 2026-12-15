cmake_minimum_required(VERSION 3.21)
project(NativeWebRtcClient LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(APPLE)
    list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew" "/usr/local")
    add_compile_options(-fvisibility=hidden -Wno-deprecated-declarations)
    if(EXISTS "/opt/homebrew/opt/openssl@3")
        set(OPENSSL_ROOT_DIR "/opt/homebrew/opt/openssl@3")
    endif()
elseif(WIN32)
    add_compile_definitions(
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
    )
    if(MSVC)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        add_compile_options(/MP /permissive- /utf-8)
    endif()
endif()

option(ENABLE_UI "Build with Win32 UI video display (Windows only, disable for headless mode)" ON)

# ==============================================================================
# Dependency Resolution: rocc-webrtc-sdk
# ==============================================================================
if(NOT TARGET rocc::webrtc)
    find_package(rocc-webrtc-sdk CONFIG QUIET)
    if(NOT rocc-webrtc-sdk_FOUND)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../CMakeLists.txt")
            set(ROCC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
            set(ROCC_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
            if(WIN32)
                set(ROCC_BUILD_STATIC OFF CACHE BOOL "" FORCE)
                set(ROCC_BUILD_SHARED ON CACHE BOOL "" FORCE)
            endif()
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../.."
                             "${CMAKE_CURRENT_BINARY_DIR}/rocc-webrtc-sdk-build"
                             EXCLUDE_FROM_ALL)
        else()
            message(FATAL_ERROR "rocc-webrtc-sdk not found. Install rocc-webrtc-sdk or set CMAKE_PREFIX_PATH.")
        endif()
    endif()
endif()

if(WIN32 AND TARGET rocc::webrtc_shared)
    set(ROCC_AGENT_SDK_TARGET rocc::webrtc_shared)
else()
    set(ROCC_AGENT_SDK_TARGET rocc::webrtc)
endif()

# ==============================================================================
# Dependencies: Boost (Beast/Asio), OpenSSL (Linux) & nlohmann_json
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
    src/video_renderer.cpp
    src/signaling_client.cpp
)

set(HEADERS
    include/rocc_signaling_types.h
    include/rocc_protocol.h
    include/peer_session.h
    include/capture_source.h
    include/webrtc_client.h
    include/video_renderer.h
    include/signaling_client.h
)

if(APPLE)
    list(APPEND CORE_SOURCES
        src/signaling_macos.mm
        src/capture_macos.mm
    )
    list(APPEND HEADERS
        include/signaling_macos.h
        include/capture_macos.h
    )
    set_source_files_properties(
        src/signaling_macos.mm
        src/capture_macos.mm
        PROPERTIES COMPILE_FLAGS "-x objective-c++ -fobjc-arc"
    )
elseif(WIN32)
    list(APPEND CORE_SOURCES
        src/signaling_winhttp.cpp
        src/capture_win.cpp
    )
    list(APPEND HEADERS include/signaling_winhttp.h)
endif()

set(SOURCES
    src/main.cpp
    ${CORE_SOURCES}
)

if(WIN32 AND ENABLE_UI)
    list(APPEND SOURCES src/win32_window.cpp)
    list(APPEND HEADERS include/win32_window.h)
    add_compile_definitions(ENABLE_WIN32_UI=1 ENABLE_MAC_UI=0)
elseif(APPLE AND ENABLE_UI)
    list(APPEND SOURCES src/mac_window.mm)
    list(APPEND HEADERS include/mac_window.h)
    set_source_files_properties(src/mac_window.mm PROPERTIES
        COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc"
    )
    add_compile_definitions(ENABLE_WIN32_UI=0 ENABLE_MAC_UI=1)
else()
    add_compile_definitions(ENABLE_WIN32_UI=0 ENABLE_MAC_UI=0)
endif()

add_executable(NativeWebRtcClient ${SOURCES} ${HEADERS})

target_include_directories(NativeWebRtcClient PRIVATE
    include
    ${Boost_INCLUDE_DIRS}
)

if(APPLE)
    target_include_directories(NativeWebRtcClient PRIVATE
        /opt/homebrew/include
        /usr/local/include
    )
    target_link_directories(NativeWebRtcClient PRIVATE
        /opt/homebrew/lib
        /usr/local/lib
    )
endif()

target_link_libraries(NativeWebRtcClient PRIVATE
    ${ROCC_AGENT_SDK_TARGET}
    Boost::system
)

if(WIN32)
    target_link_libraries(NativeWebRtcClient PRIVATE
        d3d11.lib
        dxgi.lib
        mf.lib
        mfplat.lib
        mfreadwrite.lib
        mfuuid.lib
        ole32.lib
        user32.lib
        gdi32.lib
        winhttp.lib
    )
    if(TARGET rocc::webrtc_shared)
        add_custom_command(TARGET NativeWebRtcClient POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:rocc::webrtc_shared>
                $<TARGET_FILE_DIR:NativeWebRtcClient>
        )
    endif()
    if(TARGET rocc_webrtc_native)
        add_custom_command(TARGET NativeWebRtcClient POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:rocc_webrtc_native>
                $<TARGET_FILE_DIR:NativeWebRtcClient>
        )
    endif()
elseif(APPLE)
    find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
    find_library(AVFOUNDATION_FRAMEWORK AVFoundation REQUIRED)
    find_library(COREVIDEO_FRAMEWORK CoreVideo REQUIRED)
    find_library(COREMEDIA_FRAMEWORK CoreMedia REQUIRED)
    find_library(COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
    find_library(SCREENCAPTUREKIT_FRAMEWORK ScreenCaptureKit REQUIRED)
    find_library(SECURITY_FRAMEWORK Security REQUIRED)
    find_library(APPKIT_FRAMEWORK AppKit REQUIRED)

    target_link_libraries(NativeWebRtcClient PRIVATE
        ${FOUNDATION_FRAMEWORK}
        ${AVFOUNDATION_FRAMEWORK}
        ${COREVIDEO_FRAMEWORK}
        ${COREMEDIA_FRAMEWORK}
        ${COREGRAPHICS_FRAMEWORK}
        ${SCREENCAPTUREKIT_FRAMEWORK}
        ${SECURITY_FRAMEWORK}
        ${APPKIT_FRAMEWORK}
        pthread
    )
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
target_include_directories(RoccUnitTests PRIVATE include)
target_link_libraries(RoccUnitTests PRIVATE ${ROCC_AGENT_SDK_TARGET})
if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(RoccUnitTests PRIVATE nlohmann_json::nlohmann_json)
elseif(NLOHMANN_JSON_FALLBACK_INCLUDE_DIR)
    target_include_directories(RoccUnitTests PRIVATE ${NLOHMANN_JSON_FALLBACK_INCLUDE_DIR})
endif()
if(WIN32 AND TARGET rocc::webrtc_shared)
    add_custom_command(TARGET RoccUnitTests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:rocc::webrtc_shared>
            $<TARGET_FILE_DIR:RoccUnitTests>
    )
    if(TARGET rocc_webrtc_native)
        add_custom_command(TARGET RoccUnitTests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:rocc_webrtc_native>
                $<TARGET_FILE_DIR:RoccUnitTests>
        )
    endif()
endif()
add_test(NAME RoccUnitTests COMMAND RoccUnitTests)
