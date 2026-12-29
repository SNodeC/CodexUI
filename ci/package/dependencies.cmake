# The manager launches codex-bridge and codex-controller even when the SDK
# libraries linked into codex-ui are static.
if(CPACK_GENERATOR STREQUAL "DEB")
    set(variable CPACK_DEBIAN_PACKAGE_DEPENDS)
    execute_process(
        COMMAND dpkg-query -W "-f=\${db:Status-Status}" snodec-core
        OUTPUT_VARIABLE db_status
        ERROR_QUIET
    )
else()
    set(variable CPACK_RPM_PACKAGE_REQUIRES)
endif()

if(DEFINED ENV{DEPENDENCIES_JSON})
    set(dependencies "$ENV{DEPENDENCIES_JSON}")
    string(JSON count LENGTH "${dependencies}")
    if(NOT count EQUAL 2)
        message(FATAL_ERROR "Expected two resolved dependencies")
    endif()
    foreach(index RANGE 0 1)
        string(JSON package GET "${dependencies}" ${index} package)
        string(JSON version GET "${dependencies}" ${index} version)
        string(JSON revision GET "${dependencies}" ${index} revision)
        if(NOT revision MATCHES "^[1-9][0-9]*$"
           OR NOT ((package STREQUAL "aisuite" AND version MATCHES "^4[.]")
                   OR (package STREQUAL "snodec" AND version MATCHES "^7[.]"))
        )
            message(FATAL_ERROR "Unexpected resolved dependency: ${package}")
        endif()
        if(CPACK_GENERATOR STREQUAL "DEB")
            string(JSON suffix GET "$ENV{TARGET_JSON}" codename)
            set("${package}_bound" " (= ${version}-${revision}~${suffix})")
        else()
            string(JSON suffix GET "$ENV{TARGET_JSON}" disttag)
            set("${package}_bound" " = ${version}-${revision}.${suffix}")
        endif()
    endforeach()
    if(NOT aisuite_bound OR NOT snodec_bound)
        message(FATAL_ERROR "Expected resolved aisuite and snodec dependencies")
    endif()
    string(REPLACE "aisuite" "aisuite${aisuite_bound}" ${variable}
                   "${${variable}}"
    )
endif()

# A packaged Debian SDK supplies exact shlibs records. RPM reports SONAMEs, and
# an unpackaged SDK has no package metadata.
if(NOT db_status STREQUAL "installed")
    set(bin "${CPACK_TEMPORARY_DIRECTORY}${CPACK_PACKAGING_INSTALL_PREFIX}/bin")
    execute_process(
        COMMAND env LC_ALL=C readelf -d "${bin}/codex-ui" "${bin}/codex-manager"
        OUTPUT_VARIABLE dynamic COMMAND_ERROR_IS_FATAL ANY
    )
    string(REGEX MATCHALL
                 "Shared library: \\[libsnodec-[a-z0-9-]+[.]so[.0-9]+\\]"
                 required "${dynamic}"
    )
    list(TRANSFORM required REPLACE ".*lib(snodec-[a-z0-9-]+)[.]so.*"
                                    "\\1${snodec_bound}"
    )
    list(REMOVE_DUPLICATES required)
    foreach(name IN LISTS required)
        string(APPEND ${variable} ", ${name}")
    endforeach()
endif()

# SNode.C 7.0.3 and 7.0.4 omit the JSON-RPC provider from snodec-mcp's Debian
# control data. Its ELF still needs libsnodec-jsonrpc.so.7.0. Revisit once all
# supported DEBs carry this edge. RPM resolves the SONAME.
if(CPACK_GENERATOR STREQUAL "DEB")
    string(APPEND CPACK_DEBIAN_PACKAGE_DEPENDS
           ", snodec-jsonrpc${snodec_bound}"
    )
endif()
