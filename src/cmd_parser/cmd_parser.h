#pragma once

#include <stdbool.h>

typedef enum {
    ERROR,
    HELP,
    VERSION,
    EXPLAIN,
    BUILD_FILE
} cmd_action;

typedef struct {
    cmd_action action;
    char* path;
    char* output;
    char* c_compiler;
    char* target_triple;
    bool check_only;  /* -c/--check: parse + semantic analysis only     */
    bool to_stdout;   /* --stdout / -o -: write generated C to stdout    */
    bool compile;     /* --compile: compile generated C into an executable */
    bool freestanding;
    bool safe;        /* --safe: runtime-checked arithmetic and indexing */
    bool verify;      /* --verify: static interval analysis diagnostics  */
    bool strict_ownership; /* --strict-ownership: affine ownership check */
    bool fix;         /* --fix: apply the first suggested source fix     */
    char *explain;    /* --explain <code>: print the error explanation    */
    char *cflags;     /* --cflags <flags>: extra flags for the C compiler */
    char *deny_lints; /* --deny <lints>: promote these lints to errors   */
    char *allow_lints; /* --allow <lints>: silence these lints           */
    bool json;        /* --json: machine-readable diagnostics            */
    bool deny_warnings; /* --deny-warnings: warnings fail the build       */
    bool no_warnings;   /* --no-warnings: silence warnings                */
    bool why;           /* --why: explain each diagnostic in full        */
    bool quiet;       /* -q/--quiet: suppress progress messages          */
} cmd_data;

cmd_data parse_cmd(int argc, char* argv[]);
