cmake_minimum_required(VERSION 3.22)

if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()

if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR DEFINED CMAKE_OSX_ARCHITECTURES)
    if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET OR CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS "13.3")
        set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "Minimum macOS version for halionbridge builds." FORCE)
    endif()
endif()

project(halionbridge VERSION 0.1.0)

include(CTest)
include(GenerateExportHeader)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/halionbridge_version.cmake")

# Set C++ standard to C++23 as per requirements. This is cache-backed because
# vendored sfizz writes its own CMAKE_CXX_STANDARD cache entry during configure;
# first-party code and sfizz headers must agree on ABI-affecting standard library
# aliases such as absl::optional.
set(CMAKE_CXX_STANDARD 23 CACHE STRING "C++ standard for halionbridge and first-party integrated dependencies." FORCE)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(HALIONBRIDGE_BUILD_CLI "Build the halionbridge CLI executable." ON)
option(HALIONBRIDGE_BUILD_TESTS "Build the halionbridge unit test executable." ${BUILD_TESTING})
option(HALIONBRIDGE_ENABLE_DIAGNOSTICS "Enable verbose JUCE/VST3 diagnostic logging in this build." OFF)
option(HALIONBRIDGE_ENABLE_CRASH_DUMPS "Write a Windows minidump when the bridge process crashes." ON)
option(HALIONBRIDGE_ENABLE_CONVERTERS "Build converter support into the halionbridge CLI." ON)
option(HALIONBRIDGE_ENABLE_CONVERTER_SFZ "Build the built-in SFZ converter." ON)
option(HALIONBRIDGE_ENABLE_CONVERTER_DX7 "Build the built-in Yamaha DX7 SysEx converter." ON)
set(HALIONBRIDGE_EXTRA_CONVERTER_DIRS "" CACHE STRING "Semicolon-separated extra converter source directories.")

