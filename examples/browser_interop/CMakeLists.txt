cmake_minimum_required(VERSION 3.21)
project(rocc_browser_interop LANGUAGES CXX)

if(NOT TARGET rocc::webrtc)
    find_package(rocc-webrtc-sdk CONFIG REQUIRED)
endif()

add_executable(rocc_browser_interop main.cpp)
if(WIN32 AND TARGET rocc::webrtc_shared)
    target_link_libraries(rocc_browser_interop PRIVATE rocc::webrtc_shared)
elseif(TARGET rocc::webrtc_static)
    target_link_libraries(rocc_browser_interop PRIVATE rocc::webrtc_static)
else()
    target_link_libraries(rocc_browser_interop PRIVATE rocc::webrtc)
endif()
set_target_properties(rocc_browser_interop PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

if(WIN32 AND TARGET rocc::webrtc_shared)
    set_target_properties(rocc_browser_interop PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
    )
    add_custom_command(TARGET rocc_browser_interop POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:rocc::webrtc_shared>
            $<TARGET_FILE_DIR:rocc_browser_interop>
    )
    if(TARGET rocc_webrtc_native)
        add_custom_command(TARGET rocc_browser_interop POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:rocc_webrtc_native>
                $<TARGET_FILE_DIR:rocc_browser_interop>
        )
    endif()
elseif(WIN32 AND TARGET rocc::webrtc_static)
    set_target_properties(rocc_browser_interop PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
endif()
