# vise-mod-test: runs a Luau mod's tests offline against a fake game (`vise-manage test`).
add_executable(vise_mod_test
    main.cpp
    "${PROJECT_SOURCE_DIR}/plugins/luau/src/storage.cpp"
)
target_compile_features(vise_mod_test PRIVATE cxx_std_20)
target_link_libraries(vise_mod_test PRIVATE vise::offline_core vise_luau_host_api ${CMAKE_DL_LIBS})
set_target_properties(vise_mod_test PROPERTIES OUTPUT_NAME "vise-mod-test")
if(MSVC)
    target_compile_options(vise_mod_test PRIVATE /W4 /permissive- /utf-8)
elseif(MINGW)
    target_link_options(vise_mod_test PRIVATE -municode)
else()
    target_compile_options(vise_mod_test PRIVATE -Wall -Wextra -Wpedantic)

    add_test(
        NAME vise.offline.luau_lib.gameplay_helpers
        COMMAND "$<TARGET_FILE:vise_mod_test>"
            "${PROJECT_SOURCE_DIR}/tests/luau-lib/gameplay_helpers"
            --lib "${PROJECT_SOURCE_DIR}/scripts/lib"
            --natives "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
    )
    set_tests_properties(vise.offline.luau_lib.gameplay_helpers PROPERTIES TIMEOUT 60)

    add_test(
        NAME vise.offline.luau_lib.game_ui_phone
        COMMAND "$<TARGET_FILE:vise_mod_test>"
            "${PROJECT_SOURCE_DIR}/tests/luau-lib/game_ui_phone"
            --lib "${PROJECT_SOURCE_DIR}/scripts/lib"
            --natives "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
    )
    set_tests_properties(vise.offline.luau_lib.game_ui_phone PROPERTIES TIMEOUT 60)

    add_test(
        NAME vise.offline.luau_lib.ui_kit
        COMMAND "$<TARGET_FILE:vise_mod_test>"
            "${PROJECT_SOURCE_DIR}/tests/luau-lib/ui_kit"
            --lib "${PROJECT_SOURCE_DIR}/scripts/lib"
            --natives "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
    )
    set_tests_properties(vise.offline.luau_lib.ui_kit PROPERTIES TIMEOUT 60)
endif()
# The runner loads the Luau plugin from its own folder, so put a copy there in the build tree too.
if(TARGET vise_luau_plugin)
    add_dependencies(vise_mod_test vise_luau_plugin)
    add_custom_command(TARGET vise_mod_test POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:vise_luau_plugin>" "$<TARGET_FILE_DIR:vise_mod_test>"
        VERBATIM)
endif()

install(TARGETS vise_mod_test RUNTIME DESTINATION bin)
file(GLOB _vise_mod_test_libs CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/scripts/lib/*.luau")
list(FILTER _vise_mod_test_libs EXCLUDE REGEX "/ui_kit_font_game\\.luau$")
install(FILES ${_vise_mod_test_libs} DESTINATION scripts/lib)
install(FILES "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json" DESTINATION profiles)

if(BUILD_TESTING AND TARGET vise_luau_plugin)
    if(WIN32)
        set(_vise_mod_test_scaffold "${PROJECT_SOURCE_DIR}/scripts/create-vise-mod.ps1")
    else()
        set(_vise_mod_test_scaffold "${PROJECT_SOURCE_DIR}/scripts/create-vise-mod.sh")
    endif()
    add_test(
        NAME vise.offline.mod_test.runner
        COMMAND "${CMAKE_COMMAND}"
            "-DRUNNER=$<TARGET_FILE:vise_mod_test>"
            "-DSAMPLES=${CMAKE_CURRENT_SOURCE_DIR}/samples"
            "-DLIB=${PROJECT_SOURCE_DIR}/scripts/lib"
            "-DNATIVES=${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
            "-DSCAFFOLD=${_vise_mod_test_scaffold}"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/starter-mod"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_mod_test.cmake"
    )
    set_tests_properties(vise.offline.mod_test.runner PROPERTIES TIMEOUT 60)

    # scripts/lib/body_prop.luau against its fake game (tests/luau-lib/body_prop).
    add_test(
        NAME vise.offline.luau_lib.body_prop
        COMMAND vise_mod_test "${PROJECT_SOURCE_DIR}/tests/luau-lib/body_prop"
            --lib "${PROJECT_SOURCE_DIR}/scripts/lib"
            --natives "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
    )
    set_tests_properties(vise.offline.luau_lib.body_prop PROPERTIES TIMEOUT 60)

    add_test(
        NAME vise.offline.luau_lib.core_libs
        COMMAND "$<TARGET_FILE:vise_mod_test>"
            "${PROJECT_SOURCE_DIR}/tests/luau-lib/core_libs"
            --lib "${PROJECT_SOURCE_DIR}/scripts/lib"
            --natives "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
    )
    set_tests_properties(vise.offline.luau_lib.core_libs PROPERTIES TIMEOUT 60)

    add_test(
        NAME vise.offline.luau_lib.gameplay_frameworks
        COMMAND "$<TARGET_FILE:vise_mod_test>"
            "${PROJECT_SOURCE_DIR}/tests/luau-lib/gameplay_frameworks"
            --lib "${PROJECT_SOURCE_DIR}/scripts/lib"
            --natives "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
    )
    set_tests_properties(vise.offline.luau_lib.gameplay_frameworks PROPERTIES TIMEOUT 60)

    add_test(
        NAME vise.offline.luau_lib.devbridge_shop
        COMMAND "$<TARGET_FILE:vise_mod_test>"
            "${PROJECT_SOURCE_DIR}/tests/luau-lib/devbridge_shop"
            --lib "${PROJECT_SOURCE_DIR}/scripts/lib"
            --natives "${PROJECT_SOURCE_DIR}/profiles/natives.1.0.2.1.json"
    )
    set_tests_properties(vise.offline.luau_lib.devbridge_shop PROPERTIES TIMEOUT 60)
endif()
