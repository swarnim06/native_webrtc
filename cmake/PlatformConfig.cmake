# Platform-specific toolchain configuration (internal to SDK targets).

if(WIN32)
    set(ROCC_WEBRTC_LIBCXX_INCLUDE_DIR "" CACHE PATH "Matching Chromium libc++ include directory for Windows M161")
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        message(FATAL_ERROR "Windows libwebrtc M161 requires clang-cl.")
    endif()
    if(NOT ROCC_WEBRTC_LIBCXX_INCLUDE_DIR OR NOT EXISTS "${ROCC_WEBRTC_LIBCXX_INCLUDE_DIR}/__config_site")
        message(FATAL_ERROR "Set ROCC_WEBRTC_LIBCXX_INCLUDE_DIR to matching M161 libc++ headers (must contain __config_site).")
    endif()
    # Default to dynamic CRT (/MD) for public shared-DLL targets and consumers.
    # Targets that link prebuilt webrtc.lib (rocc_webrtc_native, rocc_webrtc_static)
    # explicitly override MSVC_RUNTIME_LIBRARY to /MT.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
elseif(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")
endif()

function(rocc_apply_platform_options target_name)
    if(WIN32)
        target_compile_options(${target_name} PRIVATE /permissive- /utf-8 /EHsc)
    elseif(APPLE)
        target_compile_options(${target_name} PRIVATE
            -fvisibility=hidden
            -Wno-deprecated-declarations
            -Wno-nullability-completeness
        )
    elseif(UNIX)
        target_compile_options(${target_name} PRIVATE -fvisibility=hidden)
    endif()
endfunction()

# Applies Chromium libc++ options only to targets that compile libwebrtc adapters
# on Windows M161 (rocc_webrtc_native and rocc_webrtc_static). Do not call this
# on rocc_webrtc_shared so the public DLL remains ABI-isolated and relocatable.
function(rocc_apply_windows_libwebrtc_options target_name export_build_interface)
    if(NOT WIN32)
        return()
    endif()
    set(_rocc_libcxx_options
        /clang:-nostdinc++
        "/I${ROCC_WEBRTC_LIBCXX_INCLUDE_DIR}"
        /D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE
        /D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS
    )
    target_compile_options(${target_name} PRIVATE ${_rocc_libcxx_options})
    if(export_build_interface)
        target_compile_options(${target_name} INTERFACE
            "$<BUILD_INTERFACE:$<$<CXX_COMPILER_ID:Clang>:${_rocc_libcxx_options}>>"
        )
    endif()
    target_link_libraries(${target_name} PRIVATE ntdll.lib userenv.lib)
endfunction()
