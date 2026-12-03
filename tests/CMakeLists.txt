include(FetchContent)

find_package(GTest CONFIG QUIET)

if(NOT GTest_FOUND)
    if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/googletest/CMakeLists.txt")
        set(gtest_force_shared_crt OFF CACHE BOOL "" FORCE)
        add_subdirectory("${CMAKE_SOURCE_DIR}/third_party/googletest"
                         "${CMAKE_BINARY_DIR}/googletest-build"
                         EXCLUDE_FROM_ALL)
    else()
        FetchContent_Declare(
            googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        set(gtest_force_shared_crt OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()
endif()

if(TARGET rocc::webrtc_static)
    add_executable(rocc_sdk_unit_tests
        unit/webrtc_error_test.cpp
        unit/config_validation_test.cpp
        unit/sdp_ice_conversion_test.cpp
        unit/media_api_test.cpp
    )
    target_link_libraries(rocc_sdk_unit_tests PRIVATE
        rocc::webrtc_static
        GTest::gtest_main
    )
    rocc_apply_compiler_options(rocc_sdk_unit_tests)
    rocc_apply_sanitizers(rocc_sdk_unit_tests)
    add_test(NAME rocc_sdk_unit_tests COMMAND rocc_sdk_unit_tests)
endif()

if(TARGET rocc::webrtc_shared AND NOT WIN32)
    add_executable(rocc_sdk_integration_tests
        integration/sdk_integration_tests.cpp
    )
    target_link_libraries(rocc_sdk_integration_tests PRIVATE
        rocc::webrtc_shared
        GTest::gtest_main
    )
    rocc_apply_compiler_options(rocc_sdk_integration_tests)
    rocc_apply_sanitizers(rocc_sdk_integration_tests)
    add_test(NAME rocc_sdk_integration_tests COMMAND rocc_sdk_integration_tests)
elseif(TARGET rocc::webrtc_static)
    add_executable(rocc_sdk_integration_tests
        integration/sdk_integration_tests.cpp
    )
    target_link_libraries(rocc_sdk_integration_tests PRIVATE
        rocc::webrtc_static
        GTest::gtest_main
    )
    rocc_apply_compiler_options(rocc_sdk_integration_tests)
    rocc_apply_sanitizers(rocc_sdk_integration_tests)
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
        add_custom_command(TARGET rocc_shared_smoke_test POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:rocc::webrtc_shared>
                $<TARGET_FILE_DIR:rocc_shared_smoke_test>
        )
        if(TARGET rocc_webrtc_native)
            add_custom_command(TARGET rocc_shared_smoke_test POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:rocc_webrtc_native>
                    $<TARGET_FILE_DIR:rocc_shared_smoke_test>
            )
        endif()
    endif()
    add_test(NAME rocc_shared_smoke_test COMMAND rocc_shared_smoke_test)
endif()
