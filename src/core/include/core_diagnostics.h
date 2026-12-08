#ifndef CORE_DIAGNOSTICS_H
#define CORE_DIAGNOSTICS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "core_json.h"

/*
 * Compiler diagnostics, ported from pico's common-core Rust `diagnostics.rs`.
 *
 * A diagnostic keeps the frozen first line — `path:line:col: error: message` —
 * and adds a tab-expanded excerpt, a caret aligned against that excerpt, and a
 * rule-based hint. Columns count characters, not bytes, and a leading UTF-8 BOM
 * does not shift column 1.
 */

/* Byte offsets into the source; `end` is exclusive. */
typedef struct {
    uint32_t start;
    uint32_t end;
} core_span;

/* A second source location tied to the same diagnostic (for example the
 * first declaration of a duplicated name). */
typedef struct {
    uint32_t line;
    uint32_t col;
    char *snippet; /* owned */
    char *caret;   /* owned */
    char *label;   /* owned: why this location matters */
} core_related_span;

typedef struct {
    uint32_t line;
    uint32_t col;
    char *snippet;   /* owned: tab-expanded, windowed with a leading U+2026 */
    char *caret;     /* owned: spaces plus '^' under the whole span */
    const char *hint; /* static, or NULL */
    char *help;      /* owned: concrete suggested fix, or NULL */
    bool windowed;
    bool has_related;
    core_related_span related;
    bool has_fix;
    uint32_t fix_start;
    uint32_t fix_end;
    char *fix_text;  /* owned: replacement for [fix_start, fix_end) */
} core_located;

/* NULL on allocation failure. Free with core_located_free. srclen must cover
 * the highest span offset; pass the byte length of src (not strlen) so
 * embedded NUL bytes and non-NUL-terminated buffers stay safe. */
core_located *core_locate(const char *src, size_t srclen, core_span span,
                          const char *message);
void core_located_free(core_located *at);

/* Attaches a second location with a short label to an existing diagnostic.
 * Returns false on allocation failure. */
bool core_located_add_related(core_located *at, const char *src, size_t srclen,
                              core_span span, const char *label);

/* Human-facing multi-line block. NULL on allocation failure. */
char *core_format_block(const char *path, const char *message,
                        const core_located *at);

/* Same, with an explicit severity word (`error`, `warning`). */
char *core_format_block_kind(const char *path, const char *severity,
                             const char *message, const core_located *at);

/* Same facts as fields, for `--json`. NULL on allocation failure. */
core_json_value *core_diagnostics_json(const char *path, const char *message,
                                       const core_located *at);
core_json_value *core_diagnostics_json_kind(const char *path,
                                            const char *severity,
                                            const char *message,
                                            const core_located *at);

/* Stable numeric code for a diagnostic message, or NULL when it has none. */
const char *core_diagnostic_code(const char *message);

/* Long-form documentation for a diagnostic code, or NULL. */
const char *core_diagnostic_explanation(const char *code);

/* Global switch for `--why`: print explanations inline with diagnostics. */
void core_diagnostics_set_explain(bool enabled);
bool core_diagnostics_explain_mode(void);

/* After a diagnostic was printed: the full explanation in --why mode, or a
 * one-line pointer to --why otherwise. Does nothing for unknown codes. */
void core_diagnostics_extra(FILE *out, const char *code);

/* Static hint whose prefix matches `message`, or NULL. */
const char *core_get_hint(const char *message);

/* Global switch for machine-readable diagnostics (`--json`). */
void core_diagnostics_set_json(bool enabled);
bool core_diagnostics_json_mode(void);

/* Writes the JSON form of one diagnostic to `out` (single line). */
void core_diagnostics_write_json(FILE *out, const char *path,
                                 const char *message,
                                 const core_located *at);
void core_diagnostics_write_json_kind(FILE *out, const char *severity,
                                      const char *path, const char *message,
                                      const core_located *at);

#endif /* CORE_DIAGNOSTICS_H */
