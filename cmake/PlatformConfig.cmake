# Platform-specific toolchain configuration (internal to SDK targets).

if(WIN32)
    set(ROCC_WEBRTC_LIBCXX_INCLUDE_DIR "" CACHE PATH "Matching Chromium libc++ include directory for Windows M161")
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        message(FATAL_ERROR "Windows libwebrtc M161 requires clang-cl.")
    endif()
    if(NOT ROCC_WEBRTC_LIBCXX_INCLUDE_DIR OR NOT EXISTS "${ROCC_WEBRTC_LIBCXX_INCLUDE_DIR}/__config_site")
        message(FATAL_ERROR "Set ROCC_WEBRTC_LIBCXX_INCLUDE_DIR to matching M161 libc++ headers (must contain __config_site).")
    endif()
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")
endif()

function(rocc_apply_platform_options target_name)
    if(WIN32)
        set(_rocc_libcxx_options /clang:-nostdinc++ "/I${ROCC_WEBRTC_LIBCXX_INCLUDE_DIR}" /D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE /D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS)
        target_compile_options(${target_name} PRIVATE /MP /permissive- /utf-8 /EHsc ${_rocc_libcxx_options})
        target_compile_options(${target_name} INTERFACE ${_rocc_libcxx_options})
        target_link_libraries(${target_name} PRIVATE ntdll.lib userenv.lib)
        target_link_libraries(${target_name} INTERFACE ntdll.lib userenv.lib)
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
