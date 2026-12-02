# Platform-specific toolchain configuration (internal to SDK targets).

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")
endif()

function(rocc_apply_platform_options target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /MP /permissive- /utf-8)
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
