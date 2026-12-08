#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Function prototype discovered in an imported C header. Types are stored as
 * Tesseract type-name strings so a future typed-extern layer can reuse them
 * without touching the code generator; today the included header remains the
 * authoritative C prototype and only the function names are consumed. */
typedef struct {
    char *name;
    char *ret_type;     /* Tesseract type name; NULL means void */
    char **param_types; /* one Tesseract type name per parameter */
    size_t param_count;
    bool variadic;
} tess_c_header_fn;

/* Accumulates prototypes across every scanned header (nested includes
 * included) and remembers already-scanned files so `import` statements and
 * shared sub-headers are parsed only once per compilation. */
typedef struct {
    tess_c_header_fn *fns;
    size_t fn_count;
    size_t fn_cap;
    char **files;
    size_t file_count;
    size_t file_cap;
    size_t total_bytes; /* scan budget guard */
} tess_c_header_set;

typedef enum {
    TESS_C_HEADER_OK,          /* scanned now or already covered by the cache */
    TESS_C_HEADER_UNAVAILABLE, /* no include roots on this host; scanning off */
    TESS_C_HEADER_NOT_FOUND,   /* header missing from the system include paths */
    TESS_C_HEADER_ERROR        /* allocation failure or unreadable file */
} tess_c_header_status;

/* Parse function prototypes from a system C header (recursively following
 * `#include` directives within a bounded budget) and append them to `set`. */
tess_c_header_status tess_c_header_scan(const char *header,
                                        tess_c_header_set *set);

/* Adds an include directory used by later scans (for example the `-I` paths
 * from the command line). The string is copied. */
void tess_c_header_add_include_dir(const char *dir);

void tess_c_header_set_free(tess_c_header_set *set);
