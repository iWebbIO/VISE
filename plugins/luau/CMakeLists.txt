include(FetchContent)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Luau 0.748. Populate here, then exclude the upstream CLI, tooling and
# dependency-only projects from the default build.
FetchContent_Declare(vise_luau
    URL "https://codeload.github.com/luau-lang/luau/tar.gz/3d91c9d5c280c95bfc4be63aac46012cf861d394"
    URL_HASH SHA256=4d88a27f5811761fced8ac81b5191dbeef2803b07127fc866272fb53f1c2ec90
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    SOURCE_SUBDIR vise-populate-only
)
FetchContent_MakeAvailable(vise_luau)

set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(LUAU_BUILD_CLI OFF)
set(LUAU_BUILD_TESTS OFF)
set(LUAU_BUILD_WEB OFF)
set(LUAU_BUILD_SHARED OFF)
set(_vise_had_werror FALSE)
if(DEFINED CMAKE_COMPILE_WARNING_AS_ERROR)
    set(_vise_had_werror TRUE)
    set(_vise_saved_werror "${CMAKE_COMPILE_WARNING_AS_ERROR}")
endif()
set(CMAKE_COMPILE_WARNING_AS_ERROR OFF)
add_subdirectory("${vise_luau_SOURCE_DIR}" "${vise_luau_BINARY_DIR}" EXCLUDE_FROM_ALL)
if(_vise_had_werror)
    set(CMAKE_COMPILE_WARNING_AS_ERROR "${_vise_saved_werror}")
else()
    unset(CMAKE_COMPILE_WARNING_AS_ERROR)
endif()

