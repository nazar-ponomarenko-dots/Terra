# CLI behaviour tests.
#
# Required variables: TERRA (compiler binary), SOURCE (a valid .t example)

foreach(var TERRA TERRA_VERSION SOURCE)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "cli.cmake: missing required variable ${var}")
    endif()
endforeach()

function(run_expect_ok)
    execute_process(COMMAND ${ARGN}
        RESULT_VARIABLE result
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "command failed (${result}): ${ARGN}\nstdout:\n${out}\nstderr:\n${err}")
    endif()
    set(LAST_OUT "${out}" PARENT_SCOPE)
endfunction()

# --version / -v
run_expect_ok("${TERRA}" -v)
string(REPLACE "." "[.]" TERRA_VERSION_REGEX "${TERRA_VERSION}")
if(NOT LAST_OUT MATCHES "${TERRA_VERSION_REGEX}")
    message(FATAL_ERROR "version output missing version number:\n${LAST_OUT}")
endif()
if(NOT LAST_OUT MATCHES ",--\\.")
    message(FATAL_ERROR "version output missing Tesseract ending:\n${LAST_OUT}")
endif()

run_expect_ok("${TERRA}" --version)
if(NOT LAST_OUT MATCHES "Tesseract dialect and compiler")
    message(FATAL_ERROR "version output missing description:\n${LAST_OUT}")
endif()

# --check succeeds on a valid program
execute_process(COMMAND "${TERRA}" --check "${SOURCE}"
    RESULT_VARIABLE check_result
    OUTPUT_VARIABLE check_out
    ERROR_VARIABLE check_err)
if(NOT check_result EQUAL 0)
    message(FATAL_ERROR "--check failed:\n${check_out}\n${check_err}")
endif()

# --stdout emits C on stdout
execute_process(COMMAND "${TERRA}" "${SOURCE}" --stdout --quiet
    RESULT_VARIABLE stdout_result
    OUTPUT_VARIABLE stdout_out
    ERROR_VARIABLE stdout_err)
if(NOT stdout_result EQUAL 0)
    message(FATAL_ERROR "--stdout failed:\n${stdout_out}\n${stdout_err}")
endif()
if(NOT stdout_out MATCHES "int main")
    message(FATAL_ERROR "--stdout did not emit generated C:\n${stdout_out}")
endif()

# Unknown options must fail
execute_process(COMMAND "${TERRA}" --definitely-not-an-option
    RESULT_VARIABLE bad_result)
if(bad_result EQUAL 0)
    message(FATAL_ERROR "unknown option was accepted")
endif()

# Missing option values must fail
execute_process(COMMAND "${TERRA}" "${SOURCE}" -o
    RESULT_VARIABLE missing_result)
if(missing_result EQUAL 0)
    message(FATAL_ERROR "missing -o value was accepted")
endif()

# --check cannot be combined with --stdout
execute_process(COMMAND "${TERRA}" --check "${SOURCE}" --stdout
    RESULT_VARIABLE conflict_result)
if(conflict_result EQUAL 0)
    message(FATAL_ERROR "--check + --stdout conflict was accepted")
endif()

# --- Additional coverage -----------------------------------------------------

get_filename_component(SOURCE_DIR "${SOURCE}" DIRECTORY)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/cli_work")
set(WORK "${CMAKE_CURRENT_BINARY_DIR}/cli_work")

# The accepted extensions (.t, .tes, .tt) all pass --check.
foreach(ext t tes tt tf)
    string(REPLACE "." "_" ext_var "${ext}")
    set(alt_source "${WORK}/ext_${ext_var}.${ext}")
    configure_file("${SOURCE}" "${alt_source}" COPYONLY)
    execute_process(COMMAND "${TERRA}" --check "${alt_source}"
        RESULT_VARIABLE ext_result
        OUTPUT_VARIABLE ext_out
        ERROR_VARIABLE ext_err)
    if(NOT ext_result EQUAL 0)
        message(FATAL_ERROR "extension .${ext} was rejected:\n${ext_out}\n${ext_err}")
    endif()
