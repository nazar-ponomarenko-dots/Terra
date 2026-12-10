cmake_minimum_required(VERSION 3.16)
project(terra VERSION 0.1.0 LANGUAGES C)

# Used by the `parallel for` example; the language construct works without it
# (the pragma is skipped), the example is only run when the compiler can link
# the OpenMP runtime.
find_package(OpenMP QUIET)

# Set C standard
set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Compiler warnings. These are portable across GCC and Clang.
if(NOT MSVC)
    add_compile_options(-Wall -Wextra -Wpedantic -Werror
                        -Werror=implicit-function-declaration)
endif()

# Aggressive optimization is opt-in for local release builds and is guarded so
# it does not break macOS/Windows or cross-compilation.
option(TERRA_NATIVE_OPT
       "Use -march=native and link-time optimization (host-specific, opt-in)"
       OFF)
option(TERRA_SANITIZE
       "Build the compiler and tests with AddressSanitizer and UBSan"
       OFF)
option(TERRA_SANITIZE_THREAD "Build the compiler and tests with ThreadSanitizer" OFF)
option(TERRA_SANITIZE_MEMORY "Build the compiler and tests with MemorySanitizer" OFF)
set(TERRA_SANITIZER_SET "")
if(TERRA_SANITIZE)
    set(TERRA_SANITIZER_SET "address,undefined")
elseif(TERRA_SANITIZE_THREAD)
    set(TERRA_SANITIZER_SET "thread")
elseif(TERRA_SANITIZE_MEMORY)
    set(TERRA_SANITIZER_SET "memory")
endif()
if(NOT TERRA_SANITIZER_SET STREQUAL "" AND NOT MSVC)
    add_compile_options(-fsanitize=${TERRA_SANITIZER_SET}
                        -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${TERRA_SANITIZER_SET})
endif()

# Extra warnings beyond -Wall -Wextra -Wpedantic. Kept opt-in so the default
# build stays fast and portable; CI enables it.
option(TERRA_STRICT_WARNINGS
       "Enable an additional, curated set of compiler warnings"
       OFF)
if(TERRA_STRICT_WARNINGS AND NOT MSVC)
    add_compile_options(-Wshadow -Wformat=2 -Wstrict-prototypes
                        -Wmissing-prototypes -Wmissing-declarations
                        -Wcast-align -Wpointer-arith -Wvla
                        -Wdouble-promotion -Wimplicit-fallthrough)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang")
        add_compile_options(-Wnull-dereference)
    endif()
endif()
if(TERRA_NATIVE_OPT AND NOT MSVC AND NOT APPLE)
    add_compile_options(-O3 -march=native -flto -funroll-loops
                        -fomit-frame-pointer -DNDEBUG)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--gc-sections -flto")
elseif(NOT MSVC)
    add_compile_options(-O2 -DNDEBUG)
    # Stripping is a release-packaging choice, not a default: keep symbols
    # available for debugging otherwise.
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        string(APPEND CMAKE_EXE_LINKER_FLAGS " -s")
    endif()
endif()

# Output directory for binaries
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin")

# Collect all source files recursively, excluding the separate core library
# (it is built by add_subdirectory(src/core) and linked as a target).
file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS "src/*.c")
list(FILTER SOURCES EXCLUDE REGEX "/src/core/")
message("Detected sources: ${SOURCES}")

# Add executable target
add_executable(${PROJECT_NAME} ${SOURCES})
target_compile_definitions(${PROJECT_NAME} PRIVATE
    TERRA_VERSION="${PROJECT_VERSION}"
)
# Common core (lives under src/core)
add_subdirectory(src/core)
include_directories("src" "src/core/include")

# Link math library
target_link_libraries(${PROJECT_NAME} core m)

# Add codegen dependencies
target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/src/engine/compiler")