foreach(_luau_target IN ITEMS Luau.Common Luau.Ast Luau.Bytecode Luau.Compiler Luau.VM)
    if(TARGET ${_luau_target})
        set_target_properties(${_luau_target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()
endforeach()

add_library(vise_luau_plugin SHARED
    src/plugin.cpp
    src/directory_watch.cpp
    src/guarded_read.cpp
    src/luau_config.cpp
    src/opus_audio.cpp
    src/storage.cpp
    src/input_keys.cpp
    src/input_pad.cpp
    src/linux_evdev_input.cpp
)
target_compile_features(vise_luau_plugin PRIVATE cxx_std_20)
target_include_directories(vise_luau_plugin PRIVATE "${PROJECT_SOURCE_DIR}/core/include")
target_link_libraries(vise_luau_plugin PRIVATE vise_luau_host_api Luau.Compiler Luau.VM)
if(WIN32)
    set_target_properties(vise_luau_plugin PROPERTIES
        PREFIX ""
        OUTPUT_NAME "vise-luau"
        SUFFIX ".asi"
    )
else()
    find_package(Threads REQUIRED)
    target_link_libraries(vise_luau_plugin PRIVATE Threads::Threads)
    set_target_properties(vise_luau_plugin PROPERTIES
        PREFIX "lib"
        OUTPUT_NAME "vise-luau"
        SUFFIX ".so"
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    if(UNIX AND NOT APPLE)
        target_link_options(vise_luau_plugin PRIVATE -Wl,--exclude-libs,ALL)
    endif()
endif()
if(MSVC)
    target_compile_options(vise_luau_plugin PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(vise_luau_plugin PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(VISE_BUILD_LUAU_TESTS AND BUILD_TESTING AND TARGET vise_offline_core)
    set(_luau_eco_header [=[
#pragma once
constexpr auto luau_plugin_path = u8R"vise($<TARGET_FILE:vise_luau_plugin>)vise";
constexpr auto luau_test_temp_base = u8R"vise(@CMAKE_CURRENT_BINARY_DIR@/test-tmp/$<CONFIG>)vise";
constexpr auto luau_examples_dir = u8R"vise(@PROJECT_SOURCE_DIR@/scripts/examples)vise";
]=])
    if(WIN32)
        # A stand-in xinput1_4.dll the tests load by full path to drive vise.input.pad_*.
        # It lives in its own folder so it never sits next to the real proxy.
        add_library(vise_luau_fake_xinput SHARED tests/fake_xinput.cpp)
        target_compile_features(vise_luau_fake_xinput PRIVATE cxx_std_20)
        set_target_properties(vise_luau_fake_xinput PROPERTIES
            PREFIX ""
            OUTPUT_NAME "xinput1_4"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-xinput"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-xinput"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-xinput"
            PDB_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-xinput"
        )
        if(MSVC)
            target_compile_options(vise_luau_fake_xinput PRIVATE /W4 /permissive- /utf-8)
        else()
            target_compile_options(vise_luau_fake_xinput PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        string(APPEND _luau_eco_header
            "constexpr auto luau_fake_xinput_path = u8R\"vise($<TARGET_FILE:vise_luau_fake_xinput>)vise\";
")
    endif()
    string(CONFIGURE "${_luau_eco_header}" _luau_eco_header @ONLY)
    file(GENERATE
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/luau_ecosystem_config.hpp"
        CONTENT "${_luau_eco_header}"
    )

    add_executable(vise_luau_ecosystem_tests
        tests/luau_ecosystem_tests.cpp
        src/directory_watch.cpp
        src/guarded_read.cpp
        src/luau_config.cpp
        src/opus_audio.cpp
        src/storage.cpp
        src/input_keys.cpp
        src/input_pad.cpp
        src/linux_evdev_input.cpp
    )
    target_compile_features(vise_luau_ecosystem_tests PRIVATE cxx_std_20)
    target_include_directories(vise_luau_ecosystem_tests PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
    )
    target_link_libraries(vise_luau_ecosystem_tests PRIVATE
        vise::offline_core
        vise_luau_host_api
        ${CMAKE_DL_LIBS}
    )
    if(NOT WIN32)
        target_link_libraries(vise_luau_ecosystem_tests PRIVATE Threads::Threads)
    endif()
    add_dependencies(vise_luau_ecosystem_tests vise_luau_plugin)
    if(TARGET vise_luau_fake_xinput)
        add_dependencies(vise_luau_ecosystem_tests vise_luau_fake_xinput)
    endif()
    if(MSVC)
        target_compile_options(vise_luau_ecosystem_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(vise_luau_ecosystem_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    foreach(_eco_scenario IN ITEMS unit events storage input linux_evdev_input diagnostics showcases timers_hashes require_and_config menu_bridge_and_libs list_menu_helpers directory_watch unload audio_opus)
        add_test(
            NAME vise.offline.luau_ecosystem_${_eco_scenario}
            COMMAND vise_luau_ecosystem_tests ${_eco_scenario}
        )
        set_tests_properties(vise.offline.luau_ecosystem_${_eco_scenario} PROPERTIES TIMEOUT 15)
    endforeach()

    add_executable(vise_luau_opus_audio_tests
        tests/opus_audio_tests.cpp
        src/opus_audio.cpp
    )
    target_compile_features(vise_luau_opus_audio_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(vise_luau_opus_audio_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(vise_luau_opus_audio_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(
        NAME vise.offline.luau_opus_audio_hardening
        COMMAND vise_luau_opus_audio_tests
    )
    set_tests_properties(vise.offline.luau_opus_audio_hardening PROPERTIES TIMEOUT 15)
endif()

if(VISE_BUILD_LUAU_PLUGIN)
    install(TARGETS vise_luau_plugin
        RUNTIME DESTINATION bin
        LIBRARY DESTINATION bin
    )
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/README.md" DESTINATION .)
    install(FILES "${vise_luau_SOURCE_DIR}/LICENSE.txt" DESTINATION licenses RENAME Luau.txt)
    install(FILES "${PROJECT_SOURCE_DIR}/scripts/examples/hello.lua"
        DESTINATION examples RENAME hello.luau)
endif()