endforeach()

# An unknown extension must be rejected.
set(bad_source "${WORK}/bad.xxx")
configure_file("${SOURCE}" "${bad_source}" COPYONLY)
execute_process(COMMAND "${TERRA}" --check "${bad_source}"
    RESULT_VARIABLE bad_ext_result)
if(bad_ext_result EQUAL 0)
    message(FATAL_ERROR "extension .xxx was accepted")
endif()

# A missing file must be rejected.
execute_process(COMMAND "${TERRA}" --check "${WORK}/no_such_file.t"
    RESULT_VARIABLE missing_file_result)
if(missing_file_result EQUAL 0)
    message(FATAL_ERROR "missing file was accepted")
endif()

# --stdout without --quiet must still keep the C clean: progress messages
# belong on stderr, never interleaved with generated code.
execute_process(COMMAND "${TERRA}" "${SOURCE}" --stdout
    RESULT_VARIABLE noisy_result
    OUTPUT_VARIABLE noisy_out
    ERROR_VARIABLE noisy_err)
if(NOT noisy_result EQUAL 0)
    message(FATAL_ERROR "plain --stdout failed:\n${noisy_out}\n${noisy_err}")
endif()
string(FIND "${noisy_out}" "/* Terra Runtime Library */" runtime_prelude_pos)
if(NOT runtime_prelude_pos EQUAL 0)
    message(FATAL_ERROR "--stdout output starts with progress text, not C:\n${noisy_out}")
endif()
if(noisy_err STREQUAL "")
    message(FATAL_ERROR "--stdout progress messages missing on stderr")
endif()

# -o - writes the generated C to stdout.
execute_process(COMMAND "${TERRA}" "${SOURCE}" -o - --quiet
    RESULT_VARIABLE dash_result
    OUTPUT_VARIABLE dash_out
    ERROR_VARIABLE dash_err)
if(NOT dash_result EQUAL 0)
    message(FATAL_ERROR "-o - failed:\n${dash_out}\n${dash_err}")
endif()
if(NOT dash_out MATCHES "int main")
    message(FATAL_ERROR "-o - did not emit generated C:\n${dash_out}")
endif()

# --output=<path> writes the file.
set(out_file "${WORK}/out_opt.c")
execute_process(COMMAND "${TERRA}" "${SOURCE}" --output=${out_file} --quiet
    RESULT_VARIABLE outeq_result)
if(NOT outeq_result EQUAL 0)
    message(FATAL_ERROR "--output=<path> failed")
endif()
file(READ "${out_file}" out_content)
if(NOT out_content MATCHES "int main")
    message(FATAL_ERROR "--output=<path> produced wrong content")
endif()

# --build=<path> is an alternative spelling of the input file.
execute_process(COMMAND "${TERRA}" --build=${SOURCE} --stdout --quiet
    RESULT_VARIABLE buildeq_result
    OUTPUT_VARIABLE buildeq_out)
if(NOT buildeq_result EQUAL 0)
    message(FATAL_ERROR "--build=<path> failed")
endif()
if(NOT buildeq_out MATCHES "int main")
    message(FATAL_ERROR "--build=<path> did not emit generated C")
endif()

# The -- separator: options after it are treated as file names.
execute_process(COMMAND "${TERRA}" -- --quiet "${SOURCE}"
    RESULT_VARIABLE sep_result)
if(sep_result EQUAL 0)
    message(FATAL_ERROR "-- separator was ignored: --quiet treated as an option")
endif()

# A separated option value may itself start with `-` (e.g. a path named
# `-out.c`); the `--output=` form stays as the unambiguous alternative.
set(dash_file "${WORK}/-out.c")
execute_process(COMMAND "${TERRA}" "${SOURCE}" -o "${dash_file}" --quiet
    RESULT_VARIABLE dashval_result)
if(NOT dashval_result EQUAL 0)
    message(FATAL_ERROR "-o <path starting with '-'> failed")
