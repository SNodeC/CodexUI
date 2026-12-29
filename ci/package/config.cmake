if(CPACK_GENERATOR MATCHES "^(DEB|RPM)$")
    list(APPEND CPACK_PRE_BUILD_SCRIPTS
         "${CMAKE_CURRENT_LIST_DIR}/dependencies.cmake"
    )
endif()
if(NOT DEFINED ENV{OUTPUT_DIR})
    file(MAKE_DIRECTORY "${CPACK_OUTPUT_FILE_PREFIX}")
    file(WRITE "${CPACK_OUTPUT_FILE_PREFIX}/codexui.packages"
         "${CPACK_PACKAGE_NAME}\n"
    )
endif()
