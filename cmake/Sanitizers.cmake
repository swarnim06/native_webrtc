# Optional sanitizer instrumentation (ASan/UBSan/TSan) for debug/test builds.
#
# Usage:
#   -DROCC_ENABLE_SANITIZERS=ON                 -> AddressSanitizer + UndefinedBehaviorSanitizer
#   -DROCC_SANITIZER_MODE=ASAN_UBSAN|TSAN|ASAN|UBSAN|NONE

function(rocc_apply_sanitizers target_name)
    if(MSVC)
        return()
    endif()

    set(_san_mode "${ROCC_SANITIZER_MODE}")
    if(NOT _san_mode OR _san_mode STREQUAL "")
        if(ROCC_ENABLE_SANITIZERS)
            set(_san_mode "ASAN_UBSAN")
        else()
            set(_san_mode "NONE")
        endif()
    endif()

    string(TOUPPER "${_san_mode}" _san_mode_upper)
    if(_san_mode_upper STREQUAL "NONE")
        return()
    elseif(_san_mode_upper STREQUAL "ASAN_UBSAN")
        set(_san_flags "-fsanitize=address,undefined" "-fno-omit-frame-pointer")
    elseif(_san_mode_upper STREQUAL "ASAN")
        set(_san_flags "-fsanitize=address" "-fno-omit-frame-pointer")
    elseif(_san_mode_upper STREQUAL "UBSAN")
        set(_san_flags "-fsanitize=undefined" "-fno-omit-frame-pointer")
    elseif(_san_mode_upper STREQUAL "TSAN")
        set(_san_flags "-fsanitize=thread" "-fno-omit-frame-pointer")
    else()
        message(FATAL_ERROR "Unsupported ROCC_SANITIZER_MODE='${_san_mode}'. Expected NONE, ASAN_UBSAN, ASAN, UBSAN, or TSAN.")
    endif()

    target_compile_options(${target_name} PRIVATE ${_san_flags})
    target_link_options(${target_name} PRIVATE ${_san_flags})
endfunction()