endif()
file(READ "${dash_file}" dash_content)
if(NOT dash_content MATCHES "int main")
    message(FATAL_ERROR "-o <path starting with '-'> produced wrong content")
endif()

# --- Diagnostics coverage ---------------------------------------------------
# Suggestions, error codes, --verify, --fix, --explain and multi-error
# recovery.

set(DIAG_DIR "${WORK}/diag")
file(MAKE_DIRECTORY "${DIAG_DIR}")

# A misspelled name suggests the real one and carries an error code.
set(typo_source "${DIAG_DIR}/typo.t")
file(WRITE "${typo_source}" "fn main() { let count = 5; put(coun); }\n")
execute_process(COMMAND "${TERRA}" --check "${typo_source}"
    RESULT_VARIABLE typo_result
    OUTPUT_VARIABLE typo_out
    ERROR_VARIABLE typo_err)
if(typo_result EQUAL 0)
    message(FATAL_ERROR "misspelled name was accepted")
endif()
if(NOT typo_err MATCHES "E1001" OR NOT typo_err MATCHES "did you mean `count`")
    message(FATAL_ERROR "missing suggestion or code for a misspelled name:\n${typo_err}")
endif()
if(NOT typo_err MATCHES "= help: replace `coun` with `count`")
    message(FATAL_ERROR "missing concrete help line:\n${typo_err}")
endif()
if(NOT typo_err MATCHES "re-run with `--why`")
    message(FATAL_ERROR "missing pointer to --why:\n${typo_err}")
endif()

# --why repeats the message with the full explanation.
execute_process(COMMAND "${TERRA}" --check --why "${typo_source}"
    RESULT_VARIABLE why_result
    ERROR_VARIABLE why_err)
if(why_result EQUAL 0)
    message(FATAL_ERROR "--why accepted the broken program")
endif()
if(NOT why_err MATCHES "why this is an error" OR NOT why_err MATCHES "E1001")
    message(FATAL_ERROR "--why printed no explanation:\n${why_err}")
endif()

# --why must not leak human text into --json output.
execute_process(COMMAND "${TERRA}" --check --why --json --quiet "${typo_source}"
    RESULT_VARIABLE why_json_result
    ERROR_VARIABLE why_json_err)
if(why_json_result EQUAL 0)
    message(FATAL_ERROR "--why --json accepted the broken program")
endif()
if(why_json_err MATCHES "why this is an error")
    message(FATAL_ERROR "explanation leaked into --json:\n${why_json_err}")
endif()

# --why uses the specific facts of this error, not only the generic code text.
set(type_source "${DIAG_DIR}/type.t")
file(WRITE "${type_source}" "fn main() { let s = \"a\"; let n: int = s; }\n")
execute_process(COMMAND "${TERRA}" --check --why "${type_source}"
    RESULT_VARIABLE type_result
    ERROR_VARIABLE type_err)
if(type_result EQUAL 0)
    message(FATAL_ERROR "type mismatch was accepted")
endif()
if(NOT type_err MATCHES "Terra never converts between types silently")
    message(FATAL_ERROR "missing context-specific explanation:\n${type_err}")
endif()

# --fix rewrites the source with the suggested name.
set(fix_source "${DIAG_DIR}/fix.t")
file(WRITE "${fix_source}" "fn main() { let count = 5; put(coun); }\n")
execute_process(COMMAND "${TERRA}" --fix "${fix_source}" --quiet
    RESULT_VARIABLE fix_result)
if(NOT fix_result EQUAL 0)
    message(FATAL_ERROR "--fix failed (${fix_result})")
endif()
file(READ "${fix_source}" fixed_text)
if(NOT fixed_text MATCHES "put\\(count\\)")
    message(FATAL_ERROR "--fix did not rewrite the source:\n${fixed_text}")
endif()

