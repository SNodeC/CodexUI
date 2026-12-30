# SPDX-License-Identifier: LGPL-3.0-or-later OR MIT

cmake_minimum_required(VERSION 3.20)
include(cmake/Version.cmake)

project(
    CodexUI
    VERSION ${RELEASE_VERSION}
    LANGUAGES CXX
)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(format)
include(iwyu)

include(GNUInstallDirs)
option(BUILD_PACKAGING_TESTS "Build functional tests for distribution packages"
       OFF
)
option(BUILD_DEVELOPMENT_TESTS
       "Build additional development and qualification tests" OFF
)
enable_testing()
find_package(Threads REQUIRED)

option(CODEXUI_NODEGRAPH_ONLY
       "Configure only the standalone codexui-nodegraph library and tests" OFF
)

add_subdirectory(src/codex/nodegraph)
if(BUILD_PACKAGING_TESTS OR BUILD_DEVELOPMENT_TESTS)
    function(add_graph_tests name)
        if(BUILD_PACKAGING_TESTS)
            add_test(NAME ${name} COMMAND ${name}-test)
            set_tests_properties(${name} PROPERTIES TIMEOUT 50)
        endif()
        if(BUILD_DEVELOPMENT_TESTS)
            add_test(NAME ${name}-performance COMMAND ${name}-test
                                                      --performance
            )
            set_tests_properties(
                ${name}-performance PROPERTIES TIMEOUT 50 LABELS performance
            )
        endif()
    endfunction()

    add_subdirectory(tests/codex/nodegraph)
endif()

if(CODEXUI_NODEGRAPH_ONLY)
    return()
endif()

set(CMAKE_AUTOMOC ON)

find_package(AISuite 4.0.0 CONFIG REQUIRED)
find_package(
    snodec 7.0.0 CONFIG REQUIRED
    COMPONENTS mcp net-stdio-stream net-un-stream-legacy net-in-stream-legacy
               net-in6-stream-legacy
)
find_package(
    snodec 7.0.0 CONFIG QUIET COMPONENTS net-in-stream-tls net-in6-stream-tls
)
find_package(
    snodec 7.0.0 CONFIG QUIET COMPONENTS net-rc-stream-legacy net-rc-stream-tls
)
if(CODEXUI_BOOKWORM_SDK)
    list(PREPEND CMAKE_PREFIX_PATH "${CODEXUI_BOOKWORM_SDK}")
    # Keep Qt and Sonnet available to build-tree tools and tests without
    # exporting the SDK through SNode.C's automatic install search paths.
    list(APPEND CMAKE_PLATFORM_IMPLICIT_LINK_DIRECTORIES
         "${CODEXUI_BOOKWORM_SDK}/lib"
    )
    list(APPEND CMAKE_BUILD_RPATH "${CODEXUI_BOOKWORM_SDK}/lib")
endif()
find_package(Qt6 6.7 REQUIRED COMPONENTS Widgets Network)
find_package(KF6Sonnet 6.13 REQUIRED)
# Package upgrades can preserve header timestamps. Keep all Qt consumers on the
# same header version by making that version part of their compilation command.
target_compile_definitions(
    Qt6::Core INTERFACE CODEXUI_BUILD_QT_VERSION="${Qt6Core_VERSION}"
)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBGIT2 REQUIRED IMPORTED_TARGET libgit2)

function(configure_codexui_transports target)
    if(TARGET snodec::net-in-stream-tls AND TARGET snodec::net-in6-stream-tls)
        target_compile_definitions(
            ${target} PRIVATE CODEXUI_CODEX_FRONTEND_TLS=1
        )
        target_link_libraries(
            ${target} PRIVATE snodec::net-in-stream-tls
                              snodec::net-in6-stream-tls
        )
    endif()
    if(TARGET snodec::net-rc-stream-legacy AND TARGET snodec::net-rc-stream-tls)
        target_compile_definitions(
            ${target} PRIVATE CODEXUI_CODEX_FRONTEND_RFCOMM=1
        )
        target_link_libraries(
            ${target} PRIVATE snodec::net-rc-stream-legacy
                              snodec::net-rc-stream-tls
        )
    endif()
    if(TARGET snodec::http-client AND TARGET snodec::websocket-client)
        target_compile_definitions(
            ${target} PRIVATE CODEXUI_CODEX_FRONTEND_WEBSOCKET=1
        )
        target_link_libraries(
            ${target} PRIVATE snodec::http-client snodec::websocket-client
        )
    endif()
endfunction()

add_library(codexui-build-options INTERFACE)
if(MSVC)
    target_compile_options(codexui-build-options INTERFACE /W4 /WX)
else()
    target_compile_options(
        codexui-build-options INTERFACE -Wall -Wextra -Werror
    )
endif()

