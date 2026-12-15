# CMake install and export rules for rocc_webrtc_sdk.

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

function(rocc_configure_install)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/rocc"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    )

    set(_export_targets "")
    if(TARGET rocc_webrtc_static)
        list(APPEND _export_targets rocc_webrtc_static)
    endif()
    if(TARGET rocc_webrtc_native)
        list(APPEND _export_targets rocc_webrtc_native)
    endif()
    if(TARGET rocc_webrtc_shared)
        list(APPEND _export_targets rocc_webrtc_shared)
    endif()

    if(_export_targets)
        install(TARGETS ${_export_targets}
            EXPORT rocc-webrtc-sdkTargets
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        )

        install(EXPORT rocc-webrtc-sdkTargets
            FILE rocc-webrtc-sdkTargets.cmake
            NAMESPACE rocc::
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/rocc-webrtc-sdk"
        )

        configure_package_config_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/rocc-webrtc-sdkConfig.cmake.in"
            "${CMAKE_CURRENT_BINARY_DIR}/rocc-webrtc-sdkConfig.cmake"
            INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/rocc-webrtc-sdk"
        )
        write_basic_package_version_file(
            "${CMAKE_CURRENT_BINARY_DIR}/rocc-webrtc-sdkConfigVersion.cmake"
            VERSION ${PROJECT_VERSION}
            COMPATIBILITY SameMajorVersion
        )
        install(FILES
            "${CMAKE_CURRENT_BINARY_DIR}/rocc-webrtc-sdkConfig.cmake"
            "${CMAKE_CURRENT_BINARY_DIR}/rocc-webrtc-sdkConfigVersion.cmake"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WebRtcDependency.cmake"
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/rocc-webrtc-sdk"
        )
    endif()
endfunction()