# --verify proves a constant out-of-bounds index; without it the program is
# accepted (the runtime check would catch it).
set(verify_source "${DIAG_DIR}/verify.t")
file(WRITE "${verify_source}" "fn main() { let a = [1, 2, 3]; put(a[5]); }\n")
execute_process(COMMAND "${TERRA}" --check "${verify_source}"
    RESULT_VARIABLE noverify_result)
if(NOT noverify_result EQUAL 0)
    message(FATAL_ERROR "plain --check rejected a constant index")
endif()
execute_process(COMMAND "${TERRA}" --check --verify "${verify_source}"
    RESULT_VARIABLE verify_result
    OUTPUT_VARIABLE verify_out
    ERROR_VARIABLE verify_err)
if(verify_result EQUAL 0)
    message(FATAL_ERROR "--verify accepted a constant out-of-bounds index")
endif()
if(NOT verify_err MATCHES "E2001")
    message(FATAL_ERROR "--verify did not report E2001:\n${verify_err}")
endif()

# --verify also proves constant signed overflow; without it the program is
# accepted (the runtime would just wrap or misbehave).
set(verify_overflow "${DIAG_DIR}/verify_overflow.t")
file(WRITE "${verify_overflow}"
    "fn main() { let x = 9223372036854775807; put(x + 1); }\n")
execute_process(COMMAND "${TERRA}" --check "${verify_overflow}"
    RESULT_VARIABLE noverify_ovf_result)
if(NOT noverify_ovf_result EQUAL 0)
    message(FATAL_ERROR "plain --check rejected a constant overflow")
endif()
execute_process(COMMAND "${TERRA}" --check --verify "${verify_overflow}"
    RESULT_VARIABLE verify_ovf_result
    ERROR_VARIABLE verify_ovf_err)
if(verify_ovf_result EQUAL 0)
    message(FATAL_ERROR "--verify accepted a guaranteed overflow")
endif()
if(NOT verify_ovf_err MATCHES "E2004")
    message(FATAL_ERROR "--verify did not report E2004:\n${verify_ovf_err}")
endif()
run_expect_ok("${TERRA}" --explain E2004)

# Parse recovery reports more than one independent error.
set(recover_source "${DIAG_DIR}/recover.t")
file(WRITE "${recover_source}"
    "fn main() {\n    let x = ;\n    let y = 2;\n    put(y)\n}\n")
execute_process(COMMAND "${TERRA}" --check "${recover_source}"
    RESULT_VARIABLE recover_result
    OUTPUT_VARIABLE recover_out
    ERROR_VARIABLE recover_err)
if(recover_result EQUAL 0)
    message(FATAL_ERROR "broken program was accepted")
endif()
string(REGEX MATCHALL "error:" recover_errors "${recover_err}")
list(LENGTH recover_errors recover_count)
if(recover_count LESS 2)
    message(FATAL_ERROR "expected several recovered errors, got ${recover_count}:\n${recover_err}")
endif()

# --explain documents a known code and rejects an unknown one.
run_expect_ok("${TERRA}" --explain E1001)
if(NOT LAST_OUT MATCHES "E1001: undefined name")
    message(FATAL_ERROR "--explain E1001 printed no explanation:\n${LAST_OUT}")
endif()
execute_process(COMMAND "${TERRA}" --explain E9999
    RESULT_VARIABLE explain_result)
if(explain_result EQUAL 0)
    message(FATAL_ERROR "--explain accepted an unknown code")
endif()

# Record-field typos and argument counts get concrete help too.
set(field_source "${DIAG_DIR}/field.t")
file(WRITE "${field_source}" "struct P { x: int; }\nfn main() { let p = P { y: 1 }; }\n")
execute_process(COMMAND "${TERRA}" --check "${field_source}"
    RESULT_VARIABLE field_result
    ERROR_VARIABLE field_err)
if(field_result EQUAL 0)
    message(FATAL_ERROR "unknown record field was accepted")
endif()
if(NOT field_err MATCHES "did you mean `x`")
    message(FATAL_ERROR "record field typo got no suggestion:\n${field_err}")
