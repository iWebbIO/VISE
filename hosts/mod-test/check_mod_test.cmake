# Runs vise-mod-test on the sample mods: one whose tests pass, one with failing tests and a
# script error, one without tests, and one whose test file does not compile. Then a new mod from the Luau scaffold, whose starter
# tests must pass as generated.
foreach(var RUNNER SAMPLES LIB NATIVES)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "${var} is required")
    endif()
endforeach()

function(run_sample name expected_exit)
    execute_process(
        COMMAND "${RUNNER}" "${SAMPLES}/${name}" --lib "${LIB}" --natives "${NATIVES}" ${ARGN}
        TIMEOUT 30
        RESULT_VARIABLE exit_code
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
    )
    set(output "${out}${err}" PARENT_SCOPE)
    if(NOT exit_code STREQUAL "${expected_exit}")
        message(FATAL_ERROR "${name}: exited with ${exit_code}, expected ${expected_exit}\n${out}\n${err}")
    endif()
endfunction()

function(expect name text)
    string(FIND "${output}" "${text}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "${name}: the output has no '${text}'\n${output}")
    endif()
endfunction()

function(expect_not name text)
    string(FIND "${output}" "${text}" at)
    if(NOT at EQUAL -1)
        message(FATAL_ERROR "${name}: the output should not have '${text}'\n${output}")
    endif()
endfunction()

run_sample(passing 0)
expect(passing "PASS tests/greeter.test.luau > greets by name")
expect(passing "PASS tests/greeter.test.luau > warps the player with a faked handle")
expect(passing "PASS tests/greeter.test.luau > reports where the player is once a second")
expect(passing "PASS tests/greeter.test.luau > VISE's own natives answer offline and can be faked")
expect(passing "PASS tests/greeter.test.luau > compares tables by what they hold")
expect(passing "5 passed, 0 failed (1 file)")
expect_not(passing "vise_test__")

run_sample(failing 1)
expect(failing "PASS tests/counter.test.luau > counts once")
expect(failing "FAIL tests/counter.test.luau > counts twice")
expect(failing "tests/counter.test.luau:11: expected a log line containing \"count 2\"")
expect(failing "FAIL tests/counter.test.luau > fakes only known natives")
expect(failing "unknown native 'NOT_A::REAL_NATIVE'")
expect(failing "PASS tests/counter.test.luau > a script error fails the file")
expect(failing "FAIL tests/counter.test.luau: Luau event handler failed")
expect(failing "counter.luau:15: attempt to index nil with 'field'")
expect(failing "FAIL tests/counter.test.luau > a NaN is not near anything")
expect(failing "expected 1 (within 0.001), got nan")
expect(failing "FAIL tests/counter.test.luau > tables that differ")
expect(failing "expected {1, 2, {x = 4}}, got {1, 2, {x = 3}}")
expect(failing "FAIL tests/counter.test.luau > raises a table")
expect(failing "raised {code = 7}")
expect(failing "PASS tests/counter.test.luau > same name")
expect(failing "PASS tests/counter.test.luau > same name (2)")
expect(failing "4 passed, 6 failed (1 file)")
expect_not(failing "vise_test__")

run_sample(keys 0)
expect(keys "PASS tests/toggle.test.luau > one press toggles once")
expect(keys "PASS tests/toggle.test.luau > a held key stays down until released")
expect(keys "PASS tests/toggle.test.luau > an unknown key name is an error")
expect(keys "PASS tests/toggle.test.luau > no controller until a test uses one")
expect(keys "PASS tests/toggle.test.luau > controller buttons and sticks")
expect(keys "5 passed, 0 failed (1 file)")

# A run cut short names the limit as given, not rounded down to a whole second.
run_sample(passing 1 --seconds 0.5)
expect(passing "did not finish within 0.5 seconds of game time")
run_sample(passing 2 --tick 1e-300)
expect(passing "--tick needs")

run_sample(empty 2)
expect(empty "no tests found")

run_sample(broken 1)
expect(broken "FAIL tests/broken.test.luau: Luau reload rejected")
expect(broken "tests/broken.test.luau:4: ")
expect(broken "0 passed, 1 failed (1 file)")
expect_not(broken "did not finish")
expect_not(broken "vise_test__")

run_sample(handler_error 1)
expect(handler_error "PASS tests/handler_error.test.luau > still runs afterwards")
expect(handler_error "Luau event handler failed")

# On GitHub Actions each failure is also an annotation on its test line. The file is a
# property there, so a comma or colon in it (a drive letter in an absolute path) is escaped.
if(DEFINED WORK)
    set(annotations "${WORK}-annotations")
    file(REMOVE_RECURSE "${annotations}")
    file(WRITE "${annotations}/odd.luau" "vise.log(\"loaded\")\n")
    file(WRITE "${annotations}/tests/a,b.test.luau"
        "local T = require(\"vise_test\")\nT.test(\"one\", function()\n    T.equal(1, 2)\nend)\n")
    set(ENV{GITHUB_ACTIONS} "true")
    execute_process(
        COMMAND "${RUNNER}" "${annotations}" --lib "${LIB}" --natives "${NATIVES}"
        WORKING_DIRECTORY "${annotations}"
        TIMEOUT 30
        RESULT_VARIABLE exit_code
        OUTPUT_VARIABLE output
        ERROR_VARIABLE err
    )
    string(APPEND output "${err}")
    expect(annotations "::error file=tests/a%2Cb.test.luau,line=3::")
    # Run from another folder, the file is named by its absolute path.
    execute_process(
        COMMAND "${RUNNER}" "${SAMPLES}/failing" --lib "${LIB}" --natives "${NATIVES}"
        WORKING_DIRECTORY "${annotations}"
        TIMEOUT 30
        RESULT_VARIABLE exit_code
        OUTPUT_VARIABLE output
        ERROR_VARIABLE err
    )
    string(APPEND output "${err}")
    if(NOT output MATCHES "::error file=[^,:\n]*counter\\.test\\.luau,line=11::")
        message(FATAL_ERROR "annotations: no escaped absolute file for counter.test.luau\n${output}")
    endif()
    unset(ENV{GITHUB_ACTIONS})
    file(REMOVE_RECURSE "${annotations}")
endif()

run_sample(kit2 0)
expect(kit2 "PASS tests/kit2.test.luau > captures str and buf arguments and applies fake_out_buf")
expect(kit2 "PASS tests/kit2.test.luau > fake_seq returns scripted values per call and clamps to last")
expect(kit2 "PASS tests/kit2.test.luau > reload triggers on_unload and preserves vise.hot state")
expect(kit2 "PASS tests/kit2.test.luau > storage_seed and storage_read inspect persistent storage")
expect(kit2 "5 passed, 0 failed (1 file)")

# Verify --json - (stdout pure JSON) and --json <file> + --junit <file> reporting.
run_sample(kit2 0 --json -)
expect(kit2 "\"schema\": \"vise.mod_test_report.v1\"")
expect(kit2 "\"passed\": 5")
expect(kit2 "\"failed\": 0")
expect_not(kit2 "PASS tests/kit2.test.luau")

if(DEFINED WORK)
    set(report_dir "${WORK}-reports")
    file(REMOVE_RECURSE "${report_dir}")
    run_sample(failing 1 --json "${report_dir}/report.json" --junit "${report_dir}/junit.xml")
    if(NOT EXISTS "${report_dir}/report.json")
        message(FATAL_ERROR "reports: report.json was not written")
    endif()
    if(NOT EXISTS "${report_dir}/junit.xml")
        message(FATAL_ERROR "reports: junit.xml was not written")
    endif()
    file(READ "${report_dir}/report.json" json_text)
    string(FIND "${json_text}" "\"schema\": \"vise.mod_test_report.v1\"" has_schema)
    string(FIND "${json_text}" "\"passed\": 4" has_passed)
    string(FIND "${json_text}" "\"failed\": 6" has_failed)
    if(has_schema EQUAL -1 OR has_passed EQUAL -1 OR has_failed EQUAL -1)
        message(FATAL_ERROR "reports: unexpected report.json content:\n${json_text}")
    endif()
    file(READ "${report_dir}/junit.xml" junit_text)
    string(FIND "${junit_text}" "<testsuites tests=\"10\" failures=\"6\"" has_suites)
    string(FIND "${junit_text}" "<failure message=" has_failure)
    if(has_suites EQUAL -1 OR has_failure EQUAL -1)
        message(FATAL_ERROR "reports: unexpected junit.xml content:\n${junit_text}")
    endif()
    file(REMOVE_RECURSE "${report_dir}")
endif()

# Check --list and case-insensitive --filter
run_sample(kit2 0 --list)
expect(kit2 "tests/kit2.test.luau")

run_sample(kit2 0 --filter "MATCHERS AND NATIVE CALL")
expect(kit2 "1 passed, 0 failed (1 file)")

if(DEFINED SCAFFOLD AND DEFINED WORK)
    file(REMOVE_RECURSE "${WORK}")
    if(SCAFFOLD MATCHES "\\.sh$")
        find_program(BASH_EXE NAMES bash REQUIRED)
        execute_process(
            COMMAND "${BASH_EXE}" "${SCAFFOLD}" --name "Starter Mod" --lang luau --out "${WORK}"
            RESULT_VARIABLE exit_code
            OUTPUT_VARIABLE out
            ERROR_VARIABLE err
        )
    else()
        find_program(POWERSHELL NAMES pwsh powershell REQUIRED)
        execute_process(
            COMMAND "${POWERSHELL}" -NoProfile -ExecutionPolicy Bypass -File "${SCAFFOLD}"
                -Name "Starter Mod" -Language luau -OutDir "${WORK}"
            RESULT_VARIABLE exit_code
            OUTPUT_VARIABLE out
            ERROR_VARIABLE err
        )
    endif()
    if(NOT exit_code EQUAL 0)
        message(FATAL_ERROR "the Luau scaffold failed (${exit_code})\n${out}\n${err}")
    endif()
    get_filename_component(SAMPLES "${WORK}" DIRECTORY)
    get_filename_component(starter "${WORK}" NAME)
    run_sample("${starter}" 0)
    expect(starter "PASS tests/starter_mod.test.luau > starts ticking")
    expect(starter "2 passed, 0 failed (1 file)")
endif()