# Tests for the shared core
include(CTest)
if(BUILD_TESTING)
    add_executable(core_common_tests tests/core_common_test.c)
    target_link_libraries(core_common_tests core m)
    add_test(NAME core_common COMMAND core_common_tests)

    add_executable(sema_tests
        tests/sema_test.c
        src/engine/frontend/lexer.c
        src/engine/frontend/ast.c
        src/engine/frontend/parser.c
        src/engine/frontend/c_header.c
        src/engine/sema/sema.c
    )
    target_link_libraries(sema_tests core m)
    add_test(NAME sema COMMAND sema_tests)

    add_executable(frontend_tests
        tests/frontend_test.c
        src/engine/frontend/lexer.c
        src/engine/frontend/ast.c
        src/engine/frontend/parser.c
    )
    target_link_libraries(frontend_tests core m)
    add_test(NAME frontend COMMAND frontend_tests)

    add_executable(ownership_tests
        tests/ownership_test.c
        src/engine/sema/ownership.c
        src/engine/frontend/lexer.c
        src/engine/frontend/ast.c
        src/engine/frontend/parser.c
    )
    target_link_libraries(ownership_tests core m)
    add_test(NAME ownership COMMAND ownership_tests)

    add_executable(codegen_tests
        tests/codegen_test.c
        src/engine/frontend/lexer.c
        src/engine/frontend/ast.c
        src/engine/frontend/parser.c
        src/engine/frontend/c_header.c
        src/engine/sema/sema.c
        src/engine/compiler/c99_codegen.c
    )
    target_link_libraries(codegen_tests core m)
    add_test(NAME codegen COMMAND codegen_tests)

    # End-to-end: compile a Tesseract example, build the generated C, run it.
    # The list covers the plain (.t) examples plus the .tes extension form.
    foreach(example types/class basics/hello_world basics/even_odd
                    apps/matrix_mult types/linked_classes basics/math_demo
                    basics/test_example.tes interop/system_features
                    types/record_abi types/multidim_array types/string_nul
                    stdlib/string_methods stdlib/math_builtins stdlib/bitops
                    safety/edge_regressions interop/auto_import
                    basics/syntax_tour apps/nn_xor memory/arc memory/arc_cycles
                    memory/arc_records memory/arc_stack safety/compound_once
                    safety/recursion memory/arc_containers
                    memory/arc_autocollect future/future_tour.tf
                    future/future_values.tf future/future_control.tf
                    future/future_functions.tf future/future_objects.tf
                    future/future_memory.tf concurrency/parallel_for
                    concurrency/atomic_counter
                    concurrency/parallel_reduction
                    concurrency/shared_object
                    concurrency/parallel_sections
                    concurrency/spawn_join concurrency/channel
                    concurrency/stw_collect concurrency/async_await)
        unset(example_expect_len)
        set(example_cflags "")
        if(example STREQUAL "concurrency/parallel_for")
            if(NOT OpenMP_C_FOUND)
                continue()
            endif()
            set(example_cflags "${OpenMP_C_FLAGS}")
        elseif(example STREQUAL "concurrency/atomic_counter" AND OpenMP_C_FOUND)
            set(example_cflags "${OpenMP_C_FLAGS}")
        elseif(example STREQUAL "concurrency/parallel_reduction" AND OpenMP_C_FOUND)
            set(example_cflags "${OpenMP_C_FLAGS}")
        elseif(example STREQUAL "concurrency/shared_object" AND OpenMP_C_FOUND)
            set(example_cflags "${OpenMP_C_FLAGS}")
        elseif(example STREQUAL "concurrency/parallel_sections" AND OpenMP_C_FOUND)
            set(example_cflags "${OpenMP_C_FLAGS}")
        elseif(example STREQUAL "concurrency/spawn_join" OR
               example STREQUAL "concurrency/channel" OR
               example STREQUAL "concurrency/stw_collect" OR
               example STREQUAL "concurrency/async_await")
            set(example_cflags "-pthread")
        endif()
        if(example STREQUAL "types/class")
            set(example_expect "world")
        elseif(example STREQUAL "basics/hello_world")
            set(example_expect "Hello, Tesseract!")
        elseif(example STREQUAL "basics/even_odd")
            set(example_expect "Even")
        elseif(example STREQUAL "types/linked_classes")
            set(example_expect "Doubled:")
        elseif(example STREQUAL "basics/math_demo")
            set(example_expect "sqrt(9)")
        elseif(example STREQUAL "basics/test_example.tes")
            set(example_expect "10")
        elseif(example STREQUAL "interop/system_features")
            set(example_expect "3")
        elseif(example STREQUAL "types/record_abi")
            set(example_expect "62")
        elseif(example STREQUAL "types/multidim_array")
            set(example_expect "9")
        elseif(example STREQUAL "types/string_nul")
            set(example_expect "after")
            set(example_expect_len 14)
        elseif(example STREQUAL "stdlib/string_methods")
            set(example_expect "HeLLo, Tesseract!")
        elseif(example STREQUAL "stdlib/math_builtins")
            set(example_expect "1024")
        elseif(example STREQUAL "stdlib/bitops")
            set(example_expect "1024")
        elseif(example STREQUAL "safety/edge_regressions")
            set(example_expect "70")
        elseif(example STREQUAL "interop/auto_import")
            set(example_expect "puts imported from stdio.h")
        elseif(example STREQUAL "basics/syntax_tour")
            set(example_expect "tour done")
        elseif(example STREQUAL "apps/nn_xor")
            set(example_expect "predictions:")
        elseif(example STREQUAL "memory/arc")
            set(example_expect "arc ok")
        elseif(example STREQUAL "memory/arc_cycles")
            set(example_expect "cycles ok")
        elseif(example STREQUAL "memory/arc_records")
            set(example_expect "record rc ok")
        elseif(example STREQUAL "memory/arc_stack")
            set(example_expect "stack ok")
        elseif(example STREQUAL "safety/compound_once")
            set(example_expect "151")
        elseif(example STREQUAL "safety/recursion")
            set(example_expect "3628800")
        elseif(example STREQUAL "memory/arc_containers")
            set(example_expect "containers ok")
        elseif(example STREQUAL "memory/arc_autocollect")
            set(example_expect "auto collect ok")
        elseif(example STREQUAL "future/future_tour.tf")
            set(example_expect "3")
        elseif(example STREQUAL "future/future_values.tf")
            set(example_expect "Terra!")
        elseif(example STREQUAL "future/future_control.tf")
            set(example_expect "control ok")
        elseif(example STREQUAL "future/future_functions.tf")
            set(example_expect "120")
        elseif(example STREQUAL "future/future_objects.tf")
            set(example_expect "4")
        elseif(example STREQUAL "future/future_memory.tf")
            set(example_expect "weak ok")
        elseif(example STREQUAL "concurrency/parallel_for")
            set(example_expect "148")
        elseif(example STREQUAL "concurrency/atomic_counter")
            set(example_expect "1000")
        elseif(example STREQUAL "concurrency/parallel_reduction")
            set(example_expect "499500")
        elseif(example STREQUAL "concurrency/shared_object")
            set(example_expect "1")
        elseif(example STREQUAL "concurrency/parallel_sections")
            set(example_expect "60")
        elseif(example STREQUAL "concurrency/spawn_join")
            set(example_expect "1000")
        elseif(example STREQUAL "concurrency/channel")
            set(example_expect "4950")
        elseif(example STREQUAL "concurrency/stw_collect")
            set(example_expect "200000")
        elseif(example STREQUAL "concurrency/async_await")
            set(example_expect "4995")
        else()
            set(example_expect "Product")
        endif()
        set(example_source "${CMAKE_SOURCE_DIR}/examples/${example}")
        if(NOT example MATCHES "\\.(tes|tf)$")
            string(APPEND example_source ".t")
        endif()
        string(REPLACE "." "_" test_name "${example}")
        string(REPLACE "/" "_" test_name "${test_name}")
        add_test(
            NAME e2e_${test_name}
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DSOURCE=${example_source}
                -DEXPECT=${example_expect}
                $<$<BOOL:${example_expect_len}>:-DEXPECT_LEN=${example_expect_len}>
                "-DCFLAGS=${example_cflags}"
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_${test_name}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
        )
        # The same program must build and behave identically with --safe.
        add_test(
            NAME e2e_${test_name}_safe
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DSOURCE=${example_source}
                -DEXPECT=${example_expect}
                $<$<BOOL:${example_expect_len}>:-DEXPECT_LEN=${example_expect_len}>
                -DSAFE_MODE=1
                "-DCFLAGS=${example_cflags}"
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_${test_name}_safe
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
        )
        # The static analysis must stay clean on every example.
        add_test(
            NAME e2e_${test_name}_verify
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DSOURCE=${example_source}
                -DEXPECT=${example_expect}
                $<$<BOOL:${example_expect_len}>:-DEXPECT_LEN=${example_expect_len}>
                -DVERIFY_MODE=1
                "-DCFLAGS=${example_cflags}"
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_${test_name}_verify
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
        )
        # The affine ownership checker must accept the programs that do not
        # deliberately alias. The ARC examples are excluded: they share and
        # cycle objects on purpose.
        if(NOT example MATCHES "^memory/arc")
            add_test(
                NAME e2e_${test_name}_ownership
                COMMAND ${CMAKE_COMMAND}
                    -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                    -DCOMPILER=${CMAKE_C_COMPILER}
                    -DSOURCE=${example_source}
                    -DEXPECT=${example_expect}
                    $<$<BOOL:${example_expect_len}>:-DEXPECT_LEN=${example_expect_len}>
                    -DSTRICT_OWNERSHIP=1
                    "-DCFLAGS=${example_cflags}"
                    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_${test_name}_ownership
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
            )
        endif()
        # A couple of allocation-heavy examples also run under ASan/LSan, so a
        # leak in the generated runtime fails the suite instead of hiding.
        if(NOT MSVC AND NOT APPLE AND
           (example STREQUAL "types/class" OR
            example STREQUAL "stdlib/string_methods" OR
            example STREQUAL "memory/arc" OR
            example STREQUAL "memory/arc_cycles" OR
            example STREQUAL "memory/arc_containers"))
            add_test(
                NAME e2e_${test_name}_leakcheck
                COMMAND ${CMAKE_COMMAND}
                    -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                    -DCOMPILER=${CMAKE_C_COMPILER}
                    -DSOURCE=${example_source}
                    -DEXPECT=${example_expect}
                    "-DCFLAGS=-fsanitize=address,undefined,leak -fno-sanitize-recover=all -g"
                    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_${test_name}_leakcheck
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
            )
        endif()
        # Every variant of an example is an integration test.
        foreach(variant "" _safe _verify _ownership _leakcheck)
            if(TEST e2e_${test_name}${variant})
                set_tests_properties(e2e_${test_name}${variant}
                                     PROPERTIES LABELS integration)
            endif()
        endforeach()
    endforeach()

    # Tutorial lessons: numbered programs under examples/tutorial. Each one
    # ends with `tutorial NN passed`, so the check also verifies the number.
    foreach(lesson 01_values 02_control_flow 03_functions 04_data
                    05_arrays 06_pointers 07_c_interop 08_safety)
        string(SUBSTRING "${lesson}" 0 2 lesson_number)
        add_test(
            NAME tutorial_${lesson}
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DSOURCE=${CMAKE_SOURCE_DIR}/examples/tutorial/${lesson}.t
                "-DEXPECT=tutorial ${lesson_number} passed"
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/tutorial_${lesson}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
        )
        # Every lesson must also hold up under the runtime checks.
        add_test(
            NAME tutorial_${lesson}_safe
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DSOURCE=${CMAKE_SOURCE_DIR}/examples/tutorial/${lesson}.t
                "-DEXPECT=tutorial ${lesson_number} passed"
                -DSAFE_MODE=1
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/tutorial_${lesson}_safe
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
        )
    endforeach()

    add_test(NAME cli
        COMMAND ${CMAKE_COMMAND}
            -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
            -DTERRA_VERSION=${PROJECT_VERSION}
            -DSOURCE=${CMAKE_SOURCE_DIR}/examples/types/class.t
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli.cmake
    )

    # ThreadSanitizer checks the spawn/join and channel runtimes.
    if(NOT MSVC AND NOT APPLE AND CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        foreach(tsan_example spawn_join channel stw_collect async_await)
            if(tsan_example STREQUAL "spawn_join")
                set(tsan_expect 1000)
            elseif(tsan_example STREQUAL "channel")
                set(tsan_expect 4950)
            elseif(tsan_example STREQUAL "async_await")
                set(tsan_expect 4995)
            else()
                set(tsan_expect 200000)
            endif()
            add_test(NAME e2e_concurrency_${tsan_example}_tsan
                COMMAND ${CMAKE_COMMAND}
                    -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                    -DCOMPILER=${CMAKE_C_COMPILER}
                    -DSOURCE=${CMAKE_SOURCE_DIR}/examples/concurrency/${tsan_example}.t
                    -DEXPECT=${tsan_expect}
                    "-DCFLAGS=-fsanitize=thread -pthread"
                    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_concurrency_${tsan_example}_tsan
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
            )
            set_tests_properties(e2e_concurrency_${tsan_example}_tsan PROPERTIES
                ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1"
                LABELS integration)
        endforeach()
    endif()

    # ThreadSanitizer checks the reference-counting runtime under threads.
    if(NOT MSVC AND NOT APPLE AND OpenMP_C_FOUND AND
       CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        add_test(NAME e2e_concurrency_shared_object_tsan
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DSOURCE=${CMAKE_SOURCE_DIR}/examples/concurrency/shared_object.t
                -DEXPECT=1
                "-DCFLAGS=-fsanitize=thread ${OpenMP_C_FLAGS}"
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_concurrency_shared_object_tsan
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
        )
        set_tests_properties(e2e_concurrency_shared_object_tsan PROPERTIES
            ENVIRONMENT "TSAN_OPTIONS=ignore_noninstrumented_modules=1:halt_on_error=1"
            LABELS integration)
    endif()

    # Malformed input must be diagnosed, never crash the compiler.
    add_test(NAME robustness
        COMMAND ${CMAKE_COMMAND}
            -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/robustness
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/robustness.cmake
    )

    # Labels let CI and developers run just one family: `ctest -L unit`.
    set_tests_properties(core_common sema frontend codegen ownership
                         PROPERTIES LABELS unit)
    set_tests_properties(cli robustness PROPERTIES LABELS integration)

    # Freestanding objects must not pull in the hosted C runtime.
    find_program(TERRA_NM nm)
    if(UNIX AND TERRA_NM)
        add_test(NAME freestanding_symbols
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DNM=${TERRA_NM}
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/freestanding_symbols
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/freestanding.cmake
        )
        set_tests_properties(freestanding_symbols PROPERTIES LABELS integration)
    endif()

    # --safe mode: out-of-range indexing must panic at run time.
    add_test(NAME e2e_safe_panic
        COMMAND ${CMAKE_COMMAND}
            -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
            -DCOMPILER=${CMAKE_C_COMPILER}
            -DSOURCE=${CMAKE_SOURCE_DIR}/examples/safety/safe_panic.t
            -DSAFE_MODE=1
            -DEXPECT_PANIC=1
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_safe_panic
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
    )

    # --safe must catch every sequence access: strings, literals, struct
    # fields, slice fields, slice creation, and overflowing negation.
    foreach(panic safe_string_panic safe_literal_panic safe_slice_panic
                  safe_field_panic safe_slice_field_panic safe_neg_panic)
        add_test(NAME e2e_${panic}
            COMMAND ${CMAKE_COMMAND}
                -DTERRA=$<TARGET_FILE:${PROJECT_NAME}>
                -DCOMPILER=${CMAKE_C_COMPILER}
                -DSOURCE=${CMAKE_SOURCE_DIR}/examples/safety/${panic}.t
                -DSAFE_MODE=1
                -DEXPECT_PANIC=1
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/e2e_${panic}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.cmake
        )
    endforeach()
endif()

# Install target
install(TARGETS ${PROJECT_NAME} DESTINATION bin)
