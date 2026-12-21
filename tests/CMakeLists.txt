include(FetchContent)

if(WIN32)
    if(TARGET rocc::webrtc_shared)
        set(_rocc_test_gtest_shared_crt ON)
        set(_rocc_test_gtest_runtime "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    else()
        set(_rocc_test_gtest_shared_crt OFF)
        set(_rocc_test_gtest_runtime "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
else()
    set(_rocc_test_gtest_shared_crt OFF)
endif()

find_package(GTest CONFIG QUIET)

if(NOT GTest_FOUND)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/googletest/CMakeLists.txt")
        set(gtest_force_shared_crt ${_rocc_test_gtest_shared_crt} CACHE BOOL "" FORCE)
        add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/googletest"
                         "${CMAKE_BINARY_DIR}/googletest-build"
                         EXCLUDE_FROM_ALL)
    else()
        FetchContent_Declare(
            googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        set(gtest_force_shared_crt ${_rocc_test_gtest_shared_crt} CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()
    if(WIN32)
        foreach(_gtest_tgt gtest gtest_main gmock gmock_main)
            if(TARGET ${_gtest_tgt})
                set_target_properties(${_gtest_tgt} PROPERTIES
                    MSVC_RUNTIME_LIBRARY "${_rocc_test_gtest_runtime}"
                )
                if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
                    # Clang 24 promotes char8_t -> char32_t conversion in GoogleTest 1.15.2 under -WX.
                    target_compile_options(${_gtest_tgt} PRIVATE /clang:-Wno-character-conversion)
                endif()
            endif()
        endforeach()
    endif()
endif()

if(TARGET rocc::webrtc_shared)
    set(_rocc_unit_sdk_target rocc::webrtc_shared)
    set(_rocc_unit_use_dynamic_crt TRUE)
elseif(TARGET rocc::webrtc_static)
    set(_rocc_unit_sdk_target rocc::webrtc_static)
    set(_rocc_unit_use_dynamic_crt FALSE)
endif()

if(DEFINED _rocc_unit_sdk_target)
    add_executable(rocc_sdk_unit_tests
        unit/webrtc_error_test.cpp
        unit/config_validation_test.cpp
        unit/sdp_ice_conversion_test.cpp
        unit/media_api_test.cpp
        unit/factory_registry_test.cpp
        unit/windows_mft_enumeration_test.cpp
    )
    target_include_directories(rocc_sdk_unit_tests PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(rocc_sdk_unit_tests PRIVATE
        ${_rocc_unit_sdk_target}
        GTest::gtest_main
    )
    rocc_apply_compiler_options(rocc_sdk_unit_tests)
    rocc_apply_sanitizers(rocc_sdk_unit_tests)
    if(WIN32)
        if(_rocc_unit_use_dynamic_crt)
            set_target_properties(rocc_sdk_unit_tests PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
            )
            rocc_copy_windows_runtime_dlls(rocc_sdk_unit_tests)
        else()
            set_target_properties(rocc_sdk_unit_tests PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
            )
        endif()
    endif()
    add_test(NAME rocc_sdk_unit_tests COMMAND rocc_sdk_unit_tests)
endif()

if(TARGET rocc::webrtc_shared)
    add_executable(rocc_sdk_integration_tests
        integration/sdk_integration_tests.cpp
    )
    target_link_libraries(rocc_sdk_integration_tests PRIVATE
        rocc::webrtc_shared
        GTest::gtest_main
    )
    if(APPLE)
        target_link_libraries(rocc_sdk_integration_tests PRIVATE "-framework CoreFoundation" "-framework CoreVideo" "-framework IOSurface")
    elseif(WIN32)
        target_link_libraries(rocc_sdk_integration_tests PRIVATE d3d11.lib dxgi.lib)
    endif()
    rocc_apply_compiler_options(rocc_sdk_integration_tests)
    rocc_apply_sanitizers(rocc_sdk_integration_tests)
    if(WIN32)
        set_target_properties(rocc_sdk_integration_tests PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
        )
        rocc_copy_windows_runtime_dlls(rocc_sdk_integration_tests)
    endif()
    add_test(NAME rocc_sdk_integration_tests COMMAND rocc_sdk_integration_tests)
elseif(TARGET rocc::webrtc_static)
    add_executable(rocc_sdk_integration_tests
        integration/sdk_integration_tests.cpp
    )
    target_link_libraries(rocc_sdk_integration_tests PRIVATE
        rocc::webrtc_static
        GTest::gtest_main
    )
    if(APPLE)
        target_link_libraries(rocc_sdk_integration_tests PRIVATE "-framework CoreFoundation" "-framework CoreVideo" "-framework IOSurface")
    elseif(WIN32)
        target_link_libraries(rocc_sdk_integration_tests PRIVATE d3d11.lib dxgi.lib)
    endif()
    rocc_apply_compiler_options(rocc_sdk_integration_tests)
    rocc_apply_sanitizers(rocc_sdk_integration_tests)
    if(WIN32)
        set_target_properties(rocc_sdk_integration_tests PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()
    add_test(NAME rocc_sdk_integration_tests COMMAND rocc_sdk_integration_tests)
endif()

if(TARGET rocc::webrtc_shared)
    add_executable(rocc_shared_smoke_test
        integration/shared_smoke_test.cpp
    )
    target_link_libraries(rocc_shared_smoke_test PRIVATE
        rocc::webrtc_shared
    )
    rocc_apply_compiler_options(rocc_shared_smoke_test)
    rocc_apply_sanitizers(rocc_shared_smoke_test)
    if(WIN32)
        set_target_properties(rocc_shared_smoke_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
        )
        rocc_copy_windows_runtime_dlls(rocc_shared_smoke_test)
    endif()
    add_test(NAME rocc_shared_smoke_test COMMAND rocc_shared_smoke_test)
endif()

option(ROCC_BUILD_BENCHMARKS "Build native WebRTC media pipeline microbenchmarks" ON)
if(ROCC_BUILD_BENCHMARKS AND DEFINED _rocc_unit_sdk_target)
    if(TARGET rocc::webrtc_static)
        set(_rocc_bench_sdk_target rocc::webrtc_static)
        set(_rocc_bench_dynamic_crt FALSE)
    else()
        set(_rocc_bench_sdk_target ${_rocc_unit_sdk_target})
        set(_rocc_bench_dynamic_crt ${_rocc_unit_use_dynamic_crt})
    endif()
    add_executable(rocc_media_benchmark
        perf/media_pipeline_benchmark.cpp
    )
    target_link_libraries(rocc_media_benchmark PRIVATE
        ${_rocc_bench_sdk_target}
    )
    if(APPLE)
        target_link_libraries(rocc_media_benchmark PRIVATE "-framework CoreFoundation" "-framework CoreVideo" "-framework IOSurface")
    elseif(WIN32)
        target_link_libraries(rocc_media_benchmark PRIVATE d3d11.lib dxgi.lib psapi.lib)
    endif()
    rocc_apply_compiler_options(rocc_media_benchmark)
    rocc_apply_sanitizers(rocc_media_benchmark)
    if(WIN32)
        if(_rocc_bench_dynamic_crt)
            set_target_properties(rocc_media_benchmark PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
            )
            rocc_copy_windows_runtime_dlls(rocc_media_benchmark)
        else()
            set_target_properties(rocc_media_benchmark PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
            )
        endif()
    endif()

    add_executable(rocc_6pc_soak
        perf/rocc_6pc_soak.cpp
    )
    target_link_libraries(rocc_6pc_soak PRIVATE
        ${_rocc_bench_sdk_target}
    )
    if(APPLE)
        target_link_libraries(rocc_6pc_soak PRIVATE "-framework CoreFoundation" "-framework CoreVideo" "-framework IOSurface")
    elseif(WIN32)
        target_link_libraries(rocc_6pc_soak PRIVATE d3d11.lib dxgi.lib psapi.lib)
    endif()
    rocc_apply_compiler_options(rocc_6pc_soak)
    rocc_apply_sanitizers(rocc_6pc_soak)
    if(WIN32)
        if(_rocc_bench_dynamic_crt)
            set_target_properties(rocc_6pc_soak PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
            )
            rocc_copy_windows_runtime_dlls(rocc_6pc_soak)
        else()
            set_target_properties(rocc_6pc_soak PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
            )
        endif()
    endif()
endif()
