set(CPACK_PACKAGE_NAME "codexui")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VENDOR "SNodeC")
set(CPACK_PACKAGE_CONTACT "Volker Christian <me@vchrist.at>")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Native Codex desktop and profile manager"
)
set(CPACK_VERBATIM_VARIABLES YES)
set(CPACK_STRIP_FILES YES)
# Shared parent directories must have the same modes across packages and
# builders.
set(CPACK_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS
    OWNER_READ
    OWNER_WRITE
    OWNER_EXECUTE
    GROUP_READ
    GROUP_EXECUTE
    WORLD_READ
    WORLD_EXECUTE
)
set(CPACK_OUTPUT_FILE_PREFIX "${CMAKE_BINARY_DIR}/_packages")
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_SUGGESTS
    "systemd, util-linux, openssh-client, python3 (>= 3.11)"
)
if(CODEXUI_BOOKWORM_SDK)
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS_PRIVATE_DIRS
        ".${CMAKE_INSTALL_PREFIX}/lib/codexui/lib"
    )
    set(CPACK_DEBIAN_PACKAGE_DEPENDS
        "aisuite, hunspell-en-us | hunspell-dictionary"
    )
    set_target_properties(
        codex-ui codex-manager PROPERTIES INSTALL_RPATH
                                          "$ORIGIN/../lib/codexui/lib"
    )
    install(
        DIRECTORY "${CODEXUI_BOOKWORM_SDK}/lib/"
        DESTINATION lib/codexui/lib
        FILES_MATCHING
        REGEX
            "/lib(Qt6(Core|DBus|Gui|Network|OpenGL|Svg|WaylandClient|WaylandEglClientHwIntegration|Widgets|WlShellIntegration|XcbQpa)|KF6SonnetCore|icu(data|i18n|uc))[.]so[.][0-9.]+$"
        PATTERN "cmake" EXCLUDE
    )
    install(
        DIRECTORY "${CODEXUI_BOOKWORM_SDK}/plugins/"
        DESTINATION lib/codexui/plugins
        FILES_MATCHING
        REGEX
            "/(iconengines|imageformats|kf6/sonnet|networkinformation|platforminputcontexts|platformthemes|tls|wayland-[^/]+|xcbglintegrations)/[^/]+[.]so$"
        REGEX "/platforms/libq(xcb|wayland-egl|wayland-generic|offscreen)[.]so$"
    )
    install(DIRECTORY "${CODEXUI_BOOKWORM_SDK}/notices"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/codexui"
    )
else()
    set(CPACK_DEBIAN_PACKAGE_DEPENDS "aisuite, sonnet6-plugins")
endif()
set(CPACK_RPM_PACKAGE_REQUIRES "aisuite, kf6-sonnet-hunspell")
set(CPACK_RPM_PACKAGE_SUGGESTS
    "systemd, util-linux-core, openssh-clients, python3 >= 3.11"
)
set(CPACK_RPM_PACKAGE_LICENSE "LGPL-3.0-or-later OR MIT")
set(CPACK_RPM_PACKAGE_RELEASE 1)
set(CPACK_RPM_PACKAGE_RELEASE_DIST OFF)
set(CPACK_RPM_PACKAGE_RELOCATABLE OFF)
set(CPACK_SOURCE_IGNORE_FILES
    "/build[^/]*/;/checkouts/;/.git/;/.qtcreator/;/.local-credentials/;/secrets/;/web/(node_modules|dist|app-dist)/;~$"
)
set(CPACK_PROJECT_CONFIG_FILE "${PROJECT_SOURCE_DIR}/ci/package/config.cmake")
include(CPack)