set(HALIONBRIDGE_GENERATED_SOURCE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-src")
set(HALIONBRIDGE_BUILD_INFO_CPP "${HALIONBRIDGE_GENERATED_SOURCE_DIR}/BuildInfo.cpp")
set(HALIONBRIDGE_PACKAGE_BASENAME_FILE "${CMAKE_CURRENT_BINARY_DIR}/halionbridge_package_basename.txt")
set(HALIONBRIDGE_GENERATE_BUILD_INFO_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate_build_info.cmake")
set(HALIONBRIDGE_BUILD_INFO_TEMPLATE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BuildInfo.cpp.in")

execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DHALIONBRIDGE_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DHALIONBRIDGE_TEMPLATE=${HALIONBRIDGE_BUILD_INFO_TEMPLATE}"
        "-DHALIONBRIDGE_OUTPUT_CPP=${HALIONBRIDGE_BUILD_INFO_CPP}"
        "-DHALIONBRIDGE_OUTPUT_PACKAGE=${HALIONBRIDGE_PACKAGE_BASENAME_FILE}"
        -P "${HALIONBRIDGE_GENERATE_BUILD_INFO_SCRIPT}"
    RESULT_VARIABLE HALIONBRIDGE_GENERATE_BUILD_INFO_RESULT
)

if(NOT HALIONBRIDGE_GENERATE_BUILD_INFO_RESULT EQUAL 0)
    message(FATAL_ERROR "Failed to generate halionbridge build metadata.")
endif()

add_custom_target(halionbridge_generate_build_info ALL
    COMMAND "${CMAKE_COMMAND}"
        "-DHALIONBRIDGE_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DHALIONBRIDGE_TEMPLATE=${HALIONBRIDGE_BUILD_INFO_TEMPLATE}"
        "-DHALIONBRIDGE_OUTPUT_CPP=${HALIONBRIDGE_BUILD_INFO_CPP}"
        "-DHALIONBRIDGE_OUTPUT_PACKAGE=${HALIONBRIDGE_PACKAGE_BASENAME_FILE}"
        -P "${HALIONBRIDGE_GENERATE_BUILD_INFO_SCRIPT}"
    BYPRODUCTS
        "${HALIONBRIDGE_BUILD_INFO_CPP}"
        "${HALIONBRIDGE_PACKAGE_BASENAME_FILE}"
    VERBATIM
)

# Add JUCE submodule
add_subdirectory(external/JUCE)
add_subdirectory(external/spdlog EXCLUDE_FROM_ALL)
add_subdirectory(external/CLI11 EXCLUDE_FROM_ALL)

juce_add_binary_data(halionbridge_assets
    NAMESPACE halionbridge_assets
    HEADER_NAME halionbridge_assets.h
    SOURCES
        halion-lua/builder_bootstrap.vstpreset
        halion-lua/builder.lua
        halion-lua/macro_page_inject.lua
        halion-lua/preset_inspect.lua
        halion-lua/preset_remap.lua
)

set(HALIONBRIDGE_COMMON_DEFINITIONS
    JUCE_PLUGINHOST_VST3=1
    JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=1
    $<$<CONFIG:Debug>:DEBUG=1>
)

set(HALIONBRIDGE_DIAGNOSTIC_DEFINITIONS
    JUCE_VST3_DEBUGGING=1
    JUCE_LOG_ASSERTIONS=1
    JUCE_CATCH_UNHANDLED_EXCEPTIONS=1
    HALIONBRIDGE_DIAGNOSTIC_BUILD=1
)

set(HALIONBRIDGE_LIBRARY_SOURCES
    src/Bridge.cpp
    src/BuildManifest.cpp
    src/BuildWorker.cpp
    src/ChildProcessOutput.cpp
    src/CliCommand.cpp
    src/CrashDiagnostics.cpp
    src/Log.cpp
    src/MacroPageInjection.cpp
    src/BuildFile.cpp
    src/PathUtils.cpp
    src/PluginScan.cpp
    src/ProgressLog.cpp
    src/ProgressMarkers.cpp
    src/PresetInspection.cpp
    src/PresetRemap.cpp
    src/VstPresetMetadata.cpp
    src/VstPresetRender.cpp
    "${HALIONBRIDGE_BUILD_INFO_CPP}"
)

set(HALIONBRIDGE_STRICT_WARNING_OPTIONS)
if(MSVC)
    list(APPEND HALIONBRIDGE_STRICT_WARNING_OPTIONS
        /W4
        /WX
        /permissive-
        /Zc:__cplusplus
        /Zc:preprocessor
        /w44505 # Enable C4505: unreferenced local function has been removed.
    )
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    list(APPEND HALIONBRIDGE_STRICT_WARNING_OPTIONS -Wall -Wextra -Wpedantic -Werror)
endif()

function(enable_halionbridge_strict_warnings)
    if(HALIONBRIDGE_STRICT_WARNING_OPTIONS)
        set_source_files_properties(${ARGN} PROPERTIES
            COMPILE_OPTIONS "${HALIONBRIDGE_STRICT_WARNING_OPTIONS}"
        )
    endif()
endfunction()

enable_halionbridge_strict_warnings(${HALIONBRIDGE_LIBRARY_SOURCES})

if(HALIONBRIDGE_ENABLE_CONVERTERS)
    add_subdirectory(converters)
endif()

set(HALIONBRIDGE_LIBRARY_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/halionbridge_library_artefacts/$<CONFIG>"
)

function(configure_halionbridge_library target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_23)

    target_include_directories(${target_name}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/generated>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
    )

    target_compile_definitions(${target_name} PRIVATE
        ${HALIONBRIDGE_COMMON_DEFINITIONS}
        $<$<CONFIG:Debug>:${HALIONBRIDGE_DIAGNOSTIC_DEFINITIONS}>
        $<$<BOOL:${HALIONBRIDGE_ENABLE_DIAGNOSTICS}>:${HALIONBRIDGE_DIAGNOSTIC_DEFINITIONS}>
        $<$<BOOL:${HALIONBRIDGE_ENABLE_CRASH_DUMPS}>:HALIONBRIDGE_ENABLE_CRASH_DUMPS=1>
    )

    target_link_libraries(${target_name} PRIVATE
        halionbridge_assets
        juce::juce_events
        juce::juce_data_structures
        juce::juce_gui_basics
    )

    target_link_libraries(${target_name} PRIVATE
        CLI11::CLI11
        juce::juce_audio_processors
        juce::juce_audio_formats
        juce::juce_core
        juce::juce_cryptography
        spdlog::spdlog_header_only
    )

    if(WIN32 AND HALIONBRIDGE_ENABLE_CRASH_DUMPS)
        target_link_libraries(${target_name} PRIVATE Dbghelp)
    endif()
endfunction()

function(configure_halionbridge_juce_consumer target_name)
    target_include_directories(${target_name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/external/JUCE/modules
    )

    target_compile_definitions(${target_name} PRIVATE
        ${HALIONBRIDGE_COMMON_DEFINITIONS}
        $<$<CONFIG:Debug>:${HALIONBRIDGE_DIAGNOSTIC_DEFINITIONS}>
        $<$<BOOL:${HALIONBRIDGE_ENABLE_DIAGNOSTICS}>:${HALIONBRIDGE_DIAGNOSTIC_DEFINITIONS}>
        $<$<BOOL:${HALIONBRIDGE_ENABLE_CRASH_DUMPS}>:HALIONBRIDGE_ENABLE_CRASH_DUMPS=1>
    )

    target_link_libraries(${target_name} PRIVATE
        spdlog::spdlog_header_only
    )
endfunction()

add_library(halionbridge_shared SHARED ${HALIONBRIDGE_LIBRARY_SOURCES})
add_dependencies(halionbridge_shared halionbridge_generate_build_info)
set_target_properties(halionbridge_shared PROPERTIES
    OUTPUT_NAME halionbridge
    ARCHIVE_OUTPUT_DIRECTORY "${HALIONBRIDGE_LIBRARY_OUTPUT_DIRECTORY}"
    LIBRARY_OUTPUT_DIRECTORY "${HALIONBRIDGE_LIBRARY_OUTPUT_DIRECTORY}"
    RUNTIME_OUTPUT_DIRECTORY "${HALIONBRIDGE_LIBRARY_OUTPUT_DIRECTORY}"
)
configure_halionbridge_library(halionbridge_shared)
generate_export_header(halionbridge_shared
    BASE_NAME HALIONBRIDGE
    EXPORT_FILE_NAME "${CMAKE_CURRENT_BINARY_DIR}/generated/halionbridge/halionbridge_export.h"
)

add_library(halionbridge_static STATIC ${HALIONBRIDGE_LIBRARY_SOURCES})
add_dependencies(halionbridge_static halionbridge_generate_build_info)
set_target_properties(halionbridge_static PROPERTIES
    OUTPUT_NAME halionbridge_static
    ARCHIVE_OUTPUT_DIRECTORY "${HALIONBRIDGE_LIBRARY_OUTPUT_DIRECTORY}"
    LIBRARY_OUTPUT_DIRECTORY "${HALIONBRIDGE_LIBRARY_OUTPUT_DIRECTORY}"
    RUNTIME_OUTPUT_DIRECTORY "${HALIONBRIDGE_LIBRARY_OUTPUT_DIRECTORY}"
)
configure_halionbridge_library(halionbridge_static)
target_compile_definitions(halionbridge_static PUBLIC HALIONBRIDGE_STATIC_DEFINE)

if(HALIONBRIDGE_BUILD_CLI)
    # Create the Console Application
    juce_add_console_app(halionbridge
        PRODUCT_NAME "halionbridge")

    target_sources(halionbridge PRIVATE
        cli/Main.cpp
    )
    enable_halionbridge_strict_warnings(cli/Main.cpp)

    target_compile_features(halionbridge PRIVATE cxx_std_23)
    configure_halionbridge_juce_consumer(halionbridge)
    target_link_libraries(halionbridge PRIVATE halionbridge_static)

    if(HALIONBRIDGE_ENABLE_CONVERTERS)
        target_sources(halionbridge PRIVATE "${HALIONBRIDGE_CONVERTER_REGISTRATIONS_CPP}")
        target_compile_definitions(halionbridge PRIVATE HALIONBRIDGE_ENABLE_CONVERTERS=1)
        if(HALIONBRIDGE_CONVERTER_TARGETS)
            target_link_libraries(halionbridge PRIVATE ${HALIONBRIDGE_CONVERTER_TARGETS})
        else()
            target_link_libraries(halionbridge PRIVATE "${HALIONBRIDGE_CONVERTER_COMMON_TARGET}")
        endif()
    endif()
endif()

if(HALIONBRIDGE_BUILD_TESTS)
    add_library(halionbridge_public_header_smoke OBJECT
        tests/PublicHeaderSmoke.cpp
    )
    enable_halionbridge_strict_warnings(tests/PublicHeaderSmoke.cpp)

    target_compile_features(halionbridge_public_header_smoke PRIVATE cxx_std_23)
    target_include_directories(halionbridge_public_header_smoke PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )

    if(HALIONBRIDGE_ENABLE_CONVERTERS)
        target_compile_definitions(halionbridge_public_header_smoke PRIVATE HALIONBRIDGE_ENABLE_CONVERTERS=1)
        target_include_directories(halionbridge_public_header_smoke PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/converters/common/include
            ${CMAKE_CURRENT_SOURCE_DIR}/converters/sfz/include
        )
        if(HALIONBRIDGE_ENABLE_CONVERTER_DX7)
            target_compile_definitions(halionbridge_public_header_smoke PRIVATE HALIONBRIDGE_ENABLE_CONVERTER_DX7=1)
            target_include_directories(halionbridge_public_header_smoke PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/converters/dx7/include
            )
        endif()
    endif()

    # Create Unit Tests Executable
    juce_add_console_app(halionbridge_tests
        PRODUCT_NAME "halionbridge_tests")

    target_sources(halionbridge_tests PRIVATE
        tests/BuildManifestTests.cpp
        tests/MacroPageInjectionTests.cpp
        tests/Tests.cpp
        tests/VstPresetInspectionTests.cpp
        tests/VstPresetRenderTests.cpp
    )
    enable_halionbridge_strict_warnings(
        tests/BuildManifestTests.cpp
        tests/MacroPageInjectionTests.cpp
        tests/Tests.cpp
        tests/VstPresetInspectionTests.cpp
        tests/VstPresetRenderTests.cpp
    )

    if(HALIONBRIDGE_ENABLE_CONVERTER_DX7)
        target_sources(halionbridge_tests PRIVATE
            tests/BuildDirectoryEmitterAssetTests.cpp
            tests/Dx7ConverterTests.cpp
            tests/Dx7SysexTests.cpp
        )
        target_include_directories(halionbridge_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/converters/dx7/include
            ${CMAKE_CURRENT_SOURCE_DIR}/forks/dxsyx/include
        )
        target_compile_definitions(halionbridge_tests PRIVATE HALIONBRIDGE_ENABLE_CONVERTER_DX7=1)
        target_link_libraries(halionbridge_tests PRIVATE dxsyx::dxsyx)
        enable_halionbridge_strict_warnings(
            tests/BuildDirectoryEmitterAssetTests.cpp
            tests/Dx7ConverterTests.cpp
            tests/Dx7SysexTests.cpp
        )
    endif()

    target_compile_features(halionbridge_tests PRIVATE cxx_std_23)
    target_compile_definitions(halionbridge_tests PRIVATE JUCE_UNIT_TESTS=1)
    configure_halionbridge_juce_consumer(halionbridge_tests)
    target_link_libraries(halionbridge_tests PRIVATE halionbridge_static)

    if(HALIONBRIDGE_ENABLE_CONVERTERS)
        target_sources(halionbridge_tests PRIVATE "${HALIONBRIDGE_CONVERTER_REGISTRATIONS_CPP}")
        target_compile_definitions(halionbridge_tests PRIVATE HALIONBRIDGE_ENABLE_CONVERTERS=1)
        if(HALIONBRIDGE_CONVERTER_TARGETS)
            target_link_libraries(halionbridge_tests PRIVATE ${HALIONBRIDGE_CONVERTER_TARGETS})
        else()
            target_link_libraries(halionbridge_tests PRIVATE "${HALIONBRIDGE_CONVERTER_COMMON_TARGET}")
        endif()
    endif()

    if(BUILD_TESTING)
        add_test(NAME halionbridge_tests COMMAND halionbridge_tests)
        set_tests_properties(halionbridge_tests PROPERTIES
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            ENVIRONMENT "HALIONBRIDGE_FORBID_PLUGIN_INSTANTIATION=1"
        )

        if(HALIONBRIDGE_BUILD_CLI)
            function(add_halionbridge_cli_expect test_name expected_exit expected_regex)
                set(cli_args ${ARGN})
                string(REPLACE ";" "|" cli_args_joined "${cli_args}")
                add_test(NAME "${test_name}"
                    COMMAND "${CMAKE_COMMAND}"
                        "-DHALIONBRIDGE_CLI=$<TARGET_FILE:halionbridge>"
                        "-DHALIONBRIDGE_EXPECT_EXIT=${expected_exit}"
                        "-DHALIONBRIDGE_EXPECT_REGEX=${expected_regex}"
                        "-DHALIONBRIDGE_WORKING_DIRECTORY=${CMAKE_SOURCE_DIR}"
                        "-DHALIONBRIDGE_ARGS=${cli_args_joined}"
                        -P "${CMAKE_SOURCE_DIR}/cmake/expect_cli.cmake"
                )
                set_tests_properties("${test_name}" PROPERTIES
                    ENVIRONMENT "HALIONBRIDGE_FORBID_PLUGIN_INSTANTIATION=1"
                )
            endfunction()

            function(add_halionbridge_cli_reject test_name expected_exit reject_regex)
                set(cli_args ${ARGN})
                string(REPLACE ";" "|" cli_args_joined "${cli_args}")
                add_test(NAME "${test_name}"
                    COMMAND "${CMAKE_COMMAND}"
                        "-DHALIONBRIDGE_CLI=$<TARGET_FILE:halionbridge>"
                        "-DHALIONBRIDGE_EXPECT_EXIT=${expected_exit}"
                        "-DHALIONBRIDGE_REJECT_REGEX=${reject_regex}"
                        "-DHALIONBRIDGE_WORKING_DIRECTORY=${CMAKE_SOURCE_DIR}"
                        "-DHALIONBRIDGE_ARGS=${cli_args_joined}"
                        -P "${CMAKE_SOURCE_DIR}/cmake/expect_cli.cmake"
                )
                set_tests_properties("${test_name}" PROPERTIES
                    ENVIRONMENT "HALIONBRIDGE_FORBID_PLUGIN_INSTANTIATION=1"
                )
            endfunction()

            add_halionbridge_cli_expect(halionbridge_cli_help 0 "halionbridge [^\r\n]+" --help)
            add_halionbridge_cli_expect(halionbridge_cli_build_help 0 "halionbridge build <build-directory>" build --help)
            add_halionbridge_cli_expect(halionbridge_cli_build_help_version 0 "halionbridge [^\r\n]+" build --help)
            add_halionbridge_cli_expect(halionbridge_cli_build_help_chunk_default 0 "Defaults to 1000" build --help)
            add_halionbridge_cli_expect(halionbridge_cli_build_missing_directory_header 1 "^halionbridge [^\r\n]+" build)
            add_halionbridge_cli_expect(halionbridge_cli_build_missing_directory_error 1 "You must provide a build directory" build)
            add_halionbridge_cli_expect(halionbridge_cli_build_missing_directory_help 1 "halionbridge build <build-directory>" build)
            add_halionbridge_cli_reject(halionbridge_cli_build_missing_directory_no_log_prefix 1 "\\[[0-9][0-9][0-9][0-9]-" build)
            add_halionbridge_cli_reject(halionbridge_cli_build_missing_path_no_help 1 "Usage:" build "${CMAKE_BINARY_DIR}/missing-build-dir")
            add_halionbridge_cli_reject(halionbridge_cli_build_missing_path_no_log_prefix 1 "\\[[0-9][0-9][0-9][0-9]-" build "${CMAKE_BINARY_DIR}/missing-build-dir")
            add_halionbridge_cli_expect(halionbridge_cli_init_help 0 "halionbridge init <build-directory>" init --help)
            add_halionbridge_cli_expect(halionbridge_cli_init_missing_directory_header 1 "^halionbridge [^\r\n]+" init)
            add_halionbridge_cli_expect(halionbridge_cli_init_missing_directory_help 1 "halionbridge init <build-directory>" init)
            add_halionbridge_cli_expect(halionbridge_cli_remap_help 0 "halionbridge remap-vstpresets --input-directory" remap-vstpresets --help)
            add_halionbridge_cli_expect(halionbridge_cli_remap_missing_required_header 1 "^halionbridge [^\r\n]+" remap-vstpresets)
            add_halionbridge_cli_expect(halionbridge_cli_remap_missing_required_help 1 "halionbridge remap-vstpresets --input-directory" remap-vstpresets)
            add_halionbridge_cli_reject(halionbridge_cli_remap_missing_required_no_log_prefix 1 "\\[[0-9][0-9][0-9][0-9]-" remap-vstpresets)
            add_halionbridge_cli_expect(halionbridge_cli_inspect_help 0
                "halionbridge inspect-vstpresets --input"
                inspect-vstpresets --help
            )
            add_halionbridge_cli_expect(halionbridge_cli_inspect_missing_required_header 1
                "^halionbridge [^\r\n]+"
                inspect-vstpresets
            )
            add_halionbridge_cli_expect(halionbridge_cli_inspect_missing_required_help 1
                "halionbridge inspect-vstpresets --input"
                inspect-vstpresets
            )
            add_halionbridge_cli_reject(halionbridge_cli_inspect_missing_required_no_log_prefix 1
                "\\[[0-9][0-9][0-9][0-9]-"
                inspect-vstpresets
            )
            add_halionbridge_cli_expect(halionbridge_cli_render_help 0
                "halionbridge render-vstpresets --input"
                render-vstpresets --help
            )
            add_halionbridge_cli_expect(halionbridge_cli_render_missing_required_header 1
                "^halionbridge [^\r\n]+"
                render-vstpresets
            )
            add_halionbridge_cli_expect(halionbridge_cli_render_missing_required_help 1
                "halionbridge render-vstpresets --input"
                render-vstpresets
            )
            add_halionbridge_cli_reject(halionbridge_cli_render_missing_required_no_log_prefix 1
                "\\[[0-9][0-9][0-9][0-9]-"
                render-vstpresets
            )
            add_halionbridge_cli_expect(halionbridge_cli_inject_macro_page_help 0
                "halionbridge inject-macro-page --input-directory"
                inject-macro-page --help
            )
            add_halionbridge_cli_expect(halionbridge_cli_inject_macro_page_missing_required_header 1
                "^halionbridge [^\r\n]+"
                inject-macro-page
            )
            add_halionbridge_cli_expect(halionbridge_cli_inject_macro_page_missing_required_help 1
                "halionbridge inject-macro-page --input-directory"
                inject-macro-page
            )
            add_halionbridge_cli_reject(halionbridge_cli_inject_macro_page_missing_required_no_log_prefix 1
                "\\[[0-9][0-9][0-9][0-9]-"
                inject-macro-page
            )
            add_halionbridge_cli_expect(halionbridge_cli_vstpreset_metadata_help 0
                "halionbridge vstpreset-metadata export"
                vstpreset-metadata --help
            )
            add_halionbridge_cli_expect(halionbridge_cli_vstpreset_metadata_export_help 0
                "halionbridge vstpreset-metadata export --input-directory"
                vstpreset-metadata export --help
            )
            add_halionbridge_cli_expect(halionbridge_cli_vstpreset_metadata_missing_required_header 1
                "^halionbridge [^\r\n]+"
                vstpreset-metadata export
            )
            add_halionbridge_cli_expect(halionbridge_cli_vstpreset_metadata_missing_required_help 1
                "halionbridge vstpreset-metadata export --input-directory"
                vstpreset-metadata export
            )
            add_halionbridge_cli_reject(halionbridge_cli_vstpreset_metadata_missing_required_no_log_prefix 1
                "\\[[0-9][0-9][0-9][0-9]-"
                vstpreset-metadata export
            )
            add_halionbridge_cli_expect(halionbridge_cli_unknown_command_help 1 "Usage:" does-not-exist)
            add_halionbridge_cli_expect(halionbridge_cli_convert_list_header 0 "^halionbridge [^\r\n]+" convert --list)
            add_halionbridge_cli_reject(halionbridge_cli_help_no_converter_visibility_hint 0
                "public converter|incognito|hidden converter|unlisted converter"
                --help
            )
            add_halionbridge_cli_reject(halionbridge_cli_convert_list_no_converter_visibility_hint 0
                "public converter|incognito|hidden converter|unlisted converter"
                convert --list
            )

            if(HALIONBRIDGE_ENABLE_CONVERTERS)
                add_halionbridge_cli_expect(halionbridge_cli_convert_help 0 "halionbridge convert <converter-id>" convert --help)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_help 0 "halionbridge convert sfz <source-path>" convert sfz --help)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_help_version 0 "halionbridge [^\r\n]+" convert sfz --help)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_help_preset_target 0 "--preset-target <halion\|halion-sonic>" convert sfz --help)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_invalid_preset_target 1 "expected halion or halion-sonic" convert sfz --preset-target invalid)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_rejects_sonic_layer 1 "halion-sonic requires --preset-type program" convert sfz --preset-target halion-sonic --preset-type layer)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_missing_source_header 1 "^halionbridge [^\r\n]+" convert sfz)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_missing_source_error 1 "requires a source path" convert sfz)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_missing_source_help 1 "halionbridge convert sfz <source-path>" convert sfz)
                add_halionbridge_cli_reject(halionbridge_cli_convert_sfz_missing_source_no_log_prefix 1 "\\[[0-9][0-9][0-9][0-9]-" convert sfz)
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_missing_path_header 1 "^halionbridge [^\r\n]+" convert sfz "${CMAKE_BINARY_DIR}/missing-sfz-source")
                add_halionbridge_cli_reject(halionbridge_cli_convert_sfz_missing_path_no_help 1 "Usage:" convert sfz "${CMAKE_BINARY_DIR}/missing-sfz-source")
                add_halionbridge_cli_reject(halionbridge_cli_convert_sfz_missing_path_no_log_prefix 1 "\\[[0-9][0-9][0-9][0-9]-" convert sfz "${CMAKE_BINARY_DIR}/missing-sfz-source")
                add_halionbridge_cli_expect(halionbridge_cli_convert_sfz_rejects_non_sfz_file 1 "SFZ source file must have a \\.sfz extension" convert sfz "${CMAKE_SOURCE_DIR}/README.md")
                if(HALIONBRIDGE_ENABLE_CONVERTER_DX7)
                    add_halionbridge_cli_expect(halionbridge_cli_convert_dx7_help 0 "halionbridge convert dx7 <source-path>" convert dx7 --help)
                    add_halionbridge_cli_expect(halionbridge_cli_convert_dx7_help_preset_target 0 "--preset-target <halion\|halion-sonic>" convert dx7 --help)
                    add_halionbridge_cli_expect(halionbridge_cli_convert_dx7_invalid_preset_target 1 "expected halion or halion-sonic" convert dx7 --preset-target invalid)
                    add_halionbridge_cli_expect(halionbridge_cli_convert_dx7_rejects_sonic_layer 1 "halion-sonic requires --preset-type program" convert dx7 --preset-target halion-sonic --preset-type layer)
                    add_halionbridge_cli_expect(halionbridge_cli_convert_dx7_missing_source_error 1 "requires a source path" convert dx7)
                    add_halionbridge_cli_expect(halionbridge_cli_convert_dx7_rejects_non_syx_file 1 "DX7 source file must have a \\.syx extension" convert dx7 "${CMAKE_SOURCE_DIR}/README.md")
                endif()
            endif()
        endif()
    endif()
endif()