endif()

set(arg_source "${DIAG_DIR}/args.t")
file(WRITE "${arg_source}" "fn add(a: int, b: int) -> int { return a + b; }\nfn main() { add(1); }\n")
execute_process(COMMAND "${TERRA}" --check "${arg_source}"
    RESULT_VARIABLE arg_result
    ERROR_VARIABLE arg_err)
if(arg_result EQUAL 0)
    message(FATAL_ERROR "wrong argument count was accepted")
endif()
if(NOT arg_err MATCHES "expects 2 arguments, got 1")
    message(FATAL_ERROR "argument count error lacks detail:\n${arg_err}")
endif()

# --json emits one machine-readable object per diagnostic on stderr.
execute_process(COMMAND "${TERRA}" --check --json --quiet "${typo_source}"
    RESULT_VARIABLE json_result
    OUTPUT_VARIABLE json_out
    ERROR_VARIABLE json_err)
if(json_result EQUAL 0)
    message(FATAL_ERROR "--json accepted the broken program")
endif()
if(NOT json_err MATCHES "\"path\"" OR NOT json_err MATCHES "\"message\"" OR
   NOT json_err MATCHES "E1001")
    message(FATAL_ERROR "--json did not emit a structured diagnostic:\n${json_err}")
endif()
if(NOT json_err MATCHES "\"fix\"" OR NOT json_err MATCHES "\"replacement\":\"count\"")
    message(FATAL_ERROR "--json did not include the machine-readable fix:\n${json_err}")
endif()

# Duplicate declarations point at the first one.
set(dup_source "${DIAG_DIR}/dup.t")
file(WRITE "${dup_source}" "fn main() {\n    let x = 1;\n    let x = 2;\n}\n")
execute_process(COMMAND "${TERRA}" --check --json --quiet "${dup_source}"
    RESULT_VARIABLE dup_result
    ERROR_VARIABLE dup_err)
if(dup_result EQUAL 0)
    message(FATAL_ERROR "duplicate declaration was accepted")
endif()
if(NOT dup_err MATCHES "\"related\"" OR NOT dup_err MATCHES "first declared here")
    message(FATAL_ERROR "--json did not include the related declaration:\n${dup_err}")
endif()

# @name.member imports the matching C header on first use.
set(lazy_source "${DIAG_DIR}/lazy.t")
file(WRITE "${lazy_source}" "fn main() { @stdio.printf(\"lazy\\n\"); }\n")
execute_process(COMMAND "${TERRA}" --check "${lazy_source}"
    RESULT_VARIABLE lazy_result
    ERROR_VARIABLE lazy_err)
if(NOT lazy_result EQUAL 0)
    message(FATAL_ERROR "lazy @stdio import failed:\n${lazy_err}")
endif()

# Per-lint severity: warnings stay non-fatal, --deny promotes one, --allow
# overrides --deny-warnings for one.
set(lint_source "${DIAG_DIR}/lint.t")
file(WRITE "${lint_source}" "fn helper() -> int {\n    let unused = 1;\n    return 2;\n}\nfn main() { put(helper()); }\n")
execute_process(COMMAND "${TERRA}" --check --quiet "${lint_source}"
    RESULT_VARIABLE lint_default)
if(NOT lint_default EQUAL 0)
    message(FATAL_ERROR "warnings should not fail by default")
endif()
execute_process(COMMAND "${TERRA}" --check --quiet --deny unused-variable "${lint_source}"
    RESULT_VARIABLE lint_deny)
if(lint_deny EQUAL 0)
    message(FATAL_ERROR "--deny unused-variable did not fail the build")
endif()
execute_process(COMMAND "${TERRA}" --check --quiet --deny-warnings --allow unused-variable "${lint_source}"
    RESULT_VARIABLE lint_allow)
if(NOT lint_allow EQUAL 0)
    message(FATAL_ERROR "--allow unused-variable did not override --deny-warnings")