add_library(
    codexui-client-runtime STATIC
    src/codex/ClientRuntime.cpp
    src/codex/ClientRuntime.h
    src/codex/Configuration.cpp
    src/codex/Configuration.h
    src/codex/InternalProtocolOperations.h
    src/codex/WorkerMailboxReceiver.cpp
    src/codex/WorkerMailboxReceiver.h
)
target_compile_features(codexui-client-runtime PUBLIC cxx_std_20)
target_include_directories(codexui-client-runtime PUBLIC src)
target_link_libraries(
    codexui-client-runtime
    PUBLIC AISuite::OpenAICodex
           codexui-nodegraph
           Qt6::Core
           Threads::Threads
           snodec::net-stdio-stream
           snodec::net-un-stream-legacy
           snodec::net-in-stream-legacy
           snodec::net-in6-stream-legacy
    PRIVATE codexui-build-options
)
configure_codexui_transports(codexui-client-runtime)

add_library(
    codexui-conversation-height-index STATIC
    src/codex/middle/ConversationHeightIndex.cpp
    src/codex/middle/ConversationHeightIndex.h
)
target_compile_features(codexui-conversation-height-index PUBLIC cxx_std_20)
target_include_directories(codexui-conversation-height-index PUBLIC src)
target_link_libraries(codexui-conversation-height-index PUBLIC Qt6::Core)

add_library(
    codexui-nodegraph-json STATIC
    src/codex/NodeGraphJson.cpp src/codex/NodeGraphJson.h
    src/codex/ProtocolTiming.cpp src/codex/ProtocolTiming.h
)
target_compile_features(codexui-nodegraph-json PUBLIC cxx_std_20)
target_include_directories(codexui-nodegraph-json PUBLIC src)

add_library(
    codexui-pending-request-policy STATIC src/codex/PendingRequestPolicy.cpp
                                          src/codex/PendingRequestPolicy.h
)
target_compile_features(codexui-pending-request-policy PUBLIC cxx_std_20)
target_include_directories(codexui-pending-request-policy PUBLIC src)
target_link_libraries(
    codexui-pending-request-policy PUBLIC codexui-nodegraph snodec::mcp
)

add_library(
    codexui-turn-settings-policy STATIC src/codex/TurnSettingsPolicy.cpp
                                        src/codex/TurnSettingsPolicy.h
)
target_compile_features(codexui-turn-settings-policy PUBLIC cxx_std_20)
target_include_directories(codexui-turn-settings-policy PUBLIC src)

add_library(
    codexui-ui-style STATIC
    src/codex/ui/UiStyle.cpp src/codex/ui/UiStyle.h
    src/codex/ui/TimingPresentation.cpp src/codex/ui/TimingPresentation.h
)
target_compile_features(codexui-ui-style PUBLIC cxx_std_20)
target_include_directories(codexui-ui-style PUBLIC src)
target_link_libraries(
    codexui-ui-style PUBLIC Qt6::Widgets codexui-nodegraph-json
                            codexui-nodegraph
)
target_link_libraries(codexui-ui-style PRIVATE codexui-build-options)

add_library(
    codexui-conversation-ui STATIC
    src/codex/middle/ConversationCards.cpp
    src/codex/middle/ConversationCards.h
    src/codex/middle/ConversationPresentation.cpp
    src/codex/middle/ConversationPresentation.h
    src/codex/middle/ConversationItemModel.cpp
    src/codex/middle/ConversationItemModel.h
    src/codex/middle/ConversationView.cpp
    src/codex/middle/ConversationView.h
    src/codex/middle/MiddleTypes.cpp
    src/codex/middle/MiddleTypes.h
)
target_compile_features(codexui-conversation-ui PUBLIC cxx_std_20)
target_include_directories(codexui-conversation-ui PUBLIC src)
target_link_libraries(
    codexui-conversation-ui
    PUBLIC codexui-conversation-height-index codexui-nodegraph codexui-ui-style
           Qt6::Widgets
    PRIVATE codexui-build-options
)

add_library(
    codexui-ui-adapter STATIC
    src/codex/ui/NodeGraphUiAdapter.cpp src/codex/ui/NodeGraphUiAdapter.h
    src/codex/ui/UiViewState.h
)
target_compile_features(codexui-ui-adapter PUBLIC cxx_std_20)
target_include_directories(codexui-ui-adapter PUBLIC src)
target_link_libraries(
    codexui-ui-adapter
    PUBLIC codexui-conversation-ui codexui-nodegraph-json codexui-nodegraph
           codexui-pending-request-policy codexui-turn-settings-policy
    PRIVATE codexui-build-options
)

