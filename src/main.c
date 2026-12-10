#include <stdio.h>
#include <string.h>

#include "constants.h"
#include "cmd_parser/cmd_parser.h"
#include "file_check/file_check.h"
#include "engine/engine.h"
#include "core_diagnostics.h"

static bool print_explanation(const char *code) {
    const char *text = core_diagnostic_explanation(code);
    if (text == NULL) {
        printf("unknown error code `%s`\n", code);
        return false;
    }
    puts(text);
    return true;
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
                .strict_ownership = cmd_result.strict_ownership,
                .fix = cmd_result.fix,
                .json = cmd_result.json,
                .deny_warnings = cmd_result.deny_warnings,
                .no_warnings = cmd_result.no_warnings,
                .why = cmd_result.why,
                .cflags = cmd_result.cflags,
                .deny_lints = cmd_result.deny_lints,
                .allow_lints = cmd_result.allow_lints,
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
