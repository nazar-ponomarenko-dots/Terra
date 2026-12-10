# Robustness tests: malformed input must be diagnosed, never crash.
#
# Required variables: TERRA, WORK
#
# The compiler exits with 1 for a rejected program. A signal (segfault, abort,
# sanitizer failure) shows up as a non-numeric result or a different code, and
# fails this test.

foreach(var TERRA WORK)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "robustness.cmake: missing required variable ${var}")
    endif()
endforeach()

file(MAKE_DIRECTORY "${WORK}")

# Each entry is `name|source`. Keep them small and independent: truncations,
# unbalanced delimiters, empty constructs, unterminated literals/comments and
# deeply nested expressions.
set(cases
    "unclosed_class|class {\n"
    "bad_fn_header|fn main( {\n"
    "missing_value|let x =\n"
    "unbalanced_braces|{{{{\n"
    "unterminated_comment|/* unterminated\n"
    "unterminated_string|\"unterminated\n"
    "empty_field|class A { x: }\n"
    "bad_array|fn main() { let a = [1, 2 }\n"
    "dangling_else|fn main() { else { } }\n"
    "missing_semicolon|fn main() { let x = 1 }\n"
    "nested_parens|fn main() { put((((((((((1)))))))))); }\n"
    "only_garbage|@@@ ## {} [] ()\n"
)

foreach(entry ${cases})
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 name)
    list(GET parts 1 src)
    set(path "${WORK}/${name}.t")
    file(WRITE "${path}" "${src}")
    execute_process(
        COMMAND "${TERRA}" --check --quiet "${path}"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
        TIMEOUT 20
    )
    if(NOT result MATCHES "^[0-9]+$")
        message(FATAL_ERROR
            "compiler crashed on '${name}' (${result})\nstderr:\n${err}")
    endif()
    if(result EQUAL 0)
        message(FATAL_ERROR
            "malformed input '${name}' was accepted\nstdout:\n${out}")
    endif()
    if(result EQUAL 134 OR result EQUAL 139)
        message(FATAL_ERROR
            "compiler crashed on '${name}' (${result})\nstderr:\n${err}")
    endif()
endforeach()
