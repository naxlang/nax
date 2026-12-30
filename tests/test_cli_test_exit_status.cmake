set(fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/test_cli_test_exit_status")
file(MAKE_DIRECTORY "${fixture_dir}")
file(WRITE "${fixture_dir}/main.n" [=[
import testing

test 'intentional failure' {
    testing.assert(false)
}

test 'continues after failure' {
    testing.assert(true)
}
]=])

function(check_exit_status expected_status expected_summary)
    execute_process(
            COMMAND "${CMAKE_COMMAND}" -E env "NAX_ROOT=${NAX_ROOT}"
                    "${NAX_BIN}" test ${ARGN} main.n
            WORKING_DIRECTORY "${fixture_dir}"
            RESULT_VARIABLE status
            OUTPUT_VARIABLE stdout
            ERROR_VARIABLE stderr)
    string(FIND "${stdout}" "${expected_summary}" summary_offset)
    if (NOT status STREQUAL "${expected_status}" OR summary_offset EQUAL -1)
        message(FATAL_ERROR
                "Expected status ${expected_status} and summary '${expected_summary}', got ${status}\n"
                "${stdout}${stderr}")
    endif ()
endfunction()

check_exit_status(1 "1 passed; 0 skipped; 1 failed.")
check_exit_status(0 "1 passed; 1 skipped; 0 failed." --skip "intentional failure")

# a file that is no .n gets a message, not an assert
execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env "NAX_ROOT=${NAX_ROOT}" "${NAX_BIN}" test main.x
        WORKING_DIRECTORY "${fixture_dir}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr)
if (NOT status STREQUAL "1" OR
        NOT stdout STREQUAL "must specify the compile target with suffix n, example: nax test main.n\n")
    message(FATAL_ERROR "Unexpected result of nax test main.x: ${status}\n${stdout}${stderr}")
endif ()