endif()
execute_process(COMMAND "${TERRA}" --check --quiet --deny nope "${lint_source}"
    RESULT_VARIABLE lint_bad)
if(lint_bad EQUAL 0)
    message(FATAL_ERROR "an unknown lint name was accepted")
endif()

# --strict-ownership: affine checking of class values.
set(own_dir "${DIAG_DIR}/ownership")
file(MAKE_DIRECTORY "${own_dir}")

set(own_ok "${own_dir}/ok.t")
file(WRITE "${own_ok}"
    "class Node { val: int; }\nfn show(n: Node) { put(n.val); }\nfn main() {\n    let a = Node.new;\n    a.val = 3;\n    show(a);\n    let b = a;\n    put(b.val);\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet --strict-ownership "${own_ok}"
    RESULT_VARIABLE own_ok_result
    ERROR_VARIABLE own_ok_err)
if(NOT own_ok_result EQUAL 0)
    message(FATAL_ERROR "strict ownership rejected a valid program:\n${own_ok_err}")
endif()
execute_process(COMMAND "${TERRA}" --check --quiet "${own_ok}"
    RESULT_VARIABLE own_plain_result)
if(NOT own_plain_result EQUAL 0)
    message(FATAL_ERROR "plain --check rejected a valid program")
endif()

set(own_err "${own_dir}/use_after_move.t")
file(WRITE "${own_err}"
    "class Node { val: int; }\nfn main() {\n    let a = Node.new;\n    a.val = 1;\n    let b = a;\n    put(a.val);\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet "${own_err}"
    RESULT_VARIABLE own_no_result)
if(NOT own_no_result EQUAL 0)
    message(FATAL_ERROR "aliasing must stay accepted without the flag")
endif()
execute_process(COMMAND "${TERRA}" --check --quiet --strict-ownership "${own_err}"
    RESULT_VARIABLE own_err_result
    ERROR_VARIABLE own_err_out)
if(own_err_result EQUAL 0)
    message(FATAL_ERROR "strict ownership accepted a use after move")
endif()
if(NOT own_err_out MATCHES "use of moved value `a`")
    message(FATAL_ERROR "missing use-after-move diagnostic:\n${own_err_out}")
endif()

set(own_branch "${own_dir}/branch.t")
file(WRITE "${own_branch}"
    "class Node { val: int; }\nfn main() {\n    let a = Node.new;\n    if (a.val == 0) {\n        let b = a;\n        put(b.val);\n    }\n    put(a.val);\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet --strict-ownership "${own_branch}"
    RESULT_VARIABLE own_branch_result
    ERROR_VARIABLE own_branch_out)
if(own_branch_result EQUAL 0)
    message(FATAL_ERROR "strict ownership accepted a conditional move")
endif()
if(NOT own_branch_out MATCHES "may have been moved")
    message(FATAL_ERROR "missing maybe-moved diagnostic:\n${own_branch_out}")
endif()

# --strict-ownership: borrows may not escape their owner.
set(own_borrow "${own_dir}/borrow.t")
file(WRITE "${own_borrow}"
    "class Node { v: int; }\nclass Holder { p: *int; }\nfn main() {\n    let n = Node.new;\n    let q = &n.v;\n    let h = Holder.new;\n    h.p = q;\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet --strict-ownership "${own_borrow}"
    RESULT_VARIABLE own_borrow_result
    ERROR_VARIABLE own_borrow_out)
if(own_borrow_result EQUAL 0)
    message(FATAL_ERROR "strict ownership accepted an escaping borrow")
endif()
if(NOT own_borrow_out MATCHES "borrow of `n` escapes")
    message(FATAL_ERROR "missing borrow-escape diagnostic:\n${own_borrow_out}")
endif()

# --strict-ownership: a record holding a class reference is an owner.
set(own_record "${own_dir}/record_move.t")
file(WRITE "${own_record}"
    "class Node { v: int; }\nrecord Pair { n: Node; }\nfn main() {\n    let a = Node.new;\n    let p = Pair { n: a };\n    put(a.v);\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet "${own_record}"
    RESULT_VARIABLE own_record_plain)
