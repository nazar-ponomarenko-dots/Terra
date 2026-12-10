# End-to-end test driver.
#
# Required variables:
#   TERRA     - path to the terra compiler binary
#   COMPILER  - C compiler used to build the generated code
#   SOURCE    - Tesseract source file to compile
#   EXPECT    - substring expected in the program output (ignored when
#               EXPECT_PANIC is set)
#   WORK      - scratch directory for generated artifacts
#
# Optional variables:
#   SAFE_MODE    - pass --safe to terra
#   VERIFY_MODE  - pass --verify to terra
#   STRICT_OWNERSHIP - pass --strict-ownership to terra
#   EXPECT_PANIC - require the program to fail with a "runtime error" message

foreach(var TERRA COMPILER SOURCE WORK)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "e2e.cmake: missing required variable ${var}")
    endif()
endforeach()

file(MAKE_DIRECTORY "${WORK}")
set(generated "${WORK}/program.c")
set(binary "${WORK}/program")

# Optional extra flags for the C compiler, e.g. sanitizers.
if(DEFINED CFLAGS)
    separate_arguments(extra_cflags UNIX_COMMAND "${CFLAGS}")
else()
    set(extra_cflags)
endif()

set(terra_args "${SOURCE}" -o "${generated}")
if(SAFE_MODE)
    list(APPEND terra_args --safe)
endif()
if(VERIFY_MODE)
    list(APPEND terra_args --verify)
endif()
if(STRICT_OWNERSHIP)
    list(APPEND terra_args --strict-ownership)
endif()

execute_process(
    COMMAND "${TERRA}" ${terra_args}
    RESULT_VARIABLE terra_result
    OUTPUT_VARIABLE terra_stdout
    ERROR_VARIABLE terra_stderr
)
if(NOT terra_result EQUAL 0)
    message(FATAL_ERROR
        "terra failed (${terra_result})\nstdout:\n${terra_stdout}\nstderr:\n${terra_stderr}")
endif()
if(NOT EXISTS "${generated}")
    message(FATAL_ERROR "terra did not produce ${generated}")
endif()

# Generated code must be warning-free, not merely compilable: invalid or
# sloppy output (unused helpers, implicit conversions, ...) fails the suite.
execute_process(
    COMMAND "${COMPILER}" -std=c99 -Wall -Wextra -Werror
            ${extra_cflags} "${generated}" -o "${binary}" -lm
    RESULT_VARIABLE cc_result
    OUTPUT_VARIABLE cc_stdout
    ERROR_VARIABLE cc_stderr
)
if(NOT cc_result EQUAL 0)
    message(FATAL_ERROR
        "generated C failed to compile (${cc_result})\nstdout:\n${cc_stdout}\nstderr:\n${cc_stderr}")
endif()

execute_process(
    COMMAND "${binary}"
    RESULT_VARIABLE run_result
    OUTPUT_VARIABLE run_stdout
    ERROR_VARIABLE run_stderr
)

if(EXPECT_PANIC)
    if(run_result EQUAL 0)
        message(FATAL_ERROR
            "program was expected to panic but succeeded\nstdout:\n${run_stdout}")
    endif()
    string(FIND "${run_stderr}" "runtime error" panic_pos)
    if(panic_pos EQUAL -1)
        message(FATAL_ERROR
            "program failed without a runtime error message\nstderr:\n${run_stderr}")
    endif()
    return()
endif()

if(NOT run_result EQUAL 0)
    message(FATAL_ERROR
        "generated program failed (${run_result})\nstdout:\n${run_stdout}\nstderr:\n${run_stderr}")
endif()

string(FIND "${run_stdout}" "${EXPECT}" found)
if(found EQUAL -1)
    message(FATAL_ERROR
        "program output did not contain '${EXPECT}'\nactual output:\n${run_stdout}")
endif()

# Optional exact byte count, for outputs that embed NUL bytes which the
# substring check above cannot represent. Capture stdout to a file: CMake
# strings cannot hold NUL bytes, but file(SIZE) counts the raw bytes.
if(DEFINED EXPECT_LEN)
    set(output_file "${WORK}/stdout.bin")
    execute_process(
        COMMAND "${binary}"
        RESULT_VARIABLE len_run_result
        OUTPUT_FILE "${output_file}"
        ERROR_VARIABLE len_run_stderr
    )
    if(NOT len_run_result EQUAL 0)
        message(FATAL_ERROR
            "generated program failed while capturing byte count (${len_run_result})\nstderr:\n${len_run_stderr}")
    endif()
    file(SIZE "${output_file}" actual_len)
    if(NOT actual_len EQUAL EXPECT_LEN)
        message(FATAL_ERROR
            "program output length mismatch: expected ${EXPECT_LEN}, got ${actual_len}")
    endif()
endif()