add_library(
    codexui-diff-viewer STATIC
    src/codex/DiffViewer.cpp src/codex/DiffViewer.h
    src/codex/GitDiffProvider.cpp src/codex/GitDiffProvider.h
)
target_compile_features(codexui-diff-viewer PUBLIC cxx_std_20)
target_include_directories(codexui-diff-viewer PUBLIC src)
target_link_libraries(
    codexui-diff-viewer
    PUBLIC PkgConfig::LIBGIT2 codexui-ui-style Qt6::Widgets
    PRIVATE codexui-build-options
)

add_library(
    codexui-middle-ui STATIC
    src/codex/AttachmentInput.cpp
    src/codex/AttachmentInput.h
    src/codex/FileSelectionDialog.cpp
    src/codex/FileSelectionDialog.h
    src/codex/TurnSettingsWidget.cpp
    src/codex/TurnSettingsWidget.h
    src/codex/ui/ExpandingPromptEditor.cpp
    src/codex/ui/ExpandingPromptEditor.h
    src/codex/middle/ComposerPane.cpp
    src/codex/middle/ComposerPane.h
    src/codex/middle/InspectorPane.cpp
    src/codex/middle/InspectorPane.h
    src/codex/middle/MiddleRegionWidget.cpp
    src/codex/middle/MiddleRegionWidget.h
    src/codex/middle/ThreadPane.cpp
    src/codex/middle/ThreadPane.h
)
target_compile_features(codexui-middle-ui PUBLIC cxx_std_20)
target_include_directories(codexui-middle-ui PUBLIC src)
target_link_libraries(
    codexui-middle-ui
    PUBLIC AISuite::OpenAICodex
           codexui-conversation-ui
           codexui-diff-viewer
           codexui-pending-request-policy
           codexui-turn-settings-policy
           codexui-ui-adapter
           codexui-ui-style
           Qt6::Widgets
    PRIVATE codexui-build-options KF6::SonnetCore
)

add_library(
    codexui-shell-ui STATIC
    src/codex/AttachmentDraft.h
    src/codex/ConnectionDialog.cpp
    src/codex/ConnectionDialog.h
    src/codex/FrontendSession.cpp
    src/codex/FrontendSession.h
    src/codex/ForkNaming.h
    src/codex/NewThreadDialog.cpp
    src/codex/NewThreadDialog.h
    src/codex/PendingRequestDialog.cpp
    src/codex/PendingRequestDialog.h
    src/codex/ShellWidget.cpp
    src/codex/ShellWidget.h
    src/codex/UiStatus.h
    src/codex/ui/BrandMark.cpp
    src/codex/ui/BrandMark.h
)
target_compile_features(codexui-shell-ui PUBLIC cxx_std_20)
target_include_directories(codexui-shell-ui PUBLIC src)
target_link_libraries(
    codexui-shell-ui
    PUBLIC AISuite::OpenAICodex
           codexui-client-runtime
           codexui-middle-ui
           codexui-nodegraph-json
           codexui-nodegraph
           codexui-pending-request-policy
           codexui-turn-settings-policy
           codexui-ui-adapter
           codexui-ui-style
           Qt6::Widgets
           Threads::Threads
    PRIVATE codexui-build-options
)

qt_add_executable(
    codex-ui src/codex/MainWindow.cpp src/codex/MainWindow.h src/codex/main.cpp
)
function(configure_codexui_target target)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_include_directories(${target} PRIVATE src)
    target_link_libraries(
        ${target}
        PRIVATE AISuite::OpenAICodex
                codexui-client-runtime
                codexui-diff-viewer
                codexui-middle-ui
                codexui-conversation-ui
                codexui-conversation-height-index
                codexui-nodegraph-json
                codexui-nodegraph
                codexui-pending-request-policy
                codexui-shell-ui
                codexui-turn-settings-policy
                codexui-ui-adapter
                codexui-ui-style
                PkgConfig::LIBGIT2
                Qt6::Widgets
                Threads::Threads
                snodec::net-un-stream-legacy
                snodec::net-in-stream-legacy
                snodec::net-in6-stream-legacy
    )
endfunction()

configure_codexui_target(codex-ui)
target_link_libraries(codex-ui PRIVATE codexui-build-options)

option(CODEXUI_INSTALL_WEB
       "Require and install the CodexWebUI production artifact" ON
)
if(CODEXUI_INSTALL_WEB)
    add_subdirectory(web)
else()
    message(STATUS "CodexWebUI packaging disabled by CODEXUI_INSTALL_WEB=OFF")
endif()

configure_codexui_transports(codex-ui)

add_subdirectory(src/manager)
target_link_libraries(codex-ui PRIVATE codexui-profile-window)

