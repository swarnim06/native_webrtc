# Optional sanitizer instrumentation (ASan/UBSan/TSan) for debug builds.

function(rocc_apply_sanitizers target_name)
    if(NOT ROCC_ENABLE_SANITIZERS OR MSVC)
        return()
    endif()

    target_compile_options(${target_name} PRIVATE
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
    )
    target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
endfunction()
