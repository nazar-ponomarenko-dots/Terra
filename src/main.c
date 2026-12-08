#include <stdio.h>
#include <string.h>

#include "constants.h"
#include "cmd_parser/cmd_parser.h"
#include "file_check/file_check.h"
#include "engine/engine.h"

static bool print_explanation(const char *code) {
    static const struct {
        const char *code;
        const char *text;
    } table[] = {
        {"E0001", "E0001: lexical error\n\n"
                  "The source text could not be split into tokens: an "
                  "unterminated string or comment, an unknown escape, or a "
                  "malformed numeric literal. Fix the text at the caret."},
        {"E0002", "E0002: syntax error\n\n"
                  "The parser expected a different token. Check the construct "
                  "around the caret: a name, type, operator or closing "
                  "delimiter is usually missing."},
        {"E0003", "E0003: resource limit\n\n"
                  "The input is too large or too deeply nested, or memory ran "
                  "out. Split the program or reduce the nesting."},
        {"E1100", "E1100: type error\n\n"
                  "The value's type does not match what the operation needs. "
                  "Convert explicitly with `int(...)`, `float(...)` or "
                  "`str(...)`, or use a boolean comparison."},
        {"E1200", "E1200: unchecked operation\n\n"
                  "Raw pointers, native C calls and asm are unchecked. Put "
                  "them inside `unsafe { ... }`, or write `unsafe;` as the "
                  "first statement of the file."},
        {"E1300", "E1300: declaration error\n\n"
                  "A name is declared twice, a constant is reassigned, or a "
                  "declaration is not allowed here. Rename, remove, or move it."},
        {"E1400", "E1400: call error\n\n"
                  "A call has the wrong number of arguments or calls something "
                  "that is not callable. Check the declaration of the callee."},
        {"E1500", "E1500: sequence error\n\n"
                  "An array, slice or string operation is invalid: the indexed "
                  "value is not a sequence, the index is not an integer, or the "
                  "bounds are wrong."},
        {"E1600", "E1600: module or import error\n\n"
                  "A module alias is unknown, a file import is unsupported, or "
                  "a C header could not be used. Import a native module or a "
                  "system C header."},
        {"E1700", "E1700: control-flow error\n\n"
                  "`break`, `continue` or `return` appears outside the "
                  "construct that allows it."},
        {"E1001", "E1001: undefined name\n\n"
                  "A name is used before it is declared. Check the spelling, "
                  "declare it first (`name = value;` or `let name = value;`), "
                  "or import the module that provides it. `terra --fix <file>` "
                  "applies the suggested replacement when the name is a "
                  "misspelling."},
        {"E1002", "E1002: undefined function\n\n"
                  "The called function is not declared. Define it with `fn`, "
                  "import a C header that declares it, or check the spelling. "
                  "`terra --fix <file>` applies the suggested name."},
        {"E1003", "E1003: unknown class member\n\n"
                  "The field or method does not exist on this class. Check the "
                  "class declaration or the spelling of the member."},
        {"E1004", "E1004: unknown string method\n\n"
                  "String methods are built in. See the list in the README or "
                  "`examples/string_methods.t` for the supported names."},
        {"E1005", "E1005: unknown type\n\n"
                  "The type name is not a primitive, a declared class, or a "
                  "record. Declare the type first or fix the spelling."},
        {"E1006", "E1006: unknown C module member\n\n"
                  "The C module does not expose this function. Either the "
                  "header was not imported, the header does not declare it, "
                  "or it is macro-generated (declare it with `extern fn`)."},
        {"E2001", "E2001: index is always out of bounds\n\n"
                  "The static analysis proved that every possible index is "
                  "outside the sequence. This is reported by `--verify` and is "
                  "always a bug."},
        {"E2002", "E2002: division by zero\n\n"
                  "The divisor is provably zero on every path. Check the "
                  "expression before dividing."},
        {"E2003", "E2003: shift count out of range\n\n"
                  "Shifting by a negative amount or by the width of the type "
                  "or more is undefined behaviour in C."},
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (strcmp(table[i].code, code) == 0) {
            puts(table[i].text);
            return true;
        }
    }
    printf("unknown error code `%s`\n", code);
    return false;
}

int main(int argc, char *argv[]) {
    cmd_data cmd_result = parse_cmd(argc, argv);

    switch (cmd_result.action) {
        case ERROR: {
            ERRLN(TERRA_ARGS_ERROR);
            return 1;
        }
        case HELP: {
            MSG(HELP_TEXT);
            break;
        }
        case VERSION: {
            MSG(VERSION_TEXT);
            MSG(TESSERACT_ANIMATION_END);
            break;
        }
        case EXPLAIN: {
            return print_explanation(cmd_result.explain) ? 0 : 1;
        }
        case BUILD_FILE: {
            if (cmd_result.path == NULL) {
                ERRLN(ERR_BUILD_FILE_NOT_SPECIFIED);
                return 1;
            }

            FILE *input_file = file_open(cmd_result.path);
            if (!input_file) {
                ERRLN(TERRA_ACCESS_ERROR);
                return 1;
            }

            terra_build_options options = {
                .check_only = cmd_result.check_only,
                .to_stdout = cmd_result.to_stdout,
                .quiet = cmd_result.quiet,
                .compile = cmd_result.compile,
                .c_compiler = cmd_result.c_compiler,
                .target_triple = cmd_result.target_triple,
                .freestanding = cmd_result.freestanding,
                .safe = cmd_result.safe,
                .verify = cmd_result.verify,
                .fix = cmd_result.fix,
                .json = cmd_result.json,
                .deny_warnings = cmd_result.deny_warnings,
                .no_warnings = cmd_result.no_warnings,
            };
            bool build_success = engine_build_file(input_file, cmd_result.path,
                                                   cmd_result.output, &options);
            fclose(input_file);

            if (!build_success) {
                /* In --json mode stderr carries only machine-readable
                 * diagnostics, so the human summary is suppressed. */
                if (!cmd_result.json) ERRLN(TERRA_BUILD_ERROR);
                return 1;
            }

            break;
        }
    }

    return 0;
}