if(BUILD_PACKAGING_TESTS OR BUILD_DEVELOPMENT_TESTS)
    add_executable(
        codexui-nodegraph-ui-adapter-test
        tests/codex/NodeGraphUiAdapterTest.cpp
    )
    target_compile_features(
        codexui-nodegraph-ui-adapter-test PRIVATE cxx_std_20
    )
    target_include_directories(codexui-nodegraph-ui-adapter-test PRIVATE src)
    target_compile_definitions(
        codexui-nodegraph-ui-adapter-test
        PRIVATE
            CODEXUI_PRESENTATION_CONTRACT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/frontend-presentation.json"
    )
    target_link_libraries(
        codexui-nodegraph-ui-adapter-test PRIVATE codexui-ui-adapter
    )
    add_graph_tests(codexui-nodegraph-ui-adapter)
endif()

if(BUILD_PACKAGING_TESTS)
    qt_add_executable(
        codexui-nodegraph-conversation-ui-test
        tests/codex/NodeGraphConversationUiTest.cpp
    )
    target_compile_features(
        codexui-nodegraph-conversation-ui-test PRIVATE cxx_std_20
    )
    target_include_directories(
        codexui-nodegraph-conversation-ui-test PRIVATE src
    )
    target_link_libraries(
        codexui-nodegraph-conversation-ui-test
        PRIVATE codexui-ui-adapter codexui-conversation-height-index
                Qt6::Widgets
    )
    add_test(NAME codexui-nodegraph-conversation-ui
             COMMAND codexui-nodegraph-conversation-ui-test
    )
    set_tests_properties(
        codexui-nodegraph-conversation-ui
        PROPERTIES TIMEOUT 100 ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )
endif()

