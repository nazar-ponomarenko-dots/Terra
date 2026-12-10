#pragma once

#include <stdbool.h>
#include <stdio.h>
#include "engine/frontend/ast.h"

typedef struct {
    bool check_only; /* parse and type-check, do not generate C */
    bool to_stdout;  /* write generated C to stdout instead of a file */
    bool quiet;      /* suppress progress messages */
    bool compile;    /* compile generated C into an executable */
    const char *c_compiler; /* compiler executable path; defaults to `cc` */
    const char *target_triple; /* optional cross-compilation target */
    bool freestanding;
    bool safe;       /* runtime-checked arithmetic and indexing */
    bool verify;     /* static interval analysis diagnostics */
    bool strict_ownership; /* affine ownership checking */
    bool fix;        /* apply the first suggested source fix */
    bool json;       /* machine-readable diagnostics */
    bool deny_warnings; /* warnings fail the build */
    bool no_warnings;   /* silence warnings */
    bool why;           /* explain each diagnostic in full */
    const char *cflags; /* extra flags for the C compiler */
    const char *deny_lints; /* lints promoted to errors */
    const char *allow_lints; /* lints silenced */
} terra_build_options;

bool engine_build_file(FILE *input_file, const char *input_path,
                       const char *output_path,
                       const terra_build_options *options);
char* generate_c99_code_from_program(tess_program *program, const char *path,
                                     const terra_build_options *options);
void free_generated_code(char *code);