if(NOT own_record_plain EQUAL 0)
    message(FATAL_ERROR "record ownership must stay accepted without the flag")
endif()
execute_process(COMMAND "${TERRA}" --check --quiet --strict-ownership "${own_record}"
    RESULT_VARIABLE own_record_result
    ERROR_VARIABLE own_record_out)
if(own_record_result EQUAL 0)
    message(FATAL_ERROR "strict ownership accepted use after moving into a record")
endif()
if(NOT own_record_out MATCHES "use of moved value `a`")
    message(FATAL_ERROR "missing record-move diagnostic:\n${own_record_out}")
endif()

# --strict-ownership: a move in a branch that returns does not poison the
# fall-through path.
set(own_return_ok "${own_dir}/return_branch.t")
file(WRITE "${own_return_ok}"
    "class Node { val: int; }\nfn check(a: Node) {\n    if (a.val == 0) {\n        let b = a;\n        put(b.val);\n        return;\n    }\n    put(a.val);\n}\nfn main() {\n    let n = Node.new;\n    check(n);\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet --strict-ownership "${own_return_ok}"
    RESULT_VARIABLE own_return_result
    ERROR_VARIABLE own_return_out)
if(NOT own_return_result EQUAL 0)
    message(FATAL_ERROR "a return-terminated branch was merged as maybe-moved:\n${own_return_out}")
endif()

# --strict-ownership: a borrow nested in a record value being stored escapes.
set(own_nested "${own_dir}/nested.t")
file(WRITE "${own_nested}"
    "class Node { v: int; }\nrecord Wrap { p: *int; }\nclass Holder { w: Wrap; }\nfn main() {\n    let n = Node.new;\n    let h = Holder.new;\n    h.w = Wrap { p: &n.v };\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet --strict-ownership "${own_nested}"
    RESULT_VARIABLE own_nested_result
    ERROR_VARIABLE own_nested_out)
if(own_nested_result EQUAL 0)
    message(FATAL_ERROR "strict ownership accepted a nested escaping borrow")
endif()
if(NOT own_nested_out MATCHES "borrow of `n` escapes")
    message(FATAL_ERROR "missing nested borrow diagnostic:\n${own_nested_out}")
endif()

# parallel for: accepted in the full dialect, an unchecked boundary in --safe.
set(parallel_src "${DIAG_DIR}/parallel.t")
file(WRITE "${parallel_src}"
    "fn main() {\n    parallel for i in 0..3 { put(i); }\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet "${parallel_src}"
    RESULT_VARIABLE parallel_result)
if(NOT parallel_result EQUAL 0)
    message(FATAL_ERROR "parallel for was rejected without --safe")
endif()
execute_process(COMMAND "${TERRA}" --check --quiet --safe "${parallel_src}"
    RESULT_VARIABLE parallel_safe_result
    ERROR_VARIABLE parallel_safe_err)
if(parallel_safe_result EQUAL 0)
    message(FATAL_ERROR "--safe accepted a parallel loop outside unsafe")
endif()
if(NOT parallel_safe_err MATCHES "parallel loops are unchecked")
    message(FATAL_ERROR "missing parallel safety diagnostic:\n${parallel_safe_err}")
endif()
set(parallel_unsafe "${DIAG_DIR}/parallel_unsafe.t")
file(WRITE "${parallel_unsafe}"
    "fn main() {\n    unsafe {\n        parallel for i in 0..3 { put(i); }\n    }\n}\n")
execute_process(COMMAND "${TERRA}" --check --quiet --safe "${parallel_unsafe}"
    RESULT_VARIABLE parallel_unsafe_result
    ERROR_VARIABLE parallel_unsafe_err)
if(NOT parallel_unsafe_result EQUAL 0)
    message(FATAL_ERROR "--safe rejected parallel inside unsafe:\n${parallel_unsafe_err}")
endif()
