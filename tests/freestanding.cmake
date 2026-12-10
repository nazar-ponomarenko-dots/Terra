# Freestanding object check.
#
# Required variables: TERRA, COMPILER, NM, WORK
#
# A freestanding object must not depend on the hosted C runtime. This builds a
# tiny runtime-free program to an object and inspects its undefined symbols:
# any external symbol (printf, malloc, memcpy, ...) fails the test.

foreach(var TERRA COMPILER NM WORK)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "freestanding.cmake: missing required variable ${var}")
    endif()
endforeach()

file(MAKE_DIRECTORY "${WORK}")
set(source "${WORK}/freestanding.t")
set(object "${WORK}/freestanding.o")

file(WRITE "${source}"
    "fn add(a: int, b: int) -> int {\n    return a + b;\n}\n")

execute_process(
    COMMAND "${TERRA}" --compile --freestanding --cc "${COMPILER}"
            "${source}" -o "${object}" --quiet
    RESULT_VARIABLE terra_result
    OUTPUT_VARIABLE terra_out
    ERROR_VARIABLE terra_err
)
if(NOT terra_result EQUAL 0)
    message(FATAL_ERROR
        "freestanding compile failed (${terra_result})\n${terra_out}\n${terra_err}")
endif()
if(NOT EXISTS "${object}")
    message(FATAL_ERROR "freestanding compile produced no object")
endif()

execute_process(
    COMMAND "${NM}" -u "${object}"
    RESULT_VARIABLE nm_result
    OUTPUT_VARIABLE nm_out
    ERROR_VARIABLE nm_err
)
if(NOT nm_result EQUAL 0)
    message(FATAL_ERROR "nm failed (${nm_result}): ${nm_err}")
endif()
string(STRIP "${nm_out}" nm_out)
if(NOT nm_out STREQUAL "")
    message(FATAL_ERROR
        "freestanding object has unexpected external symbols:\n${nm_out}")
endif()