if(BUILD_DEVELOPMENT_TESTS)
    qt_add_executable(
        codexui-nodegraph-thread-pane-ui-test
        tests/codex/NodeGraphThreadPaneUiTest.cpp
    )
    target_compile_features(
        codexui-nodegraph-thread-pane-ui-test PRIVATE cxx_std_20
    )
    target_include_directories(
        codexui-nodegraph-thread-pane-ui-test PRIVATE src
    )
    target_link_libraries(
        codexui-nodegraph-thread-pane-ui-test
        PRIVATE codexui-middle-ui
                codexui-ui-adapter
                codexui-nodegraph-json
                codexui-nodegraph
                codexui-pending-request-policy
                codexui-conversation-ui
                Qt6::Widgets
    )
    add_test(NAME codexui-nodegraph-thread-pane-ui
             COMMAND codexui-nodegraph-thread-pane-ui-test
    )
    set_tests_properties(
        codexui-nodegraph-thread-pane-ui
        PROPERTIES
            TIMEOUT
            75
            LABELS
            "geometry;qt;thread-pane"
            ENVIRONMENT
            "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1;QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough;CODEXUI_EXPECTED_DPR=1"
    )
    foreach(thread_dpr IN ITEMS 1.25 1.5 2)
        string(REPLACE "." "_" thread_dpr_name "${thread_dpr}")
        set(thread_geometry_name
            "codexui-nodegraph-thread-pane-ui-dpr-${thread_dpr_name}"
        )
        add_test(NAME ${thread_geometry_name}
                 COMMAND codexui-nodegraph-thread-pane-ui-test
        )
        set_tests_properties(
            ${thread_geometry_name}
            PROPERTIES
                TIMEOUT
                150
                LABELS
                "geometry;qt;thread-pane"
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${thread_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough;CODEXUI_EXPECTED_DPR=${thread_dpr}"
        )
    endforeach()
    foreach(thread_rows IN ITEMS 320 1280 10000)
        foreach(thread_dpr IN ITEMS 1 1.25 1.5 2)
            string(REPLACE "." "_" thread_dpr_name "${thread_dpr}")
            set(thread_benchmark_name
                "codexui-thread-pane-performance-${thread_rows}-dpr-${thread_dpr_name}"
            )
            add_test(NAME ${thread_benchmark_name}
                     COMMAND codexui-nodegraph-thread-pane-ui-test
                             ${thread_rows} ${thread_dpr}
            )
            set_tests_properties(
                ${thread_benchmark_name}
                PROPERTIES
                    TIMEOUT
                    225
                    RUN_SERIAL
                    TRUE
                    LABELS
                    "performance;qt;thread-pane"
                    ENVIRONMENT
                    "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${thread_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
            )
        endforeach()
    endforeach()

    foreach(thread_dpr IN ITEMS 1 1.25 1.5 2)
        string(REPLACE "." "_" thread_dpr_name "${thread_dpr}")
        set(group_benchmark
            "codexui-thread-groups-performance-10000-dpr-${thread_dpr_name}"
        )
        add_test(NAME ${group_benchmark}
                 COMMAND codexui-nodegraph-thread-pane-ui-test 10000
                         ${thread_dpr} gates grouped
        )
        set_tests_properties(
            ${group_benchmark}
            PROPERTIES
                TIMEOUT
                225
                RUN_SERIAL
                TRUE
                LABELS
                "performance;qt;thread-pane"
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${thread_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
        )
    endforeach()
endif()

if(BUILD_PACKAGING_TESTS)
    add_executable(
        codexui-nodegraph-json-test tests/codex/nodegraph/NodeGraphJsonTest.cpp
    )
    target_compile_features(codexui-nodegraph-json-test PRIVATE cxx_std_20)
    target_include_directories(codexui-nodegraph-json-test PRIVATE src)
    target_link_libraries(
        codexui-nodegraph-json-test
        PRIVATE AISuite::OpenAICodex codexui-nodegraph-json codexui-nodegraph
    )
    add_test(NAME codexui-nodegraph-json COMMAND codexui-nodegraph-json-test)
    set_tests_properties(codexui-nodegraph-json PROPERTIES TIMEOUT 50)

    add_executable(
        codexui-protocol-bindings-test
        tests/codex/nodegraph/ProtocolBindingsTest.cpp
        src/codex/InternalProtocolOperations.h
    )
    target_compile_features(codexui-protocol-bindings-test PRIVATE cxx_std_20)
    target_include_directories(codexui-protocol-bindings-test PRIVATE src)
    target_link_libraries(
        codexui-protocol-bindings-test PRIVATE AISuite::OpenAICodex
                                               codexui-nodegraph
    )
    add_test(NAME codexui-protocol-bindings
             COMMAND codexui-protocol-bindings-test
    )
    set_tests_properties(codexui-protocol-bindings PROPERTIES TIMEOUT 50)
endif()

if(BUILD_DEVELOPMENT_TESTS)
    add_executable(
        codexui-client-runtime-dispatch-test
        tests/codex/ClientRuntimeDispatchTest.cpp
    )
    configure_codexui_target(codexui-client-runtime-dispatch-test)
    configure_codexui_transports(codexui-client-runtime-dispatch-test)
    add_test(NAME codexui-client-runtime-dispatch
             COMMAND codexui-client-runtime-dispatch-test
    )
    set_tests_properties(codexui-client-runtime-dispatch PROPERTIES TIMEOUT 100)
endif()

if(BUILD_PACKAGING_TESTS OR BUILD_DEVELOPMENT_TESTS)
    add_executable(codexui-stdio-client-test tests/codex/StdioClientTest.cpp)
    target_link_libraries(
        codexui-stdio-client-test PRIVATE codexui-shell-ui Qt6::Network
    )
    add_dependencies(codexui-stdio-client-test codex-ui)
    set(stdio_scenarios)
    if(BUILD_PACKAGING_TESTS)
        list(
            APPEND
            stdio_scenarios
            lifecycle
            file
            missing
            exit
            managed
            standalone
        )
    endif()
    if(BUILD_DEVELOPMENT_TESTS)
        list(APPEND stdio_scenarios escalation)
    endif()
    foreach(scenario IN LISTS stdio_scenarios)
        add_test(NAME codexui-stdio-${scenario}
                 COMMAND codexui-stdio-client-test ${scenario}
                         $<TARGET_FILE:codex-ui>
        )
        set_tests_properties(
            codexui-stdio-${scenario} PROPERTIES TIMEOUT 30 ENVIRONMENT
                                                 "QT_QPA_PLATFORM=offscreen"
        )
    endforeach()
endif()

if(BUILD_PACKAGING_TESTS)
    add_executable(
        codexui-pending-request-policy-test
        tests/codex/PendingRequestPolicyTest.cpp
    )
    target_compile_features(
        codexui-pending-request-policy-test PRIVATE cxx_std_20
    )
    target_include_directories(codexui-pending-request-policy-test PRIVATE src)
    target_link_libraries(
        codexui-pending-request-policy-test
        PRIVATE codexui-pending-request-policy
    )
    add_test(NAME codexui-pending-request-policy
             COMMAND codexui-pending-request-policy-test
    )
    set_tests_properties(codexui-pending-request-policy PROPERTIES TIMEOUT 50)

    qt_add_executable(
        codexui-conversation-item-model-test
        tests/codex/ConversationItemModelTest.cpp
    )
    target_compile_features(
        codexui-conversation-item-model-test PRIVATE cxx_std_20
    )
    target_include_directories(codexui-conversation-item-model-test PRIVATE src)
    target_link_libraries(
        codexui-conversation-item-model-test PRIVATE codexui-conversation-ui
    )
    add_test(NAME codexui-conversation-item-model
             COMMAND codexui-conversation-item-model-test
    )
    set_tests_properties(codexui-conversation-item-model PROPERTIES TIMEOUT 75)
endif()

if(BUILD_PACKAGING_TESTS OR BUILD_DEVELOPMENT_TESTS)
    qt_add_executable(
        codexui-conversation-cards-test tests/codex/ConversationCardsTest.cpp
    )
    target_compile_features(codexui-conversation-cards-test PRIVATE cxx_std_20)
    target_include_directories(codexui-conversation-cards-test PRIVATE src)
    target_compile_definitions(
        codexui-conversation-cards-test
        PRIVATE
            CODEXUI_PRESENTATION_CONTRACT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/frontend-presentation.json"
    )
    target_link_libraries(
        codexui-conversation-cards-test PRIVATE codexui-conversation-ui
                                                codexui-ui-adapter
    )
endif()

if(BUILD_PACKAGING_TESTS)
    foreach(markdown_dpr IN ITEMS 1 1.25 1.5 2)
        string(REPLACE "." "_" markdown_dpr_name "${markdown_dpr}")
        set(markdown_test "codexui-markdown-selection-dpr-${markdown_dpr_name}")
        add_test(NAME ${markdown_test} COMMAND codexui-conversation-cards-test)
        set_tests_properties(
            ${markdown_test}
            PROPERTIES
                TIMEOUT
                75
                LABELS
                "conversation;dpr;geometry;qt"
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${markdown_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough;CODEXUI_MARKDOWN_SELECTION_TESTS=1"
        )
    endforeach()
endif()

if(BUILD_DEVELOPMENT_TESTS)
    add_test(NAME codexui-conversation-cards
             COMMAND codexui-conversation-cards-test
    )
    set_tests_properties(
        codexui-conversation-cards PROPERTIES TIMEOUT 175 ENVIRONMENT
                                              "QT_QPA_PLATFORM=offscreen"
    )
    foreach(command_output_style IN ITEMS Fusion Breeze)
        string(TOLOWER "${command_output_style}" command_output_style_name)
        foreach(command_output_dpr IN ITEMS 1 1.25 1.5 2)
            string(REPLACE "." "_" command_output_dpr_name
                           "${command_output_dpr}"
            )
            set(command_output_test
                "codexui-command-output-geometry-${command_output_style_name}-dpr-${command_output_dpr_name}"
            )
            add_test(NAME ${command_output_test}
                     COMMAND codexui-conversation-cards-test
            )
            set_tests_properties(
                ${command_output_test}
                PROPERTIES
                    TIMEOUT
                    75
                    LABELS
                    "conversation;dpr;geometry;qt"
                    ENVIRONMENT
                    "QT_QPA_PLATFORM=offscreen;QT_STYLE_OVERRIDE=${command_output_style};QT_SCALE_FACTOR=${command_output_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough;CODEXUI_SETTLEMENT_TESTS=1"
            )
        endforeach()
    endforeach()

    qt_add_executable(
        codexui-conversation-virtualization-test
        tests/codex/ConversationVirtualizationTest.cpp
    )
    target_compile_features(
        codexui-conversation-virtualization-test PRIVATE cxx_std_20
    )
    target_include_directories(
        codexui-conversation-virtualization-test PRIVATE src
    )
    target_link_libraries(
        codexui-conversation-virtualization-test
        PRIVATE codexui-conversation-ui
    )
    add_test(NAME codexui-conversation-virtualization
             COMMAND codexui-conversation-virtualization-test
    )
    set_tests_properties(
        codexui-conversation-virtualization
        PROPERTIES TIMEOUT 400 ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )
    foreach(selection_style IN ITEMS Fusion Breeze)
        string(TOLOWER "${selection_style}" selection_style_name)
        foreach(selection_dpr IN ITEMS 1 1.25 1.5 2)
            string(REPLACE "." "_" selection_dpr_name "${selection_dpr}")
            set(selection_test
                "codexui-conversation-selection-focus-${selection_style_name}-dpr-${selection_dpr_name}"
            )
            add_test(NAME ${selection_test}
                     COMMAND codexui-conversation-virtualization-test
                             --selection-focus
            )
            set_tests_properties(
                ${selection_test}
                PROPERTIES
                    TIMEOUT
                    50
                    SKIP_RETURN_CODE
                    77
                    LABELS
                    "qt;conversation;dpr;accessibility;geometry"
                    ENVIRONMENT
                    "QT_QPA_PLATFORM=offscreen;QT_STYLE_OVERRIDE=${selection_style};QT_SCALE_FACTOR=${selection_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
            )
        endforeach()
    endforeach()

    qt_add_executable(
        codexui-conversation-view-benchmark
        tests/codex/ConversationViewBenchmark.cpp
    )
    target_compile_features(
        codexui-conversation-view-benchmark PRIVATE cxx_std_20
    )
    target_include_directories(codexui-conversation-view-benchmark PRIVATE src)
    target_link_libraries(
        codexui-conversation-view-benchmark PRIVATE codexui-conversation-ui
    )
    foreach(benchmark_rows IN ITEMS 320 1280 10000)
        foreach(benchmark_dpr IN ITEMS 1 1.25 1.5 2)
            string(REPLACE "." "_" benchmark_dpr_name "${benchmark_dpr}")
            set(benchmark_name
                "codexui-conversation-performance-${benchmark_rows}-dpr-${benchmark_dpr_name}"
            )
            add_test(NAME ${benchmark_name}
                     COMMAND codexui-conversation-view-benchmark
                             ${benchmark_rows} ${benchmark_dpr}
            )
            set_tests_properties(
                ${benchmark_name}
                PROPERTIES
                    TIMEOUT
                    225
                    RUN_SERIAL
                    TRUE
                    LABELS
                    "performance;qt;conversation"
                    ENVIRONMENT
                    "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${benchmark_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
            )
        endforeach()
    endforeach()
endif()

if(BUILD_PACKAGING_TESTS)
    qt_add_executable(
        codexui-prompt-spelling-test tests/codex/PromptSpellCheckingTest.cpp
    )
    target_link_libraries(
        codexui-prompt-spelling-test PRIVATE codexui-middle-ui KF6::SonnetCore
                                             ${CMAKE_DL_LIBS}
    )
    foreach(spelling_dpr IN ITEMS 1 1.25 1.5 2)
        string(REPLACE "." "_" spelling_dpr_name "${spelling_dpr}")
        add_test(NAME codexui-prompt-spelling-dpr-${spelling_dpr_name}
                 COMMAND codexui-prompt-spelling-test
        )
        set_tests_properties(
            codexui-prompt-spelling-dpr-${spelling_dpr_name}
            PROPERTIES
                TIMEOUT
                150
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${spelling_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
        )
    endforeach()
    foreach(spelling_state IN ITEMS unavailable missing-language)
        add_test(NAME codexui-prompt-spelling-${spelling_state}
                 COMMAND codexui-prompt-spelling-test --${spelling_state}
        )
        set_tests_properties(
            codexui-prompt-spelling-${spelling_state}
            PROPERTIES TIMEOUT 150 ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        )
    endforeach()

    qt_add_executable(
        codexui-timestamp-presentation-test
        tests/codex/TimestampPresentationTest.cpp
    )
    target_link_libraries(
        codexui-timestamp-presentation-test PRIVATE codexui-middle-ui
    )
    target_compile_definitions(
        codexui-timestamp-presentation-test
        PRIVATE
            CODEXUI_PRESENTATION_CONTRACT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/frontend-presentation.json"
    )
    foreach(timing_dpr IN ITEMS 1 1.25 1.5 2)
        string(REPLACE "." "_" timing_dpr_name "${timing_dpr}")
        add_test(NAME codexui-timestamps-dpr-${timing_dpr_name}
                 COMMAND codexui-timestamp-presentation-test
        )
        set_tests_properties(
            codexui-timestamps-dpr-${timing_dpr_name}
            PROPERTIES
                TIMEOUT
                150
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${timing_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
        )
    endforeach()

    qt_add_executable(
        codexui-async-questions-test tests/codex/AsyncQuestionsTest.cpp
    )
    configure_codexui_target(codexui-async-questions-test)
    target_compile_definitions(
        codexui-async-questions-test
        PRIVATE
            CODEXUI_ASYNC_QUESTIONS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/async-questions.json"
    )
    foreach(question_dpr IN ITEMS 1 1.25 1.5 2)
        string(REPLACE "." "_" question_dpr_name "${question_dpr}")
        add_test(NAME codexui-async-questions-dpr-${question_dpr_name}
                 COMMAND codexui-async-questions-test
        )
        set_tests_properties(
            codexui-async-questions-dpr-${question_dpr_name}
            PROPERTIES
                TIMEOUT
                100
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${question_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
        )
    endforeach()
endif()

if(BUILD_DEVELOPMENT_TESTS)
    qt_add_executable(
        codexui-application-layout-test tests/codex/EstablishedUiUxTest.cpp
    )
    target_compile_features(codexui-application-layout-test PRIVATE cxx_std_20)
    target_compile_definitions(
        codexui-application-layout-test
        PRIVATE
            CODEXUI_FILE_SELECTION_CONTRACT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/file-selection.json"
            CODEXUI_DRAFT_INDICATOR_CONTRACT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/thread-draft-indicator.json"
    )
    target_include_directories(codexui-application-layout-test PRIVATE src)
    target_link_libraries(
        codexui-application-layout-test
        PRIVATE AISuite::OpenAICodex
                codexui-conversation-ui
                codexui-diff-viewer
                codexui-middle-ui
                codexui-shell-ui
                codexui-conversation-height-index
                codexui-nodegraph
                codexui-pending-request-policy
                codexui-turn-settings-policy
                PkgConfig::LIBGIT2
                Qt6::Widgets
                Qt6::Network
    )
    add_test(NAME codexui-application-layout
             COMMAND codexui-application-layout-test
    )
    set_tests_properties(
        codexui-application-layout PROPERTIES TIMEOUT 150 ENVIRONMENT
                                              "QT_QPA_PLATFORM=offscreen"
    )
    add_test(NAME codexui-middle-region-wheel-performance
             COMMAND codexui-application-layout-test
                     --wheel-routing-performance
    )
    set_tests_properties(
        codexui-middle-region-wheel-performance
        PROPERTIES TIMEOUT
                   75
                   RUN_SERIAL
                   TRUE
                   LABELS
                   "performance;qt;middle-region"
                   ENVIRONMENT
                   "QT_QPA_PLATFORM=offscreen"
    )
endif()

if(BUILD_PACKAGING_TESTS OR BUILD_DEVELOPMENT_TESTS)
    qt_add_executable(
        codexui-inspector-graph-test tests/codex/NodeGraphInspectorUiTest.cpp
    )
    target_compile_features(codexui-inspector-graph-test PRIVATE cxx_std_20)
    target_include_directories(codexui-inspector-graph-test PRIVATE src)
    target_link_libraries(
        codexui-inspector-graph-test
        PRIVATE codexui-ui-adapter
                codexui-diff-viewer
                codexui-middle-ui
                codexui-nodegraph-json
                codexui-conversation-ui
                codexui-conversation-height-index
                codexui-nodegraph
                codexui-pending-request-policy
                PkgConfig::LIBGIT2
                Qt6::Widgets
    )
endif()

if(BUILD_PACKAGING_TESTS)
    add_test(NAME codexui-inspector-graph COMMAND codexui-inspector-graph-test)
    set_tests_properties(
        codexui-inspector-graph PROPERTIES TIMEOUT 75 ENVIRONMENT
                                           "QT_QPA_PLATFORM=offscreen"
    )
    foreach(inspector_dpr IN ITEMS 1 1.25 1.5 2)
        string(REPLACE "." "_" inspector_dpr_name "${inspector_dpr}")
        set(inspector_geometry_name
            "codexui-inspector-geometry-dpr-${inspector_dpr_name}"
        )
        add_test(NAME ${inspector_geometry_name}
                 COMMAND codexui-inspector-graph-test --geometry
                         ${inspector_dpr}
        )
        set_tests_properties(
            ${inspector_geometry_name}
            PROPERTIES
                TIMEOUT
                75
                LABELS
                "geometry;qt;inspector"
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${inspector_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
        )
    endforeach()
endif()

if(BUILD_DEVELOPMENT_TESTS)
    foreach(inspector_dpr IN ITEMS 1 1.25 1.5 2)
        string(REPLACE "." "_" inspector_dpr_name "${inspector_dpr}")
        set(inspector_benchmark_name
            "codexui-inspector-performance-10000-dpr-${inspector_dpr_name}"
        )
        add_test(NAME ${inspector_benchmark_name}
                 COMMAND codexui-inspector-graph-test --performance 10000
                         ${inspector_dpr}
        )
        set_tests_properties(
            ${inspector_benchmark_name}
            PROPERTIES
                TIMEOUT
                300
                RUN_SERIAL
                TRUE
                LABELS
                "performance;qt;inspector"
                ENVIRONMENT
                "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${inspector_dpr};QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough"
        )
    endforeach()

    qt_add_executable(
        codexui-git-changes-live-test tests/codex/GitChangesLiveTest.cpp
    )
    target_compile_features(codexui-git-changes-live-test PRIVATE cxx_std_20)
    target_include_directories(codexui-git-changes-live-test PRIVATE src)
    target_link_libraries(
        codexui-git-changes-live-test PRIVATE codexui-diff-viewer
    )
    add_test(NAME codexui-git-changes-live
             COMMAND codexui-git-changes-live-test
    )
    set_tests_properties(
        codexui-git-changes-live PROPERTIES TIMEOUT 150 ENVIRONMENT
                                            "QT_QPA_PLATFORM=offscreen"
    )

    qt_add_executable(
        codexui-shell-integration-test tests/codex/ShellIntegrationTest.cpp
    )
    configure_codexui_target(codexui-shell-integration-test)
    configure_codexui_transports(codexui-shell-integration-test)
    add_test(NAME codexui-shell-integration
             COMMAND codexui-shell-integration-test
    )
    set_tests_properties(
        codexui-shell-integration PROPERTIES TIMEOUT 900 ENVIRONMENT
                                             "QT_QPA_PLATFORM=offscreen"
    )
endif()

install(
    TARGETS codex-ui
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    BUNDLE DESTINATION .
)
install(FILES resources/icons/codex-ui.svg
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps
)
install(FILES resources/applications/codex-ui.desktop
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications
)
include(Packing)
