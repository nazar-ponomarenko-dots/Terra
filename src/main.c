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
