#include "sema.h"

#include "../frontend/c_header.h"
#include "core_alloc.h"
#include "core_diagnostics.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* -------------------------------------------------------------------------
 * Symbol table: open-addressing hash map, keys are interned C strings.
 * Each entry stores the symbol name, kind, and inferred type.
 * ------------------------------------------------------------------------- */

typedef enum {
    SYM_VAR,        /* local variable or parameter                */
    SYM_CLASS,      /* class name                                  */
    SYM_BUILTIN,    /* built-in function (put, assert, ...)         */
} sym_kind;

typedef enum {
    TYPE_INT,       /* integer                                      */
    TYPE_FLOAT,     /* floating-point                               */
    TYPE_STR,       /* string                                       */
    TYPE_BOOL,      /* boolean                                      */
    TYPE_NULL,      /* null                                         */
    TYPE_CLASS,     /* class instance (class name provided)         */
    TYPE_POINTER,
    TYPE_SLICE,
    TYPE_RECORD,
} tess_type;

typedef struct {
    const char *name;   /* NULL -> empty slot                         */
    const char *record_name;
    const char *array_type;
    const char *atomic_type; /* declared atomic[T] type, if any */
    const char *channel_type; /* declared channel[T] type, if any */
    const char *task_type;    /* declared task[T] type, if any */
    bool is_parameter;
    bool is_const;
    bool used;           /* read at least once, for the unused-variable lint */
    uint32_t start;      /* source span of the declaration, for diagnostics */
    uint32_t end;
    bool stack_slice;
    bool untrusted_slice;
    sym_kind    kind;
    tess_type   type;
    union {
        tess_class *cls;        /* for SYM_CLASS or TYPE_CLASS          */
        struct {
            int arity;          /* for SYM_BUILTIN: expected args      */
            bool variadic;      /* true if variadic                    */
        } builtin;
    } as;
} sym_entry;

#define SEMA_HTABLE_INITIAL 16u /* must be a power of two */
#define SEMA_HTABLE_MAX_LOAD 2  /* grow when count * 2 >= cap */

/* Built-in string methods, validated for `receiver.method(args)` calls on
 * string receivers; mirrors the dispatch table in c99_codegen.c. */
typedef struct {
    const char *name;
    size_t arity;
    tess_type ret;
    bool str_args;   /* every argument must be a string */
    bool int_args;   /* every argument must be an integer */
} str_method_entry;

static const str_method_entry str_methods[] = {
    {"len",         0, TYPE_INT,  false, false},
    {"at",          1, TYPE_INT,  false, true },
    {"find",        1, TYPE_INT,  true,  false},
    {"count",       1, TYPE_INT,  true,  false},
    {"is_empty",    0, TYPE_BOOL, false, false},
    {"contains",    1, TYPE_BOOL, true,  false},
    {"starts_with", 1, TYPE_BOOL, true,  false},
    {"ends_with",   1, TYPE_BOOL, true,  false},
    {"upper",       0, TYPE_STR,  false, false},
    {"lower",       0, TYPE_STR,  false, false},
    {"trim",        0, TYPE_STR,  false, false},
    {"replace",     2, TYPE_STR,  true,  false},
    {"reverse",     0, TYPE_STR,  false, false},
    {"repeat",      1, TYPE_STR,  false, true },
    {"substr",      2, TYPE_STR,  false, true },
    {"split",       1, TYPE_SLICE, true, false},
};

static const str_method_entry *str_method_lookup(const char *name) {
    if (name == NULL) return NULL;
    for (size_t i = 0; i < sizeof str_methods / sizeof str_methods[0]; i++) {
        if (strcmp(str_methods[i].name, name) == 0) return &str_methods[i];
    }
    return NULL;
}

/* Functions exposed by the native `math` module (C99 <math.h> wrappers).
 * Members outside this set are rejected so a typo fails at compile time
 * instead of producing a link error in the generated C. */
static const char *math_functions[] = {
    "sqrt", "pow", "floor", "ceil", "round", "fabs", "abs",
    "min", "max", "exp", "log", NULL
};

static bool is_math_function(const char *name) {
    if (name == NULL) return false;
    for (size_t i = 0; math_functions[i] != NULL; i++) {
        if (strcmp(math_functions[i], name) == 0) return true;
    }
    return false;
}

typedef struct tess_scope {
    struct tess_scope *parent;
    bool in_method;           /* true -> return is allowed           */
    bool in_function;         /* inherited by nested blocks for return checks */
    sym_entry *table;
    size_t cap;               /* power of two, 0 when init failed    */
    size_t count;
} tess_scope;

/* Imported module alias: local name -> module key. Entries pre-registered for
 * the built-in native modules are marked, so a later `import` may rebind them
 * without counting as a duplicate declaration. */
typedef struct {
    char *alias;
    char *module;
    bool builtin;
} tess_module_ref;

typedef struct {
    tess_module_ref *items;
    size_t count;
    size_t cap;
} tess_module_table;

/* Top-level function: module key (NULL for the root module), name, ret type. */
typedef struct {
    char *module;
    char *name;
    char *ret_type;
    char **param_types;   /* one Tesseract type name per parameter */
    size_t param_count;
    bool variadic;
    bool external;
    bool requires_unsafe;
    bool is_async;      /* declared with `async fn` */
    bool from_header;   /* auto-imported: C checks the real prototype */
} tess_fn_entry;

typedef struct {
    tess_fn_entry *items;
    size_t count;
    size_t cap;
} tess_fn_table;

/* FNV-1a 32-bit (fast, good distribution for short strings) */
static uint32_t fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    return h;
}

/* Header names are emitted into a preprocessor directive. Keep them to a
 * conservative portable subset and reject traversal, quotes, whitespace,
 * and control bytes so source text cannot inject another directive. */
static bool safe_c_header(const char *header) {
    if (header == NULL || header[0] == '\0' || header[0] == '/') return false;
    size_t segment = 0;
    for (size_t i = 0;; i++) {
        unsigned char c = (unsigned char)header[i];
        if (c == '/' || c == '\0') {
            size_t n = i - segment;
            if (n == 0 || (n == 1 && header[segment] == '.') ||
                (n == 2 && header[segment] == '.' && header[segment + 1] == '.'))
                return false;
            if (c == '\0') return true;
            segment = i + 1;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
              c == '+')) return false;
    }
}

static bool safe_library_name(const char *library) {
    if (library == NULL || library[0] == '\0') return false;
    for (size_t i = 0; library[i] != '\0'; i++) {
        unsigned char c = (unsigned char)library[i];
        bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        bool digit = c >= '0' && c <= '9';
        if (!(alpha || digit || c == '_' || c == '.' ||
              (i > 0 && (c == '+' || c == '-'))))
            return false;
    }
    return true;
}

static bool scope_init(tess_scope *sc) {
    sc->table = core_alloc(SEMA_HTABLE_INITIAL * sizeof *sc->table);
    if (sc->table == NULL) {
        sc->cap = 0;
        sc->count = 0;
        return false;
    }
    memset(sc->table, 0, SEMA_HTABLE_INITIAL * sizeof *sc->table);
    sc->cap = SEMA_HTABLE_INITIAL;
    sc->count = 0;
    return true;
}

static void scope_destroy(tess_scope *sc) {
    core_free(sc->table);
    sc->table = NULL;
    sc->cap = 0;
    sc->count = 0;
}

static sym_entry *scope_lookup_own(tess_scope *sc, const char *name) {
    if (sc->table == NULL || sc->cap == 0) return NULL;
    uint32_t mask = (uint32_t)sc->cap - 1u;
    uint32_t idx = fnv1a(name) & mask;
    for (uint32_t i = 0; i < sc->cap; i++) {
        sym_entry *e = &sc->table[(idx + i) & mask];
        if (e->name == NULL) return NULL;
        if (strcmp(e->name, name) == 0) return e;
    }
    return NULL;
}

static bool scope_grow(tess_scope *sc) {
    size_t new_cap = sc->cap * 2;
    if (new_cap < sc->cap) return false;
    sym_entry *new_table = core_alloc(new_cap * sizeof *new_table);
    if (new_table == NULL) return false;
    memset(new_table, 0, new_cap * sizeof *new_table);

    uint32_t mask = (uint32_t)new_cap - 1u;
    for (size_t i = 0; i < sc->cap; i++) {
        sym_entry *old = &sc->table[i];
        if (old->name == NULL) continue;
        uint32_t idx = fnv1a(old->name) & mask;
        size_t j = 0;
        for (; j < new_cap; j++) {
            sym_entry *slot = &new_table[(idx + j) & mask];
            if (slot->name == NULL) {
                *slot = *old;
                break;
            }
        }
        if (j == new_cap) {
            core_free(new_table);
            return false;
        }
    }

    core_free(sc->table);
    sc->table = new_table;
    sc->cap = new_cap;
    return true;
}

static sym_entry *scope_lookup(tess_scope *sc, const char *name) {
    for (tess_scope *cur = sc; cur != NULL; cur = cur->parent) {
        sym_entry *e = scope_lookup_own(cur, name);
        if (e != NULL) return e;
    }
    return NULL;
}

/* Returns false on duplicate name or allocation failure. */
static bool scope_define(tess_scope *sc, const char *name, sym_kind kind,
                         tess_type type, tess_class *cls, int arity, bool variadic) {
    if (sc->table == NULL) return false;

    /* Keep the load factor low so probing stays cheap and terminating. */
    if ((sc->count + 1) * SEMA_HTABLE_MAX_LOAD >= sc->cap) {
        if (!scope_grow(sc)) return false;
    }

    uint32_t mask = (uint32_t)sc->cap - 1u;
    uint32_t idx = fnv1a(name) & mask;
    for (size_t i = 0; i < sc->cap; i++) {
        sym_entry *e = &sc->table[(idx + i) & mask];
        if (e->name == NULL) {
            e->name  = name;
            e->record_name = NULL;
            e->array_type = NULL;
            e->is_parameter = false;
            e->is_const = false;
            e->used = false;
            e->start = 0;
            e->end = 0;
            e->stack_slice = false;
            e->untrusted_slice = false;
            e->kind  = kind;
            e->type  = type;
            if (kind == SYM_CLASS || (kind == SYM_VAR && type == TYPE_CLASS)) {
                e->as.cls = cls;
            } else if (kind == SYM_BUILTIN) {
                e->as.builtin.arity = arity;
                e->as.builtin.variadic = variadic;
            }
            sc->count++;
            return true;
        }
        if (strcmp(e->name, name) == 0) {
            return false;
        }
    }
    return false;
}

/* -------------------------------------------------------------------------
 * Analyser context
 * ------------------------------------------------------------------------- */

typedef struct {
    tess_program *program;
    const char  *src;
    size_t       srclen;
    const char  *path;
    bool         failed;
    bool         safe_mode;
    int          warning_level; /* 0 allow, 1 warn, 2 deny */
    int          warning_count;
    bool         warned_future_let;
    bool         warned_future_fn;
    bool         warned_future_class;
    size_t       unsafe_depth;
    tess_scope  *scope;
    /* Current class being analysed (NULL at top level). */
    tess_class  *current_class;
    /* Enclosing fn/method, for return-type validation. */
    tess_stmt   *current_fn;
    tess_method *current_method;
    size_t       loop_depth;
    /* Imported module aliases: local alias -> module key. */
    tess_module_table modules;
    tess_fn_table fns;
    /* Prototypes parsed from imported C headers (`import "x.h"`). */
    tess_c_header_set header_fns;
    /* First machine-applicable fix found while checking (--fix). */
    bool has_fix;
    uint32_t fix_start;
    uint32_t fix_end;
    char fix_text[128];
    /* Context-specific explanation for --why, set right before reporting. */
    bool has_why;
    char why_text[640];
    /* C headers imported lazily by `@name.member`, appended to the program
     * afterwards so the generated C includes them. */
    struct { char *alias; char *path; } lazy_imports[32];
    size_t lazy_import_count;
} tess_sema;

static tess_type type_from_name(tess_sema *s, const char *name,
                                tess_class **out_cls);
static tess_field *class_find_field(tess_class *cls, const char *name);
static tess_method *class_find_method(tess_class *cls, const char *name);
static tess_class *receiver_class(tess_sema *s, tess_expr *obj);
static bool check_stmt(tess_sema *s, tess_stmt *st);
static bool ensure_module(tess_sema *s, const char *name, uint32_t start,
                          uint32_t end);
static bool check_fn_call(tess_sema *s, tess_expr *callee, size_t argc,
                          tess_expr **args);

static void report_full(tess_sema *s, uint32_t start, uint32_t end,
                        uint32_t related_start, uint32_t related_end,
                        const char *related_label, const char *msg) {
    if (s->failed) return;   /* report only the first error */
    s->failed = true;

    /* Attach the stable code for this kind of message, if it has one. */
    char code_buf[640];
    char code_storage[8];
    const char *code = core_diagnostic_code(msg);
    const char *explain_code = code;
    if (explain_code == NULL && msg[0] == 'E' && msg[1] >= '0' &&
        msg[1] <= '9' && msg[2] >= '0' && msg[2] <= '9' && msg[3] >= '0' &&
        msg[3] <= '9' && msg[4] >= '0' && msg[4] <= '9' && msg[5] == ':') {
        memcpy(code_storage, msg, 5);
        code_storage[5] = '\0';
        explain_code = code_storage;
    }
    if (code != NULL) {
        snprintf(code_buf, sizeof code_buf, "%s: %s", code, msg);
        msg = code_buf;
    }

    const char *name = s->path ? s->path : "<input>";
    core_located *at = core_locate(s->src, s->srclen, (core_span){start, end}, msg);
    if (at == NULL) {
        fprintf(stderr, "%s: error: %s\n", name, msg);
        return;
    }
    /* Show the concrete replacement when the checker has one: the span text
     * and the suggested name, as a `help:` line under the caret. */
    if (s->has_fix && s->fix_start < s->fix_end && s->fix_end <= s->srclen) {
        at->has_fix = true;
        at->fix_start = s->fix_start;
        at->fix_end = s->fix_end;
        size_t fn = strlen(s->fix_text);
        at->fix_text = core_alloc(fn + 1);
        if (at->fix_text != NULL) memcpy(at->fix_text, s->fix_text, fn + 1);
        char old_text[64];
        size_t n = (size_t)(s->fix_end - s->fix_start);
        if (n > sizeof old_text - 1) n = sizeof old_text - 1;
        for (size_t i = 0; i < n; i++) {
            char c = s->src[s->fix_start + i];
            old_text[i] = (c == '\n' || c == '\t' || c == '\r') ? ' ' : c;
        }
        old_text[n] = '\0';
        char help[256];
        int hn = snprintf(help, sizeof help, "replace `%s` with `%s`",
                          old_text, s->fix_text);
        if (hn > 0 && (size_t)hn < sizeof help) {
            at->help = core_alloc((size_t)hn + 1);
            if (at->help != NULL) memcpy(at->help, help, (size_t)hn + 1);
        }
    }
    if (related_label != NULL && related_start < related_end)
        (void)core_located_add_related(at, s->src, s->srclen,
                                       (core_span){related_start, related_end},
                                       related_label);
    if (core_diagnostics_json_mode()) {
        core_diagnostics_write_json(stderr, name, msg, at);
        core_located_free(at);
        return;
    }
    char *block = core_format_block(name, msg, at);
    if (block == NULL) {
        fprintf(stderr, "%s: error: %s\n", name, msg);
        core_located_free(at);
        return;
    }
    fputs(block, stderr);
    size_t n = strlen(block);
    if (n == 0 || block[n - 1] != '\n') fputc('\n', stderr);
    core_free(block);
    if (s->has_why) {
        if (core_diagnostics_explain_mode())
            fprintf(stderr, "\n--- why this is an error (%s) ---\n%s\n",
                    explain_code != NULL ? explain_code : "?",
                    s->why_text);
        else
            fprintf(stderr,
                   "hint: re-run with `--why` for a full explanation.\n");
        s->has_why = false;
    } else {
        core_diagnostics_extra(stderr, explain_code);
    }
    core_located_free(at);
}

static void report(tess_sema *s, uint32_t start, uint32_t end,
                   const char *msg) {
    report_full(s, start, end, 0, 0, NULL, msg);
}

/* Like report, but --why prints `why` instead of the generic code text. */
static void report_why(tess_sema *s, uint32_t start, uint32_t end,
                       const char *why, const char *msg) {
    if (why != NULL && why[0] != '\0' && !s->failed) {
        snprintf(s->why_text, sizeof s->why_text, "%s", why);
        s->has_why = true;
    }
    report(s, start, end, msg);
}

/* A non-fatal diagnostic. `level` 2 promotes it to an error, so the compile
 * fails after the message is printed. */
static void warn_at(tess_sema *s, int level, uint32_t start, uint32_t end,
                    const char *msg) {
    if (level == 0 || s->failed) return;
    s->warning_count++;
    const char *name = s->path ? s->path : "<input>";
    core_located *at = core_locate(s->src, s->srclen, (core_span){start, end},
                                   msg);
    if (at == NULL) return;
    if (core_diagnostics_json_mode()) {
        core_diagnostics_write_json_kind(stderr, "warning", name, msg, at);
        core_located_free(at);
    } else {
        char *block = core_format_block_kind(name, "warning", msg, at);
        if (block != NULL) {
            fputs(block, stderr);
            size_t n = strlen(block);
            if (n == 0 || block[n - 1] != '\n') fputc('\n', stderr);
            core_free(block);
        }
        core_located_free(at);
    }
    if (level >= 2) s->failed = true;
}

/* Per-lint severity overrides from the command line. */
static const char *lint_allow;
static const char *lint_deny;

void tess_sema_set_lints(const char *allow, const char *deny) {
    lint_allow = allow;
    lint_deny = deny;
}

static bool lint_in_list(const char *list, const char *lint) {
    if (list == NULL || lint == NULL) return false;
    size_t n = strlen(lint);
    const char *at = list;
    while (*at != '\0') {
        while (*at == ',' || *at == ' ') at++;
        const char *end = at;
        while (*end != '\0' && *end != ',') end++;
        size_t len = (size_t)(end - at);
        while (len > 0 && at[len - 1] == ' ') len--;
        if ((len == 3 && memcmp(at, "all", 3) == 0) ||
            (len == n && memcmp(at, lint, n) == 0))
            return true;
        at = end;
    }
    return false;
}

static int lint_level(tess_sema *s, const char *lint) {
    if (lint_in_list(lint_allow, lint)) return 0;
    if (lint_in_list(lint_deny, lint)) return 2;
    return s->warning_level;
}

static void warn_lint(tess_sema *s, const char *lint, uint32_t start,
                      uint32_t end, const char *msg) {
    warn_at(s, lint_level(s, lint), start, end, msg);
}

/* -------------------------------------------------------------------------
 * Name suggestions for diagnostics
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *needle;
    const char *best;
    size_t distance;
} suggest_best;

/* Levenshtein distance, giving up once every path exceeds `cap`. */
static size_t edit_distance_capped(const char *a, const char *b, size_t cap) {
    if (a == NULL || b == NULL) return cap + 1;
    size_t la = strlen(a), lb = strlen(b);
    if (la >= 128 || lb >= 128) return cap + 1;
    if (la > lb + cap || lb > la + cap) return cap + 1;
    size_t prev[128] = {0}, cur[128] = {0};
    for (size_t j = 0; j <= lb; j++) prev[j] = j;
    for (size_t i = 1; i <= la; i++) {
        cur[0] = i;
        size_t row_min = cur[0];
        for (size_t j = 1; j <= lb; j++) {
            size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
            size_t v = prev[j - 1] + cost;
            if (prev[j] + 1 < v) v = prev[j] + 1;
            if (cur[j - 1] + 1 < v) v = cur[j - 1] + 1;
            cur[j] = v;
            if (v < row_min) row_min = v;
        }
        if (row_min > cap) return cap + 1;
        memcpy(prev, cur, (lb + 1) * sizeof prev[0]);
    }
    return prev[lb];
}

static void suggest_try(suggest_best *st, const char *candidate) {
    if (candidate == NULL || candidate[0] == '\0') return;
    size_t len = strlen(candidate);
    size_t cap = len >= 8 ? 3 : 2;
    size_t dist = edit_distance_capped(st->needle, candidate, cap);
    if (dist > cap) return;
    if (st->best == NULL || dist < st->distance ||
        (dist == st->distance && strcmp(candidate, st->best) < 0)) {
        st->best = candidate;
        st->distance = dist;
    }
}

static void suggest_scan_scope(tess_sema *s, suggest_best *st) {
    for (tess_scope *sc = s->scope; sc != NULL; sc = sc->parent)
        for (size_t i = 0; i < sc->cap; i++)
            if (sc->table[i].name != NULL) suggest_try(st, sc->table[i].name);
}

static void suggest_scan_fns(tess_sema *s, suggest_best *st) {
    for (size_t i = 0; i < s->fns.count; i++)
        suggest_try(st, s->fns.items[i].name);
}

static const char *suggest_scope_name(tess_sema *s, const char *needle) {
    suggest_best st = {needle, NULL, SIZE_MAX};
    suggest_scan_scope(s, &st);
    return st.best;
}

static const char *suggest_callable(tess_sema *s, const char *needle) {
    suggest_best st = {needle, NULL, SIZE_MAX};
    suggest_scan_scope(s, &st);
    suggest_scan_fns(s, &st);
    return st.best;
}

static const char *suggest_member(tess_class *cls, const char *needle) {
    suggest_best st = {needle, NULL, SIZE_MAX};
    if (cls == NULL) return NULL;
    for (size_t i = 0; i < cls->field_count; i++)
        suggest_try(&st, cls->fields[i].name);
    for (size_t i = 0; i < cls->method_count; i++)
        suggest_try(&st, cls->methods[i].name);
    return st.best;
}

static const char *suggest_str_method(const char *needle) {
    suggest_best st = {needle, NULL, SIZE_MAX};
    for (size_t i = 0; i < sizeof str_methods / sizeof str_methods[0]; i++)
        suggest_try(&st, str_methods[i].name);
    return st.best;
}

static const char *suggest_c_function(tess_sema *s, const char *needle) {
    suggest_best st = {needle, NULL, SIZE_MAX};
    for (size_t i = 0; i < s->header_fns.fn_count; i++)
        suggest_try(&st, s->header_fns.fns[i].name);
    return st.best;
}

static const char *suggest_type(tess_sema *s, const char *needle) {
    static const char *const primitives[] = {
        "int", "float", "str", "bool", "i8", "u8", "i16", "u16", "i32",
        "u32", "i64", "u64", "slice", "array", "ptr", "void", "null", NULL
    };
    suggest_best st = {needle, NULL, SIZE_MAX};
    for (size_t i = 0; primitives[i] != NULL; i++)
        suggest_try(&st, primitives[i]);
    for (tess_scope *sc = s->scope; sc != NULL; sc = sc->parent)
        for (size_t i = 0; i < sc->cap; i++)
            if (sc->table[i].name != NULL && sc->table[i].kind == SYM_CLASS)
                suggest_try(&st, sc->table[i].name);
    for (size_t i = 0; i < s->program->count; i++) {
        tess_stmt *item = s->program->items[i];
        if (item != NULL && item->kind == TESS_STMT_RECORD &&
            item->as.record_decl)
            suggest_try(&st, item->as.record_decl->name);
    }
    return st.best;
}

/* Reports `base` and, when a close name exists, appends the suggestion. With
 * `allow_fix` the suggested replacement is recorded for --fix. */
static void report_with_hint(tess_sema *s, uint32_t start, uint32_t end,
                             bool allow_fix, uint32_t fix_start,
                             uint32_t fix_end, const char *code,
                             const char *base, const char *suggestion) {
    char msg[640];
    int n = snprintf(msg, sizeof msg, "%s%s%s", code != NULL ? code : "",
                     code != NULL ? ": " : "", base);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof msg) n = (int)sizeof msg - 1;
    if (suggestion != NULL && suggestion[0] != '\0')
        snprintf(msg + n, sizeof msg - (size_t)n, "; did you mean `%s`?",
                 suggestion);
    if (allow_fix && suggestion != NULL && suggestion[0] != '\0' &&
        !s->failed && !s->has_fix && fix_start < fix_end) {
        s->has_fix = true;
        s->fix_start = fix_start;
        s->fix_end = fix_end;
        snprintf(s->fix_text, sizeof s->fix_text, "%s", suggestion);
    }
    report(s, start, end, msg);
}

/* Suggests and records a fix that replaces exactly the reported span. */
static void report_suggestion(tess_sema *s, uint32_t start, uint32_t end,
                              const char *code, const char *base,
                              const char *suggestion) {
    report_with_hint(s, start, end, true, start, end, code, base, suggestion);
}

/* Suggests without offering an automatic replacement. */
static void report_hint(tess_sema *s, uint32_t start, uint32_t end,
                        const char *code, const char *base,
                        const char *suggestion) {
    report_with_hint(s, start, end, false, 0, 0, code, base, suggestion);
}

/* Span of the trailing name inside a member expression `object.name`. */
static void member_name_span(tess_expr *e, uint32_t *start, uint32_t *end) {
    *start = e->end;
    *end = e->end;
    if (e->kind != TESS_EXPR_MEMBER || e->as.member.name == NULL) return;
    size_t len = strlen(e->as.member.name);
    if (len <= e->end) *start = e->end - (uint32_t)len;
}

/* Scopes themselves live on the C stack; their symbol tables are heap-backed
 * and grow on demand, so a scope is no longer limited to a fixed capacity. */
static bool push_scope(tess_sema *s, tess_scope *sc, bool in_method) {
    memset(sc, 0, sizeof *sc);
    sc->parent    = s->scope;
    sc->in_method = in_method ? true :
                    (s->scope != NULL && s->scope->in_method);
    sc->in_function = in_method ? true :
                      (s->scope != NULL && s->scope->in_function);
    if (!scope_init(sc)) {
        return false;
    }
    s->scope = sc;
    return true;
}

static void pop_scope(tess_sema *s) {
    tess_scope *sc = s->scope;
    /* Unused-variable lint: report locals that were never read. Parameters
     * are the caller's business, and `_name` is the usual opt-out. */
    if (sc->table != NULL) {
        for (size_t i = 0; i < sc->cap; i++) {
            sym_entry *e = &sc->table[i];
            if (e->name == NULL || e->kind != SYM_VAR) continue;
            if (e->is_parameter || e->used || e->name[0] == '_') continue;
            if (e->start >= e->end) continue;
            char msg[256];
            snprintf(msg, sizeof msg, "W0001: unused variable `%s`", e->name);
            warn_lint(s, "unused-variable", e->start, e->end, msg);
        }
    }
    s->scope = sc->parent;
    scope_destroy(sc);
}

/* Module alias table: local alias -> module key. */
static bool module_table_add(tess_module_table *t, const char *alias,
                             const char *module, bool builtin) {
    if (alias == NULL || module == NULL) return false;
    for (size_t i = 0; i < t->count; i++) {
        if (strcmp(t->items[i].alias, alias) == 0) {
            /* An explicit import may rebind a built-in registration. */
            if (t->items[i].builtin && !builtin) {
                char *m = core_strdup(module);
                if (m == NULL) return false;
                core_free(t->items[i].module);
                t->items[i].module = m;
                t->items[i].builtin = false;
            }
            return true;
        }
    }
    if (t->count == t->cap) {
        size_t cap = t->cap == 0 ? 8 : t->cap * 2;
        tess_module_ref *arr = core_alloc(cap * sizeof *arr);
        if (arr == NULL) return false;
        if (t->items != NULL && t->count != 0) {
            memcpy(arr, t->items, t->count * sizeof *arr);
        }
        core_free(t->items);
        t->items = arr;
        t->cap = cap;
    }
    char *a = core_strdup(alias);
    char *m = core_strdup(module);
    if (a == NULL || m == NULL) {
        core_free(a);
        core_free(m);
        return false;
    }
    t->items[t->count].alias = a;
    t->items[t->count].module = m;
    t->items[t->count].builtin = builtin;
    t->count++;
    return true;
}

static const char *module_table_find(tess_module_table *t, const char *alias) {
    if (alias == NULL) return NULL;
    for (size_t i = 0; i < t->count; i++) {
        if (strcmp(t->items[i].alias, alias) == 0) {
            return t->items[i].module;
        }
    }
    return NULL;
}

/* Function table: module-qualified or top-level functions. */
static bool stmt_contains_unsafe(const tess_stmt *st) {
    if (st == NULL) return false;
    switch (st->kind) {
        case TESS_STMT_UNSAFE:
            return true;
        case TESS_STMT_PARALLEL:
            return stmt_contains_unsafe(st->as.parallel_body);
        case TESS_STMT_BLOCK:
            for (size_t i = 0; i < st->as.block.count; i++)
                if (stmt_contains_unsafe(st->as.block.items[i])) return true;
            return false;
        case TESS_STMT_IF:
            return stmt_contains_unsafe(st->as.if_stmt.then_branch) ||
                   stmt_contains_unsafe(st->as.if_stmt.else_branch);
        case TESS_STMT_WHILE:
            return stmt_contains_unsafe(st->as.while_stmt.body);
        case TESS_STMT_FOR:
            return stmt_contains_unsafe(st->as.for_stmt.init) ||
                   stmt_contains_unsafe(st->as.for_stmt.body);
        default:
            return false;
    }
}

static bool fn_table_add(tess_fn_table *t, const char *module, const char *name,
                        const char *ret_type, tess_param *params,
                        size_t param_count, bool variadic, bool external,
                        bool requires_unsafe) {
    if (name == NULL) return false;
    /* Names only collide within the same module namespace. */
    for (size_t i = 0; i < t->count; i++) {
        bool same_module = (module == NULL && t->items[i].module == NULL) ||
                           (module != NULL && t->items[i].module != NULL &&
                            strcmp(module, t->items[i].module) == 0);
        if (same_module && strcmp(t->items[i].name, name) == 0) return false;
    }
    if (t->count == t->cap) {
        size_t cap = t->cap == 0 ? 8 : t->cap * 2;
        tess_fn_entry *arr = core_alloc(cap * sizeof *arr);
        if (arr == NULL) return false;
        if (t->items != NULL && t->count != 0) {
            memcpy(arr, t->items, t->count * sizeof *arr);
        }
        core_free(t->items);
        t->items = arr;
        t->cap = cap;
    }
    char **pt = NULL;
    if (param_count != 0) {
        pt = core_alloc(param_count * sizeof *pt);
        if (pt == NULL) return false;
        memset(pt, 0, param_count * sizeof *pt);
        for (size_t i = 0; i < param_count; i++) {
            const char *ptype = params != NULL ? params[i].type : NULL;
            if (ptype != NULL) {
                pt[i] = core_strdup(ptype);
                if (pt[i] == NULL) {
                    for (size_t j = 0; j < i; j++) core_free(pt[j]);
                    core_free(pt);
                    return false;
                }
            }
        }
    }
    char *n = core_strdup(name);
    char *r = ret_type == NULL ? NULL : core_strdup(ret_type);
    char *m = module == NULL ? NULL : core_strdup(module);
    if (n == NULL || (ret_type != NULL && r == NULL) ||
        (module != NULL && m == NULL)) {
        if (pt != NULL) {
            for (size_t i = 0; i < param_count; i++) core_free(pt[i]);
            core_free(pt);
        }
        core_free(n); core_free(r); core_free(m); return false;
    }
    t->items[t->count].module = m;
    t->items[t->count].name = n;
    t->items[t->count].ret_type = r;
    t->items[t->count].param_types = pt;
    t->items[t->count].param_count = param_count;
    t->items[t->count].variadic = variadic;
    t->items[t->count].external = external;
    t->items[t->count].requires_unsafe = requires_unsafe;
    t->items[t->count].is_async = false;
    t->items[t->count].from_header = false;
    t->count++;
    return true;
}

static tess_fn_entry *fn_table_find(tess_fn_table *t, const char *module,
                                  const char *name) {
    for (size_t i = 0; i < t->count; i++) {
        if (strcmp(t->items[i].name, name) != 0) continue;
        if (module == NULL) {
            if (t->items[i].module == NULL) return &t->items[i];
        } else if (t->items[i].module != NULL &&
                   strcmp(t->items[i].module, module) == 0) {
            return &t->items[i];
        }
    }
    return NULL;
}

static void module_table_destroy(tess_module_table *t) {
    for (size_t i = 0; i < t->count; i++) {
        core_free(t->items[i].alias);
        core_free(t->items[i].module);
    }
    core_free(t->items);
    memset(t, 0, sizeof *t);
}

static void fn_table_destroy(tess_fn_table *t) {
    for (size_t i = 0; i < t->count; i++) {
        if (t->items[i].param_types != NULL) {
            for (size_t j = 0; j < t->items[i].param_count; j++) {
                core_free(t->items[i].param_types[j]);
            }
            core_free(t->items[i].param_types);
        }
        core_free(t->items[i].module);
        core_free(t->items[i].name);
        core_free(t->items[i].ret_type);
    }
    core_free(t->items);
    memset(t, 0, sizeof *t);
}

/* -------------------------------------------------------------------------
 * Type checking helpers
 * ------------------------------------------------------------------------- */

static tess_record *record_decl_find(tess_sema *s, const char *name) {
    if (s == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < s->program->count; i++) {
        tess_stmt *st = s->program->items[i];
        if (st && st->kind == TESS_STMT_RECORD && st->as.record_decl &&
            strcmp(st->as.record_decl->name, name) == 0) return st->as.record_decl;
    }
    return NULL;
}

static const char *record_type_name(tess_sema *s, const char *type) {
    if (type == NULL) return NULL;
    if (strncmp(type, "volatile ", 9) == 0) type += 9;
    size_t n = strcspn(type, "*[");
    if (n == strlen(type)) return record_decl_find(s, type) ? type : NULL;
    if (n == 0 || n >= 128) return NULL;
    char base[128];
    memcpy(base, type, n); base[n] = '\0';
    if (!record_decl_find(s, base)) return NULL;
    return tess_arena_strndup(&s->program->arena, base, n);
}

static const char *record_name_of_expr(tess_sema *s, tess_expr *e) {
    if (e == NULL) return NULL;
    if (e->kind == TESS_EXPR_RECORD_INIT) return e->as.record_init.type_name;
    if (e->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, e->as.ident);
        return sym != NULL ? sym->record_name : NULL;
    }
    if (e->kind == TESS_EXPR_MEMBER) {
        tess_record *record = record_decl_find(s,
            record_name_of_expr(s, e->as.member.object));
        if (record != NULL) {
            for (size_t i = 0; i < record->field_count; i++)
                if (strcmp(record->fields[i].name, e->as.member.name) == 0 &&
                    record_decl_find(s, record->fields[i].type) != NULL)
                    return record->fields[i].type;
        }
    }
    if (e->kind == TESS_EXPR_CALL && e->as.call.callee != NULL &&
        e->as.call.callee->kind == TESS_EXPR_IDENT) {
        tess_fn_entry *fn = fn_table_find(&s->fns, NULL,
            e->as.call.callee->as.ident);
        if (fn != NULL) return record_type_name(s, fn->ret_type);
    }
    return NULL;
}

static const char *array_type_of_expr(tess_sema *s, tess_expr *e) {
    if (e == NULL) return NULL;
    /* `s.split(sep)` yields a string slice: indexing it produces strings. */
    if (e->kind == TESS_EXPR_CALL && e->as.call.callee != NULL &&
        e->as.call.callee->kind == TESS_EXPR_MEMBER &&
        e->as.call.callee->as.member.name != NULL &&
        strcmp(e->as.call.callee->as.member.name, "split") == 0)
        return "slice[str]";
    if (e->kind == TESS_EXPR_CALL && e->as.call.callee != NULL) {
        tess_expr *callee = e->as.call.callee;
        if (callee->kind == TESS_EXPR_IDENT) {
            tess_fn_entry *fn = fn_table_find(&s->fns, NULL,
                                               callee->as.ident);
            if (fn != NULL && fn->ret_type != NULL &&
                strncmp(fn->ret_type, "slice[", 6) == 0)
                return fn->ret_type;
        } else if (callee->kind == TESS_EXPR_MEMBER) {
            tess_class *cls = receiver_class(s, callee->as.member.object);
            tess_method *method = cls != NULL
                ? class_find_method(cls, callee->as.member.name) : NULL;
            if (method != NULL && method->ret_type != NULL &&
                strncmp(method->ret_type, "slice[", 6) == 0)
                return method->ret_type;
        }
    }
    if (e->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, e->as.ident);
        return sym != NULL ? sym->array_type : NULL;
    }
    if (e->kind == TESS_EXPR_INDEX) {
        const char *source = array_type_of_expr(s, e->as.index.object);
        if (source == NULL) return NULL;
        const char *open = strchr(source, '[');
        const char *close = open != NULL ? strchr(open, ']') : NULL;
        if (close == NULL) return NULL;
        const char *next = close + 1;
        if (*next == '\0') return NULL;
        size_t prefix = (size_t)(open - source);
        size_t suffix = strlen(next);
        char *remaining = tess_arena_alloc(&s->program->arena, prefix + suffix + 1);
        if (remaining == NULL) return NULL;
        memcpy(remaining, source, prefix);
        memcpy(remaining + prefix, next, suffix + 1);
        return remaining;
    }
    if (e->kind == TESS_EXPR_SLICE) {
        const char *source = array_type_of_expr(s, e->as.slice.object);
        if (source == NULL) return NULL;
        if (strncmp(source, "slice[", 6) == 0) return source;
        const char *open = strchr(source, '[');
        const char *close = open != NULL ? strchr(open, ']') : NULL;
        if (open == NULL || close == NULL) return NULL;
        size_t prefix_len = (size_t)(open - source);
        size_t suffix_len = strlen(close + 1);
        size_t element_len = prefix_len + suffix_len;
        char *slice_type = tess_arena_alloc(&s->program->arena,
                                             element_len + sizeof("slice[]"));
        if (slice_type == NULL) return NULL;
        memcpy(slice_type, "slice[", 6);
        memcpy(slice_type + 6, source, prefix_len);
        memcpy(slice_type + 6 + prefix_len, close + 1, suffix_len);
        slice_type[6 + element_len] = ']';
        slice_type[7 + element_len] = '\0';
        return slice_type;
    }
    if (e->kind == TESS_EXPR_MEMBER) {
        tess_class *cls = receiver_class(s, e->as.member.object);
        if (cls != NULL) {
            tess_field *field = class_find_field(cls, e->as.member.name);
            if (field != NULL && strchr(field->type, '[') != NULL) return field->type;
        }
        tess_record *record = record_decl_find(s,
            record_name_of_expr(s, e->as.member.object));
        if (record != NULL) for (size_t i = 0; i < record->field_count; i++)
            if (strcmp(record->fields[i].name, e->as.member.name) == 0 &&
                strchr(record->fields[i].type, '[') != NULL)
                return record->fields[i].type;
    }
    return NULL;
}

static tess_type infer_expr_type(tess_sema *s, tess_expr *e);
static const char *channel_type_of_expr(tess_sema *s, tess_expr *e);
static const char *task_type_of_expr(tess_sema *s, tess_expr *e);

/* True when a slice expression points into storage whose lifetime ends with
 * the current function. Safe mode must not let that descriptor escape. */
static bool expr_is_stack_slice(tess_sema *s, tess_expr *e) {
    if (e == NULL) return false;
    if (e->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, e->as.ident);
        return sym != NULL && sym->stack_slice;
    }
    if (e->kind == TESS_EXPR_ARRAY) return true;
    if (e->kind == TESS_EXPR_TERNARY)
        return expr_is_stack_slice(s, e->as.ternary.then_expr) ||
               expr_is_stack_slice(s, e->as.ternary.else_expr);
    if (e->kind == TESS_EXPR_CALL && infer_expr_type(s, e) == TYPE_SLICE) {
        for (size_t i = 0; i < e->as.call.arg_count; i++)
            if (expr_is_stack_slice(s, e->as.call.args[i])) return true;
    }
    if (e->kind != TESS_EXPR_SLICE) return false;
    tess_expr *source = e->as.slice.object;
    if (source == NULL) return false;
    if (source->kind == TESS_EXPR_ARRAY) return true;
    if (source->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, source->as.ident);
        const char *type = sym != NULL ? sym->array_type : NULL;
        return type != NULL && strncmp(type, "slice[", 6) != 0 &&
               (sym == NULL || !sym->is_parameter);
    }
    if (source->kind == TESS_EXPR_MEMBER &&
        array_type_of_expr(s, source) != NULL &&
        receiver_class(s, source->as.member.object) == NULL)
        return true;
    return expr_is_stack_slice(s, source);
}

static const char *array_literal_type(tess_sema *s, tess_expr *e) {
    if (e == NULL || e->kind != TESS_EXPR_ARRAY) return NULL;
    char type[64];
    int n = snprintf(type, sizeof type, "int[%zu]", e->as.array.count);
    if (n < 0 || (size_t)n >= sizeof type) return NULL;
    return tess_arena_strndup(&s->program->arena, type, (size_t)n);
}

static tess_type infer_expr_type(tess_sema *s, tess_expr *e) {
    if (e == NULL) return TYPE_INT; // Default fallback
    
    switch (e->kind) {
        case TESS_EXPR_INT:
            return TYPE_INT;
        case TESS_EXPR_FLOAT:
            return TYPE_FLOAT;
        case TESS_EXPR_STRING:
            return TYPE_STR;
        case TESS_EXPR_ARRAY:
        case TESS_EXPR_SLICE:
            return TYPE_SLICE;
        case TESS_EXPR_INDEX: {
            const char *source = array_type_of_expr(s, e->as.index.object);
            if (source != NULL) {
                const char *open = strchr(source, '[');
                if (open != NULL) {
                    const char *close = strchr(open, ']');
                    /* `slice[T]` is not an array dimension: indexing it yields
                     * a T, not another slice. */
                    if (strncmp(source, "slice[", 6) == 0 && close != NULL) {
                        size_t n = (size_t)(close - open - 1);
                        char base[128];
                        if (n >= sizeof base) n = sizeof base - 1;
                        memcpy(base, open + 1, n); base[n] = '\0';
                        return type_from_name(s, base, NULL);
                    }
                    if (close != NULL && close[1] != '\0') return TYPE_SLICE;
                    size_t n = (size_t)(open - source);
                    char base[128];
                    if (n >= sizeof base) n = sizeof base - 1;
                    memcpy(base, source, n); base[n] = '\0';
                    return type_from_name(s, base, NULL);
                }
            }
            if (e->as.index.object != NULL && e->as.index.object->kind == TESS_EXPR_ARRAY &&
                e->as.index.object->as.array.count != 0 &&
                e->as.index.object->as.array.items[0]->kind == TESS_EXPR_ARRAY)
                return TYPE_SLICE;
            return TYPE_INT;
        }
        case TESS_EXPR_RECORD_INIT:
            return TYPE_RECORD;
        case TESS_EXPR_BOOL:
            return TYPE_BOOL;
        case TESS_EXPR_NULL:
            return TYPE_NULL;
        case TESS_EXPR_IDENT: {
            /* Look up variable type from scope */
            sym_entry *sym = scope_lookup(s->scope, e->as.ident);
            if (sym != NULL && sym->kind == SYM_VAR) {
                return sym->type;
            }
            return TYPE_INT; // Fallback
        }
        case TESS_EXPR_MEMBER: {
            /* Infer field type when the receiver is a known class instance. */
            tess_class *cls = receiver_class(s, e->as.member.object);
            if (cls != NULL) {
                tess_field *field = class_find_field(cls, e->as.member.name);
                if (field != NULL) {
                    return type_from_name(s, field->type, NULL);
                }
                /* Methods carry a declared return type; NULL means void. */
                tess_method *m = class_find_method(cls, e->as.member.name);
                if (m != NULL) {
                    if (m->ret_type == NULL) return TYPE_NULL;
                    return type_from_name(s, m->ret_type, NULL);
                }
            }
            const char *record_name = record_name_of_expr(s, e->as.member.object);
            tess_record *record = record_decl_find(s, record_name);
            if (record != NULL) {
                for (size_t i = 0; i < record->field_count; i++)
                    if (strcmp(record->fields[i].name, e->as.member.name) == 0)
                        return type_from_name(s, record->fields[i].type, NULL);
            }
            return TYPE_NULL;
        }
        case TESS_EXPR_CALL: {
            /* Native module calls carry the module's declared signature:
             * math functions are all `f64 -> f64`, C header functions keep
             * the return type parsed from the header. */
            if (e->as.call.callee != NULL &&
                e->as.call.callee->kind == TESS_EXPR_MEMBER &&
                e->as.call.callee->as.member.object != NULL &&
                e->as.call.callee->as.member.object->kind == TESS_EXPR_MODULE) {
                const char *mod = module_table_find(
                    &s->modules,
                    e->as.call.callee->as.member.object->as.module);
                if (mod != NULL && strcmp(mod, "math") == 0 &&
                    is_math_function(e->as.call.callee->as.member.name))
                    return TYPE_FLOAT;
                if (mod != NULL) {
                    tess_fn_entry *fn = fn_table_find(
                        &s->fns, mod, e->as.call.callee->as.member.name);
                    if (fn == NULL)
                        fn = fn_table_find(&s->fns, NULL,
                                           e->as.call.callee->as.member.name);
                    if (fn != NULL)
                        return fn->ret_type == NULL
                                   ? TYPE_NULL
                                   : type_from_name(s, fn->ret_type, NULL);
                }
            }
            /* Built-in function calls */
            if (e->as.call.callee != NULL &&
                e->as.call.callee->kind == TESS_EXPR_IDENT) {
                tess_fn_entry *fn = fn_table_find(
                    &s->fns, NULL, e->as.call.callee->as.ident);
                if (fn != NULL)
                    return fn->is_async ? TYPE_POINTER
                        : fn->ret_type == NULL ? TYPE_NULL
                                               : type_from_name(s, fn->ret_type, NULL);
                sym_entry *sym = scope_lookup(s->scope, e->as.call.callee->as.ident);
                if (sym != NULL && sym->kind == SYM_BUILTIN) {
                    const char *name = e->as.call.callee->as.ident;
                    if (strcmp(name, "str") == 0) return TYPE_STR;
                    if (strcmp(name, "int") == 0) return TYPE_INT;
                    if (strcmp(name, "float") == 0) return TYPE_FLOAT;
                    if (strcmp(name, "len") == 0) return TYPE_INT;
                    if (strcmp(name, "input") == 0) return TYPE_STR;
                    if (strcmp(name, "join") == 0) return TYPE_STR;
                    if (strcmp(name, "int_from_str") == 0 ||
                        strcmp(name, "float_from_str") == 0) return TYPE_BOOL;
                    if (strcmp(name, "weak") == 0 || strcmp(name, "strong") == 0) {
                        if (e->as.call.arg_count == 1)
                            return infer_expr_type(s, e->as.call.args[0]);
                        return TYPE_NULL;
                    }
                    if (strcmp(name, "collect") == 0) return TYPE_NULL;
                    if (strcmp(name, "spawn") == 0) return TYPE_POINTER;
                    if (strcmp(name, "channel") == 0) return TYPE_POINTER;
                    if (strcmp(name, "wait") == 0) return TYPE_NULL;
                }
            } else if (e->as.call.callee != NULL &&
                       e->as.call.callee->kind == TESS_EXPR_MEMBER &&
                       e->as.call.callee->as.member.object != NULL) {
                tess_class *cls = receiver_class(
                    s, e->as.call.callee->as.member.object);
                const char *mname = e->as.call.callee->as.member.name;
                const char *chan = channel_type_of_expr(
                    s, e->as.call.callee->as.member.object);
                if (chan != NULL && mname != NULL) {
                    if (strcmp(mname, "recv") == 0) {
                        char element[128];
                        const char *begin = chan + 8;
                        size_t n = strcspn(begin, "]");
                        if (n >= sizeof element) n = sizeof element - 1;
                        memcpy(element, begin, n);
                        element[n] = '\0';
                        return type_from_name(s, element, NULL);
                    }
                    return TYPE_NULL; /* send */
                }
                if (cls != NULL && mname != NULL) {
                    tess_method *m = class_find_method(cls, mname);
                    if (m != NULL && m->ret_type != NULL) {
                        return type_from_name(s, m->ret_type, NULL);
                    }
                } else if (mname != NULL &&
                           infer_expr_type(s, e->as.call.callee->as.member.object) == TYPE_STR) {
                    const str_method_entry *sm = str_method_lookup(mname);
                    if (sm != NULL) return sm->ret;
                }
            }
            return TYPE_NULL;
        }
        case TESS_EXPR_BINARY: {
            /* Determine result type based on operator */
            tess_binary_op op = e->as.binary.op;
            tess_type lhs = infer_expr_type(s, e->as.binary.lhs);
            tess_type rhs = infer_expr_type(s, e->as.binary.rhs);

            if ((op == TESS_BIN_ADD || op == TESS_BIN_SUB) &&
                lhs == TYPE_POINTER && rhs == TYPE_INT) return TYPE_POINTER;
            if (op == TESS_BIN_ADD && rhs == TYPE_POINTER && lhs == TYPE_INT)
                return TYPE_POINTER;
            
            /* Comparison operators always return bool */
            if (op >= TESS_BIN_EQ && op <= TESS_BIN_GE) {
                return TYPE_BOOL;
            }
            
            /* Logical AND/OR */
            if (op == TESS_BIN_AND || op == TESS_BIN_OR) {
                return TYPE_BOOL;
            }
            
            /* String concatenation (only addition, not subtraction) */
            if ((lhs == TYPE_STR || rhs == TYPE_STR) && op == TESS_BIN_ADD) {
                return TYPE_STR;
            }
            
            /* Numeric operations require numeric types */
            if (lhs == TYPE_INT && rhs == TYPE_INT) {
                if (op == TESS_BIN_DIV || op == TESS_BIN_MOD) {
                    return TYPE_INT;
                }
                return TYPE_INT;
            }
            if (lhs == TYPE_FLOAT || rhs == TYPE_FLOAT) {
                return TYPE_FLOAT;
            }
            
            return TYPE_INT; // Default
        }
        case TESS_EXPR_UNARY: {
            if (e->as.unary.op == TESS_UN_AWAIT) {
                const char *task = task_type_of_expr(s, e->as.unary.operand);
                return task != NULL ? type_from_name(s, task, NULL)
                                    : TYPE_NULL;
            }
            if (e->as.unary.op == TESS_UN_ADDRESS) return TYPE_POINTER;
            if (e->as.unary.op == TESS_UN_DEREFERENCE) return TYPE_INT;
            /* Logical NOT always returns bool, regardless of operand type */
            if (e->as.unary.op == TESS_UN_NOT) {
                return TYPE_BOOL;
            }
            /* Negation/bit-not preserve numeric type */
            tess_type operand = infer_expr_type(s, e->as.unary.operand);
            if (operand == TYPE_INT || operand == TYPE_FLOAT) {
                return operand;
            }
            return operand;
        }
        case TESS_EXPR_TERNARY: {
            /* Both branches must have same type */
            tess_type then_type = infer_expr_type(s, e->as.ternary.then_expr);
            tess_type else_type = infer_expr_type(s, e->as.ternary.else_expr);
            if (then_type == else_type) {
                return then_type;
            }
            return TYPE_NULL; // Type mismatch
        }
        default:
            return TYPE_NULL;
    }
}

static bool is_slice_type_name(const char *name) {
    return name != NULL && (strcmp(name, "slice") == 0 ||
        strcmp(name, "terra_slice") == 0 || strncmp(name, "slice[", 6) == 0);
}

static bool expr_is_untrusted_slice(tess_sema *s, tess_expr *e) {
    if (e == NULL) return false;
    if (e->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, e->as.ident);
        return sym != NULL && sym->untrusted_slice;
    }
    if (e->kind == TESS_EXPR_TERNARY)
        return expr_is_untrusted_slice(s, e->as.ternary.then_expr) ||
               expr_is_untrusted_slice(s, e->as.ternary.else_expr);
    if (e->kind == TESS_EXPR_SLICE) {
        tess_expr *source = e->as.slice.object;
        return (source != NULL && infer_expr_type(s, source) == TYPE_POINTER) ||
               expr_is_untrusted_slice(s, source);
    }
    if (e->kind == TESS_EXPR_CALL && e->as.call.callee != NULL) {
        const char *ret_type = NULL;
        bool unsafe_source = false;
        tess_expr *callee = e->as.call.callee;
        if (callee->kind == TESS_EXPR_IDENT) {
            tess_fn_entry *fn = fn_table_find(&s->fns, NULL,
                                              callee->as.ident);
            if (fn != NULL) {
                ret_type = fn->ret_type;
                unsafe_source = fn->external || fn->requires_unsafe;
            }
        } else if (callee->kind == TESS_EXPR_MEMBER) {
            const char *name = callee->as.member.name;
            if (callee->as.member.object != NULL &&
                callee->as.member.object->kind == TESS_EXPR_MODULE) {
                tess_fn_entry *fn = fn_table_find(&s->fns, NULL, name);
                if (fn != NULL) {
                    ret_type = fn->ret_type;
                    unsafe_source = fn->external || fn->requires_unsafe;
                }
            } else {
                tess_class *cls = receiver_class(s, callee->as.member.object);
                tess_method *method = cls != NULL
                    ? class_find_method(cls, name) : NULL;
                if (method != NULL) {
                    ret_type = method->ret_type;
                    unsafe_source = method->requires_unsafe;
                } else if (name != NULL && strcmp(name, "split") == 0) {
                    return false; /* owned runtime allocation */
                }
            }
        }
        if (is_slice_type_name(ret_type) && unsafe_source) return true;
        if (is_slice_type_name(ret_type)) {
            for (size_t i = 0; i < e->as.call.arg_count; i++)
                if (expr_is_stack_slice(s, e->as.call.args[i]) ||
                    expr_is_untrusted_slice(s, e->as.call.args[i]))
                    return true;
        }
    }
    return false;
}

const char* tess_sema_type_name(tess_expr_kind kind, const char *class_name) {
    (void)class_name;
    switch (kind) {
        case TESS_EXPR_INT: return "int";
        case TESS_EXPR_FLOAT: return "float";
        case TESS_EXPR_STRING: return "str";
        case TESS_EXPR_BOOL: return "bool";
        case TESS_EXPR_NULL: return "null";
        default: return "unknown";
    }
}

/* Check if two types are compatible (for assignments and operations) */
static bool types_compatible(tess_type a, tess_type b) {
    if (a == b) return true;
    
    /* int and float are interchangeable in numeric context */
    if ((a == TYPE_INT && b == TYPE_FLOAT) || (a == TYPE_FLOAT && b == TYPE_INT)) {
        return true;
    }
    
    return false;
}

/* Map a Tesseract type name to the internal type, resolving class names. */
static bool is_c_integer_type(const char *name) {
    static const char *const names[] = {
        "int", "i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64",
        "usize", "isize", "c_char", "c_schar", "c_uchar", "c_short",
        "c_ushort", "c_int", "c_uint", "c_long", "c_ulong",
        "c_longlong", "c_ulonglong", "size_t", "ptrdiff_t"
    };
    if (name == NULL) return false;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcmp(name, names[i]) == 0) return true;
    return false;
}

static tess_type type_from_name(tess_sema *s, const char *name,
                                tess_class **out_cls) {
    if (out_cls != NULL) *out_cls = NULL;
    if (name == NULL) return TYPE_INT; /* legacy default for untyped params */
    if (strncmp(name, "volatile ", 9) == 0) name += 9;
    if (strncmp(name, "atomic[", 7) == 0) return TYPE_INT;
    if (strncmp(name, "channel[", 8) == 0) return TYPE_POINTER;
    if (strchr(name, '*') != NULL) return TYPE_POINTER;
    if (strchr(name, '[') != NULL) return TYPE_SLICE;
    char base_name[128];
    size_t base_len = strcspn(name, "*[");
    if (base_len < sizeof base_name && name[base_len] != '\0') {
        memcpy(base_name, name, base_len); base_name[base_len] = '\0';
        name = base_name;
    }

    if (is_c_integer_type(name)) return TYPE_INT;
    if (strcmp(name, "float") == 0 || strcmp(name, "f64") == 0 ||
        strcmp(name, "f32") == 0) return TYPE_FLOAT;
    if (strcmp(name, "c_float") == 0 || strcmp(name, "c_double") == 0)
        return TYPE_FLOAT;
    if (strcmp(name, "str") == 0 || strcmp(name, "string") == 0) return TYPE_STR;
    if (strcmp(name, "slice") == 0 || strcmp(name, "terra_slice") == 0) return TYPE_SLICE;
    if (strcmp(name, "bool") == 0 || strcmp(name, "boolean") == 0) return TYPE_BOOL;
    if (strcmp(name, "c_bool") == 0) return TYPE_BOOL;
    if (strcmp(name, "ptr") == 0) return TYPE_POINTER;
    if (strcmp(name, "null") == 0 || strcmp(name, "None") == 0 ||
        strcmp(name, "void") == 0 ||
        strcmp(name, "c_void") == 0) return TYPE_NULL;

    sym_entry *sym = scope_lookup(s->scope, name);
    if (sym != NULL && sym->kind == SYM_CLASS) {
        if (out_cls != NULL) *out_cls = sym->as.cls;
        return TYPE_CLASS;
    }
    for (size_t i = 0; i < s->program->count; i++) {
        tess_stmt *st = s->program->items[i];
        if (st && st->kind == TESS_STMT_RECORD && st->as.record_decl &&
            strcmp(st->as.record_decl->name, name) == 0) return TYPE_RECORD;
    }
    return TYPE_NULL;
}

static bool type_name_known(tess_sema *s, const char *name) {
    if (name == NULL) return false;
    if (strncmp(name, "volatile ", 9) == 0) name += 9;
    char base_name[128];
    size_t base_len = strcspn(name, "*[");
    if (base_len < sizeof base_name && name[base_len] != '\0') {
        memcpy(base_name, name, base_len); base_name[base_len] = '\0';
        name = base_name;
    }
    if (is_c_integer_type(name) ||
        strcmp(name, "float") == 0 || strcmp(name, "f64") == 0 ||
        strcmp(name, "f32") == 0 ||
        strcmp(name, "c_float") == 0 || strcmp(name, "c_double") == 0 ||
        strcmp(name, "str") == 0 || strcmp(name, "string") == 0 ||
        strcmp(name, "slice") == 0 || strcmp(name, "terra_slice") == 0 ||
        strcmp(name, "atomic") == 0 || strcmp(name, "channel") == 0 ||
        strcmp(name, "bool") == 0 || strcmp(name, "boolean") == 0 ||
        strcmp(name, "null") == 0 || strcmp(name, "None") == 0 ||
        strcmp(name, "ptr") == 0 || strcmp(name, "c_void") == 0 ||
        strcmp(name, "c_bool") == 0) {
        return true;
    }
    for (size_t i = 0; i < s->program->count; i++) {
        tess_stmt *st = s->program->items[i];
        if (st && st->kind == TESS_STMT_RECORD && st->as.record_decl &&
            strcmp(st->as.record_decl->name, name) == 0) return true;
    }
    sym_entry *sym = scope_lookup(s->scope, name);
    return sym != NULL && sym->kind == SYM_CLASS;
}

static tess_field *class_find_field(tess_class *cls, const char *name) {
    if (cls == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < cls->field_count; i++) {
        if (strcmp(cls->fields[i].name, name) == 0) return &cls->fields[i];
    }
    return NULL;
}

static tess_method *class_find_method(tess_class *cls, const char *name) {
    if (cls == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < cls->method_count; i++) {
        if (strcmp(cls->methods[i].name, name) == 0) return &cls->methods[i];
    }
    return NULL;
}

static tess_class *class_from_construction(tess_sema *s, tess_expr *value);

/* Resolve the concrete class for variables, calls, and nested class fields. */
static tess_class *receiver_class(tess_sema *s, tess_expr *obj) {
    if (obj == NULL) return NULL;
    if (obj->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, obj->as.ident);
        if (sym == NULL) return NULL;
        if (sym->kind == SYM_CLASS) return sym->as.cls;
        if (sym->kind == SYM_VAR && sym->type == TYPE_CLASS) return sym->as.cls;
    }
    if (obj->kind == TESS_EXPR_CALL)
        return class_from_construction(s, obj);
    if (obj->kind == TESS_EXPR_MEMBER) {
        tess_class *owner = receiver_class(s, obj->as.member.object);
        const char *field_type = NULL;
        if (owner != NULL) {
            tess_field *field = class_find_field(owner, obj->as.member.name);
            if (field != NULL) field_type = field->type;
        } else {
            tess_record *record = record_decl_find(
                s, record_name_of_expr(s, obj->as.member.object));
            if (record != NULL) for (size_t i = 0; i < record->field_count; i++)
                if (strcmp(record->fields[i].name, obj->as.member.name) == 0)
                    field_type = record->fields[i].type;
        }
        if (field_type != NULL) {
            tess_class *field_cls = NULL;
            if (type_from_name(s, field_type, &field_cls) == TYPE_CLASS)
                return field_cls;
        }
        if (owner == NULL) return NULL;
        tess_method *method = class_find_method(owner, obj->as.member.name);
        if (method != NULL && method->ret_type != NULL) {
            tess_class *return_cls = NULL;
            if (type_from_name(s, method->ret_type, &return_cls) == TYPE_CLASS)
                return return_cls;
        }
    }
    return NULL;
}

/* If `value` constructs an instance (Class.new / Class.init(...)), return the
 * class, so assign-to-declare can remember the variable's type. */
static tess_class *class_from_construction(tess_sema *s, tess_expr *value) {
    if (value == NULL) return NULL;
    /* Functions and methods may also produce class instances; remember the
     * concrete class so member access and method dispatch keep working on the
     * result variable. */
    if (value->kind == TESS_EXPR_CALL && value->as.call.callee != NULL) {
        const char *ret = NULL;
        if (value->as.call.callee->kind == TESS_EXPR_IDENT) {
            tess_fn_entry *fn = fn_table_find(
                &s->fns, NULL, value->as.call.callee->as.ident);
            if (fn != NULL) ret = fn->ret_type;
        } else if (value->as.call.callee->kind == TESS_EXPR_MEMBER &&
                   value->as.call.callee->as.member.object != NULL) {
            tess_class *owner = receiver_class(
                s, value->as.call.callee->as.member.object);
            const char *mname = value->as.call.callee->as.member.name;
            if (owner != NULL && mname != NULL) {
                tess_method *m = class_find_method(owner, mname);
                if (m != NULL) ret = m->ret_type;
            }
        }
        if (ret != NULL) {
            tess_class *ret_cls = NULL;
            if (type_from_name(s, ret, &ret_cls) == TYPE_CLASS)
                return ret_cls;
        }
    }
    tess_expr *member = NULL;
    if (value->kind == TESS_EXPR_CALL &&
        value->as.call.callee != NULL &&
        value->as.call.callee->kind == TESS_EXPR_MEMBER) {
        member = value->as.call.callee;
    } else if (value->kind == TESS_EXPR_MEMBER) {
        member = value;
    }
    if (member == NULL) return NULL;
    if (member->as.member.name == NULL) return NULL;
    if (strcmp(member->as.member.name, "new") != 0 &&
        strcmp(member->as.member.name, "init") != 0) {
        return NULL;
    }
    tess_expr *obj = member->as.member.object;
    if (obj == NULL || obj->kind != TESS_EXPR_IDENT) return NULL;
    sym_entry *sym = scope_lookup(s->scope, obj->as.ident);
    if (sym != NULL && sym->kind == SYM_CLASS) return sym->as.cls;
    return NULL;
}

static bool can_assign(tess_type target, tess_type value) {
    if (target == value) return true;
    if ((target == TYPE_INT && value == TYPE_FLOAT) ||
        (target == TYPE_FLOAT && value == TYPE_INT)) {
        return true;
    }
    /* null is assignable to reference-like types */
    if (value == TYPE_NULL &&
        (target == TYPE_CLASS || target == TYPE_STR || target == TYPE_POINTER)) {
        return true;
    }
    return false;
}

static const char *type_label(tess_type t) {
    switch (t) {
        case TYPE_INT: return "int";
        case TYPE_FLOAT: return "float";
        case TYPE_STR: return "str";
        case TYPE_BOOL: return "bool";
        case TYPE_NULL: return "null";
        case TYPE_POINTER: return "pointer";
        case TYPE_SLICE: return "slice";
        case TYPE_RECORD: return "record";
        case TYPE_CLASS: return "class";
    }
    return "unknown";
}

/* Concrete conversion the reader can paste when two types do not match. */
static const char *conversion_hint(tess_type from, tess_type to) {
    if (from == TYPE_STR && to == TYPE_INT) return "convert with `int(value)`";
    if (from == TYPE_STR && to == TYPE_FLOAT) return "convert with `float(value)`";
    if (from == TYPE_INT && to == TYPE_FLOAT) return "convert with `float(value)`";
    if (from == TYPE_FLOAT && to == TYPE_INT) return "convert with `int(value)`";
    if ((from == TYPE_INT || from == TYPE_FLOAT || from == TYPE_BOOL) &&
        to == TYPE_STR)
        return "convert with `str(value)`";
    return NULL;
}

/* Context-specific explanation for a type mismatch, used by --why. */
static void format_conversion_why(char *buf, size_t cap, tess_type from,
                                  tess_type to) {
    const char *hint = conversion_hint(from, to);
    if (hint == NULL) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, cap,
             "The value has type %s but the target expects %s. Terra never "
             "converts between types silently: the conversion must be written "
             "out, so the possible failure stays visible where it happens. "
             "%c%s (it traps on invalid input), or use the checked "
             "`int_from_str`/`float_from_str` variants.",
             type_label(from), type_label(to),
             hint[0] >= 'a' && hint[0] <= 'z' ? hint[0] - 'a' + 'A' : hint[0],
             hint + 1);
}

/* Validate a method call's arity and argument types. */
static bool check_method_args(tess_sema *s, tess_expr *call,
                              tess_class *cls, tess_method *method,
                              const char *method_name, size_t argc) {
    if (s->safe_mode && s->unsafe_depth == 0) {
        for (size_t i = 0; i < argc; i++)
            if (expr_is_untrusted_slice(s, call->as.call.args[i])) {
                report(s, call->start, call->end,
                       "slice came from an unchecked boundary; pass it inside `unsafe { ... }` in `--safe`");
                return false;
            }
    }
    if (s->safe_mode && method->requires_unsafe && s->unsafe_depth == 0) {
        report(s, call->start, call->end,
               "method contains unchecked operations; call it inside `unsafe { ... }` in `--safe`");
        return false;
    }
    size_t expected = method->param_count;
    if (argc != expected) {
        char msg[256];
        snprintf(msg, sizeof msg,
                 "method `%s` expects %zu argument%s, got %zu",
                 method_name, expected, expected == 1 ? "" : "s", argc);
        report(s, call->start, call->end, msg);
        return false;
    }
    for (size_t i = 0; i < argc; i++) {
        tess_type want = type_from_name(s, method->params[i].type, NULL);
        tess_type got = infer_expr_type(s, call->as.call.args[i]);
        if (want != TYPE_NULL && !can_assign(want, got)) {
            char msg[256];
            snprintf(msg, sizeof msg,
                     "argument %zu of `%s.%s` has type %s, expected %s",
                     i + 1, cls->name, method_name,
                     type_label(got), type_label(want));
            report(s, call->as.call.args[i]->start,
                   call->as.call.args[i]->end, msg);
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * lvalue check (assignment target must be ident or member access)
 * ------------------------------------------------------------------------- */

static bool is_lvalue(tess_expr *e) {
    return e != NULL && (e->kind == TESS_EXPR_IDENT ||
                         e->kind == TESS_EXPR_MEMBER || e->kind == TESS_EXPR_INDEX ||
                         (e->kind == TESS_EXPR_UNARY && e->as.unary.op == TESS_UN_DEREFERENCE));
}

/* True when an expression can initialize a file-scope constant: literals and
 * operators over them, with no calls or variable reads. */
static bool expr_is_constant(tess_expr *e) {
    if (e == NULL) return false;
    switch (e->kind) {
        case TESS_EXPR_INT:
        case TESS_EXPR_FLOAT:
        case TESS_EXPR_STRING:
        case TESS_EXPR_BOOL:
        case TESS_EXPR_NULL:
            return true;
        case TESS_EXPR_UNARY:
            return expr_is_constant(e->as.unary.operand);
        case TESS_EXPR_BINARY:
            /* String `+` lowers to a runtime concat() call, which is not a C
             * constant expression. */
            if (e->as.binary.op == TESS_BIN_ADD &&
                ((e->as.binary.lhs != NULL &&
                  e->as.binary.lhs->kind == TESS_EXPR_STRING) ||
                 (e->as.binary.rhs != NULL &&
                  e->as.binary.rhs->kind == TESS_EXPR_STRING)))
                return false;
            return expr_is_constant(e->as.binary.lhs) &&
                   expr_is_constant(e->as.binary.rhs);
        case TESS_EXPR_TERNARY:
            return expr_is_constant(e->as.ternary.cond) &&
                   expr_is_constant(e->as.ternary.then_expr) &&
                   expr_is_constant(e->as.ternary.else_expr);
        default:
            return false;
    }
}

/* True for an integer expression that provably evaluates to zero at
 * compile time: a literal 0, optionally negated. */
static bool is_constant_zero_int(const tess_expr *e) {
    if (e == NULL) return false;
    if (e->kind == TESS_EXPR_INT) return e->as.int_value == 0;
    if (e->kind == TESS_EXPR_UNARY && e->as.unary.op == TESS_UN_NEG)
        return is_constant_zero_int(e->as.unary.operand);
    return false;
}

/* Evaluate an integer expression at compile time. Returns false when the
 * expression is not a constant or when evaluating it would overflow, so the
 * caller can defer to runtime behavior instead of rejecting valid code. */
static bool eval_const_int(const tess_expr *e, int64_t *out) {
    if (e == NULL || out == NULL) return false;
    int64_t a = 0, b = 0, r = 0;
    switch (e->kind) {
        case TESS_EXPR_INT:
            *out = e->as.int_value;
            return true;
        case TESS_EXPR_UNARY:
            if (!eval_const_int(e->as.unary.operand, &a)) return false;
            switch (e->as.unary.op) {
                case TESS_UN_POS: *out = a; return true;
                case TESS_UN_NEG:
                    if (a == INT64_MIN) return false;
                    *out = -a;
                    return true;
                case TESS_UN_BIT_NOT: *out = ~a; return true;
                default: return false;
            }
        case TESS_EXPR_BINARY:
            if (!eval_const_int(e->as.binary.lhs, &a) ||
                !eval_const_int(e->as.binary.rhs, &b)) return false;
            switch (e->as.binary.op) {
                case TESS_BIN_ADD:
                    if (__builtin_add_overflow(a, b, &r)) return false;
                    break;
                case TESS_BIN_SUB:
                    if (__builtin_sub_overflow(a, b, &r)) return false;
                    break;
                case TESS_BIN_MUL:
                    if (__builtin_mul_overflow(a, b, &r)) return false;
                    break;
                case TESS_BIN_DIV:
                    if (b == 0 || (a == INT64_MIN && b == -1)) return false;
                    r = a / b;
                    break;
                case TESS_BIN_MOD:
                    if (b == 0 || (a == INT64_MIN && b == -1)) return false;
                    r = a % b;
                    break;
                case TESS_BIN_SHL:
                    if (b < 0 || b >= 64) return false;
                    if (a < 0 || (b != 0 && a > (INT64_MAX >> b))) return false;
                    r = (int64_t)((uint64_t)a << b);
                    break;
                case TESS_BIN_SHR:
                    if (b < 0 || b >= 64) return false;
                    r = a >> b;
                    break;
                case TESS_BIN_BIT_OR: r = a | b; break;
                case TESS_BIN_BIT_XOR: r = a ^ b; break;
                case TESS_BIN_BIT_AND: r = a & b; break;
                default: return false;
            }
            *out = r;
            return true;
        default:
            return false;
    }
}

/* -------------------------------------------------------------------------
 * Expression checker with type checking
 * ------------------------------------------------------------------------- */

static bool check_c_module_member(tess_sema *s, tess_expr *e) {
    if (e == NULL || e->kind != TESS_EXPR_MEMBER || e->as.member.object == NULL ||
        e->as.member.object->kind != TESS_EXPR_MODULE) return true;
    const char *mtarget = module_table_find(&s->modules, e->as.member.object->as.module);
    if (mtarget == NULL || (strcmp(mtarget, "c") != 0 && strcmp(mtarget, "std") != 0 &&
        strcmp(mtarget, "libc") != 0)) return true;
    const char *name = e->as.member.name ? e->as.member.name : "";
    if (fn_table_find(&s->fns, NULL, name) != NULL) return true;
    char msg[256];
    snprintf(msg, sizeof msg, "unknown member `%s` of C module (declare it with `extern fn`)", name);
    report_hint(s, e->start, e->end, "E1006", msg, suggest_c_function(s, name));
    return false;
}

/* Declared atomic[T] type of an expression, if it is an atomic value. */
static const char *atomic_type_of_expr(tess_sema *s, tess_expr *e) {
    if (s == NULL || e == NULL) return NULL;
    if (e->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, e->as.ident);
        return sym != NULL ? sym->atomic_type : NULL;
    }
    if (e->kind == TESS_EXPR_MEMBER) {
        tess_class *cls = receiver_class(s, e->as.member.object);
        tess_field *field = cls != NULL
            ? class_find_field(cls, e->as.member.name) : NULL;
        if (field != NULL && field->type != NULL &&
            strncmp(field->type, "atomic[", 7) == 0)
            return field->type;
    }
    return NULL;
}

/* Element type T of a `task[T]` expression (a task variable or a call to an
 * async function), or NULL. */
static const char *task_type_of_expr(tess_sema *s, tess_expr *e) {
    if (s == NULL || e == NULL) return NULL;
    if (e->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, e->as.ident);
        return sym != NULL ? sym->task_type : NULL;
    }
    if (e->kind == TESS_EXPR_CALL && e->as.call.callee != NULL &&
        e->as.call.callee->kind == TESS_EXPR_IDENT) {
        tess_fn_entry *fn = fn_table_find(&s->fns, NULL,
                                          e->as.call.callee->as.ident);
        if (fn != NULL && fn->is_async)
            return fn->ret_type != NULL ? fn->ret_type : "null";
    }
    return NULL;
}

/* Declared channel[T] type of an expression, if it is a channel. */
static const char *channel_type_of_expr(tess_sema *s, tess_expr *e) {
    if (s == NULL || e == NULL) return NULL;
    if (e->kind == TESS_EXPR_IDENT) {
        sym_entry *sym = scope_lookup(s->scope, e->as.ident);
        return sym != NULL ? sym->channel_type : NULL;
    }
    if (e->kind == TESS_EXPR_MEMBER) {
        tess_class *cls = receiver_class(s, e->as.member.object);
        tess_field *field = cls != NULL
            ? class_find_field(cls, e->as.member.name) : NULL;
        if (field != NULL && field->type != NULL &&
            strncmp(field->type, "channel[", 8) == 0)
            return field->type;
    }
    return NULL;
}

static bool check_expr(tess_sema *s, tess_expr *e) {
    if (s->failed || e == NULL) return !s->failed;

    switch (e->kind) {
        /* Literals are always valid. */
        case TESS_EXPR_INT:
        case TESS_EXPR_FLOAT:
        case TESS_EXPR_STRING:
        case TESS_EXPR_BOOL:
        case TESS_EXPR_NULL:
            return true;

        case TESS_EXPR_IDENT: {
            sym_entry *sym = scope_lookup(s->scope, e->as.ident);
            if (sym == NULL && fn_table_find(&s->fns, NULL,
                                              e->as.ident) != NULL)
                return true;
            if (sym == NULL) {
                char msg[256];
                snprintf(msg, sizeof msg, "undefined name `%s`", e->as.ident);
                report_suggestion(s, e->start, e->end, "E1001", msg,
                                  suggest_scope_name(s, e->as.ident));
                return false;
            }
            sym->used = true;
            return true;
        }

        case TESS_EXPR_MODULE: {
            /* @module — resolve it, importing a matching C header lazily. */
            if (e->as.module == NULL) return true;
            if (!ensure_module(s, e->as.module, e->start, e->end))
                return false;
            return true;
        }

        case TESS_EXPR_MEMBER: {
            tess_expr *obj = e->as.member.object;
            if (obj != NULL && obj->kind == TESS_EXPR_MODULE) {
                if (!ensure_module(s, obj->as.module, obj->start, obj->end))
                    return false;
                return true;
            }
            const char *member = e->as.member.name;
            if (member == NULL) {
                report(s, e->start, e->end, "invalid member access");
                return false;
            }
            if (obj == NULL) {
                report(s, e->start, e->end, "invalid member access");
                return false;
            }
            if (!check_expr(s, obj)) return false;
            if (s->safe_mode && infer_expr_type(s, obj) == TYPE_POINTER &&
                s->unsafe_depth == 0) {
                report(s, e->start, e->end,
                       "raw pointer member access is unchecked in `--safe`; put it inside `unsafe { ... }`");
                return false;
            }

            /* If the object is a known class, validate the member exists. */
            if (obj->kind == TESS_EXPR_IDENT) {
                tess_class *cls = receiver_class(s, obj);
                if (cls != NULL) {
                    tess_field *field = class_find_field(cls, member);
                    tess_method *method = class_find_method(cls, member);
                    if (method != NULL && s->safe_mode &&
                        method->requires_unsafe && s->unsafe_depth == 0) {
                        report(s, e->start, e->end,
                               "method contains unchecked operations; access it inside `unsafe { ... }` in `--safe`");
                        return false;
                    }
                    bool pseudo = strcmp(member, "new") == 0 ||
                                  strcmp(member, "init") == 0;
                    sym_entry *objsym = scope_lookup(s->scope, obj->as.ident);
                    if (objsym != NULL && objsym->kind == SYM_CLASS && !pseudo) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "cannot access `%s` through the class name; create an instance first",
                                 member);
                        report(s, e->start, e->end, msg);
                        return false;
                    }
                    if (field == NULL && method == NULL && !pseudo) {
                        char msg[256];
                        uint32_t fix_start, fix_end;
                        member_name_span(e, &fix_start, &fix_end);
                        snprintf(msg, sizeof msg,
                                 "class `%s` has no member `%s`",
                                 cls->name, member);
                        report_with_hint(s, e->start, e->end, true, fix_start,
                                         fix_end, "E1003", msg,
                                         suggest_member(cls, member));
                        return false;
                    }
                    if (method != NULL && field == NULL &&
                        method->param_count > 0) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "method `%s.%s` requires %zu argument%s",
                                 cls->name, member, method->param_count,
                                 method->param_count == 1 ? "" : "s");
                        report(s, e->start, e->end, msg);
                        return false;
                    }
                }
            }
            const char *record_name = record_name_of_expr(s, obj);
            tess_record *record = record_decl_find(s, record_name);
            if (record != NULL) {
                bool found = false;
                for (size_t i = 0; i < record->field_count; i++)
                    if (strcmp(record->fields[i].name, member) == 0) found = true;
                if (!found) {
                    suggest_best hint = { member, NULL, SIZE_MAX };
                    for (size_t i = 0; i < record->field_count; i++)
                        suggest_try(&hint, record->fields[i].name);
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "struct or union `%s` has no field `%s`",
                             record->name, member);
                    report_hint(s, e->start, e->end, NULL, msg, hint.best);
                    return false;
                }
            }
            return true;
        }

        case TESS_EXPR_INDEX: {
            if (!check_expr(s, e->as.index.object) ||
                !check_expr(s, e->as.index.index)) return false;
            if (s->safe_mode && s->unsafe_depth == 0 &&
                expr_is_untrusted_slice(s, e->as.index.object)) {
                report(s, e->start, e->end,
                       "slice came from an unchecked boundary; index it inside `unsafe { ... }` in `--safe`");
                return false;
            }
            if (infer_expr_type(s, e->as.index.index) != TYPE_INT) {
                report(s, e->as.index.index->start, e->as.index.index->end,
                       "array and pointer index must be an integer");
                return false;
            }
            tess_type object_type = infer_expr_type(s, e->as.index.object);
            if (object_type != TYPE_SLICE && object_type != TYPE_POINTER &&
                object_type != TYPE_STR) {
                report(s, e->start, e->end,
                       "indexing requires an array, slice, string, or pointer");
                return false;
            }
            if (s->safe_mode && object_type == TYPE_POINTER &&
                s->unsafe_depth == 0) {
                report(s, e->start, e->end,
                       "raw pointer indexing is unchecked in `--safe`; put it inside `unsafe { ... }`");
                return false;
            }
            return true;
        }
        case TESS_EXPR_ARRAY:
            for (size_t i = 0; i < e->as.array.count; i++) {
                if (!check_expr(s, e->as.array.items[i])) return false;
                if (i > 0) {
                    tess_type first = infer_expr_type(s, e->as.array.items[0]);
                    tess_type current = infer_expr_type(s, e->as.array.items[i]);
                    if (!types_compatible(first, current)) {
                        report(s, e->as.array.items[i]->start,
                               e->as.array.items[i]->end,
                               "array literal elements must have compatible types");
                        return false;
                    }
                }
            }
            return true;
        case TESS_EXPR_SLICE: {
            if (!check_expr(s, e->as.slice.object)) return false;
            if (s->safe_mode && s->unsafe_depth == 0 &&
                expr_is_untrusted_slice(s, e->as.slice.object)) {
                report(s, e->start, e->end,
                       "slice came from an unchecked boundary; slice it inside `unsafe { ... }` in `--safe`");
                return false;
            }
            if (e->as.slice.start != NULL) {
                if (!check_expr(s, e->as.slice.start)) return false;
                if (infer_expr_type(s, e->as.slice.start) != TYPE_INT) {
                    report(s, e->as.slice.start->start, e->as.slice.start->end,
                           "slice bounds must be integers");
                    return false;
                }
            }
            if (e->as.slice.end != NULL) {
                if (!check_expr(s, e->as.slice.end)) return false;
                if (infer_expr_type(s, e->as.slice.end) != TYPE_INT) {
                    report(s, e->as.slice.end->start, e->as.slice.end->end,
                           "slice bounds must be integers");
                    return false;
                }
            }
            tess_type object_type = infer_expr_type(s, e->as.slice.object);
            if (object_type != TYPE_SLICE && object_type != TYPE_POINTER) {
                report(s, e->start, e->end,
                       "slicing requires an array, slice, or pointer");
                return false;
            }
            if (s->safe_mode && object_type == TYPE_POINTER &&
                s->unsafe_depth == 0) {
                report(s, e->start, e->end,
                       "raw pointer slicing has no known length in `--safe`; put it inside `unsafe { ... }`");
                return false;
            }
            return true;
        }
        case TESS_EXPR_RECORD_INIT: {
            tess_record *record = NULL;
            for (size_t i = 0; i < s->program->count; i++) {
                tess_stmt *st = s->program->items[i];
                if (st && st->kind == TESS_STMT_RECORD && st->as.record_decl &&
                    strcmp(st->as.record_decl->name, e->as.record_init.type_name) == 0) {
                    record = st->as.record_decl; break;
                }
            }
            if (record == NULL) {
                char msg[256];
                snprintf(msg, sizeof msg,
                         "record initializer names an unknown struct or union `%s`",
                         e->as.record_init.type_name
                             ? e->as.record_init.type_name : "?");
                report_hint(s, e->start, e->end, NULL, msg,
                            suggest_type(s, e->as.record_init.type_name));
                return false;
            }
            if (record->is_union && e->as.record_init.count > 1) {
                report(s, e->start, e->end, "union initializer may initialize only one field");
                return false;
            }
            for (size_t i = 0; i < e->as.record_init.count; i++) {
                tess_field *field = NULL;
                for (size_t j = 0; j < record->field_count; j++)
                    if (strcmp(record->fields[j].name, e->as.record_init.names[i]) == 0)
                        field = &record->fields[j];
                if (field == NULL) {
                    suggest_best hint = {
                        e->as.record_init.names[i], NULL, SIZE_MAX
                    };
                    for (size_t j = 0; j < record->field_count; j++)
                        suggest_try(&hint, record->fields[j].name);
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "initializer names an unknown field `%s` of `%s`",
                             e->as.record_init.names[i], record->name);
                    report_hint(s, e->start, e->end, NULL, msg, hint.best);
                    return false;
                }
                for (size_t j = 0; j < i; j++) {
                    if (strcmp(e->as.record_init.names[i],
                               e->as.record_init.names[j]) == 0) {
                        report(s, e->start, e->end,
                               "record field appears more than once in initializer");
                        return false;
                    }
                }
                if (!check_expr(s, e->as.record_init.values[i])) return false;
                tess_type want = type_from_name(s, field->type, NULL);
                tess_type got = infer_expr_type(s, e->as.record_init.values[i]);
                if (!can_assign(want, got) && got != TYPE_NULL) {
                    report(s, e->start, e->end, "record field initializer has incompatible type");
                    return false;
                }
            }
            return true;
        }

        case TESS_EXPR_CALL: {
            tess_expr *callee = e->as.call.callee;
            size_t argc = e->as.call.arg_count;

            if (callee == NULL) {
                report(s, e->start, e->end, "invalid function call");
                return false;
            }
            if (argc > 0 && e->as.call.args == NULL) {
                report(s, e->start, e->end, "invalid argument list");
                return false;
            }
            if (!check_fn_call(s, callee, argc, e->as.call.args))
                return false;

            /* Check arity for known builtins and validate argument types */
            if (callee->kind == TESS_EXPR_IDENT) {
                sym_entry *sym = scope_lookup(s->scope, callee->as.ident);
                if (sym != NULL && sym->kind == SYM_BUILTIN) {
                    int expected = sym->as.builtin.arity;
                    
                    if (!sym->as.builtin.variadic && argc != (size_t)expected) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "`%s` expects exactly %d argument%s, got %zu",
                                 callee->as.ident, expected,
                                 expected == 1 ? "" : "s", argc);
                        report(s, e->start, e->end, msg);
                        return false;
                    }
                    
                    /* Type checking for built-in arguments */
                    const char *builtin_name = callee->as.ident;
                    if (strcmp(builtin_name, "spawn") == 0) {
                        if (argc < 1 || e->as.call.args[0] == NULL ||
                            e->as.call.args[0]->kind != TESS_EXPR_IDENT) {
                            report(s, e->start, e->end,
                                   "`spawn` expects a function name as its first argument");
                            return false;
                        }
                        if (fn_table_find(&s->fns, NULL,
                                          e->as.call.args[0]->as.ident) == NULL) {
                            char msg[256];
                            snprintf(msg, sizeof msg,
                                     "`spawn` target `%s` is not a known function",
                                     e->as.call.args[0]->as.ident);
                            report(s, e->as.call.args[0]->start,
                                   e->as.call.args[0]->end, msg);
                            return false;
                        }
                        if (!check_fn_call(s, e->as.call.args[0], argc - 1,
                                           e->as.call.args + 1))
                            return false;
                    }
                    bool output_builtin =
                        strcmp(builtin_name, "put") == 0 ||
                        strcmp(builtin_name, "print") == 0 ||
                        strcmp(builtin_name, "putln") == 0;
                    for (size_t i = 0; i < argc; i++) {
                        tess_expr *arg = e->as.call.args[i];
                        if (arg == NULL) continue;
                        tess_type arg_type = infer_expr_type(s, arg);
                        bool arg_class = arg_type == TYPE_CLASS ||
                            receiver_class(s, arg) != NULL ||
                            class_from_construction(s, arg) != NULL;
                        bool arg_record = arg_type == TYPE_RECORD ||
                            record_name_of_expr(s, arg) != NULL;
                        if (output_builtin) {
                            if (arg_class) {
                                char msg[256];
                                snprintf(msg, sizeof msg,
                                         "cannot print a class instance (`%s`)",
                                         builtin_name);
                                report(s, arg->start, arg->end, msg);
                                return false;
                            }
                            if (arg_type == TYPE_SLICE) {
                                report(s, arg->start, arg->end,
                                       "cannot print an array or slice value");
                                return false;
                            }
                            if (arg_type == TYPE_POINTER) {
                                report(s, arg->start, arg->end,
                                       "cannot print a pointer value");
                                return false;
                            }
                            if (arg_record) {
                                report(s, arg->start, arg->end,
                                       "cannot print a struct or union value");
                                return false;
                            }
                        } else if (strcmp(builtin_name, "len") == 0) {
                            if (arg_type != TYPE_STR && arg_type != TYPE_SLICE) {
                                report(s, arg->start, arg->end,
                                       "`len` expects a string, array, or slice");
                                return false;
                            }
                        } else if (strcmp(builtin_name, "str") == 0) {
                            if (arg_type != TYPE_STR && arg_type != TYPE_INT &&
                                arg_type != TYPE_FLOAT && arg_type != TYPE_BOOL) {
                                report(s, arg->start, arg->end,
                                       "`str` expects an integer, float, bool, or string");
                                return false;
                            }
                        } else if (strcmp(builtin_name, "int") == 0 ||
                                   strcmp(builtin_name, "float") == 0) {
                            if (arg_type != TYPE_STR && arg_type != TYPE_INT &&
                                arg_type != TYPE_FLOAT && arg_type != TYPE_BOOL) {
                                char msg[256];
                                snprintf(msg, sizeof msg,
                                         "`%s` expects a number or string",
                                         builtin_name);
                                report(s, arg->start, arg->end, msg);
                                return false;
                            }
                        } else if (strcmp(builtin_name, "assert") == 0) {
                            if (arg_type == TYPE_STR || arg_type == TYPE_SLICE ||
                                arg_type == TYPE_POINTER || arg_class ||
                                arg_record) {
                                report(s, arg->start, arg->end,
                                       "`assert` expects a scalar condition");
                                return false;
                            }
                        } else if (strcmp(builtin_name, "join") == 0) {
                            if (!i && arg_type != TYPE_SLICE) {
                                report(s, arg->start, arg->end,
                                       "`join` expects a slice of strings as its first argument");
                                return false;
                            }
                            if (i && arg_type != TYPE_STR) {
                                report(s, arg->start, arg->end,
                                       "`join` expects a string separator as its second argument");
                                return false;
                            }
                        } else if (strcmp(builtin_name, "secure_zero") == 0) {
                            const char *array_type = array_type_of_expr(s, arg);
                            if (arg_type != TYPE_SLICE || array_type == NULL ||
                                strcmp(array_type, "slice[u8]") != 0) {
                                report(s, arg->start, arg->end,
                                       "`secure_zero` expects a slice of u8 bytes");
                                return false;
                            }
                            if (s->safe_mode && expr_is_untrusted_slice(s, arg) &&
                                s->unsafe_depth == 0) {
                                report(s, arg->start, arg->end,
                                       "secure_zero on an untrusted slice requires an unsafe block");
                                return false;
                            }
                        } else if (strcmp(builtin_name, "int_from_str") == 0 ||
                                   strcmp(builtin_name, "float_from_str") == 0) {
                            if (!i && arg_type != TYPE_STR) {
                                char msg[256];
                                snprintf(msg, sizeof msg,
                                         "`%s` expects a string as its first argument",
                                         builtin_name);
                                report(s, arg->start, arg->end, msg);
                                return false;
                            }
                            if (i && arg_type != TYPE_POINTER) {
                                report(s, arg->start, arg->end,
                                       "`int_from_str`/`float_from_str` expect an out-pointer as their second argument");
                                return false;
                            }
                        }
                    }
                }
                if (sym == NULL && fn_table_find(&s->fns, NULL,
                                                  callee->as.ident) == NULL) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "undefined function `%s`",
                             callee->as.ident);
                    report_suggestion(s, callee->start, callee->end, "E1002", msg,
                                      suggest_callable(s, callee->as.ident));
                    return false;
                }
            } else if (callee->kind == TESS_EXPR_MEMBER &&
                       callee->as.member.object != NULL &&
                       callee->as.member.object->kind == TESS_EXPR_MODULE) {
                const char *mod = callee->as.member.object->as.module;
                const char *alias_target = module_table_find(&s->modules, mod);
                if (alias_target == NULL) {
                    if (!check_expr(s, callee->as.member.object)) return false;
                } else {
                    tess_fn_entry *fn = fn_table_find(&s->fns, alias_target,
                                                       callee->as.member.name);
                    (void)fn;
                }
            }

            /* Check module members as call targets without treating the
             * module expression as a runtime value. */
            bool module_call = callee->kind == TESS_EXPR_MEMBER &&
                callee->as.member.object != NULL &&
                callee->as.member.object->kind == TESS_EXPR_MODULE;
            if (module_call) {
                if (!check_expr(s, callee)) return false;
                const char *mtarget = module_table_find(
                    &s->modules, callee->as.member.object->as.module);
                if (mtarget != NULL && strcmp(mtarget, "math") == 0 &&
                    !is_math_function(callee->as.member.name)) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "math has no function `%s`",
                             callee->as.member.name);
                    report(s, callee->start, callee->end, msg);
                    return false;
                }
                if (mtarget != NULL &&
                    (strcmp(mtarget, "c") == 0 || strcmp(mtarget, "std") == 0 ||
                     strcmp(mtarget, "libc") == 0) &&
                    fn_table_find(&s->fns, NULL,
                                  callee->as.member.name ? callee->as.member.name : "") == NULL) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "unknown member `%s` of C module (declare it with `extern fn`)",
                             callee->as.member.name ? callee->as.member.name : "");
                    report_hint(s, callee->start, callee->end, "E1006", msg,
                                suggest_c_function(
                                    s, callee->as.member.name));
                    return false;
                }
            } else if (callee->kind == TESS_EXPR_MEMBER) {
                if (!check_c_module_member(s, callee)) return false;
            }

            /* Method calls: validate arity and argument types when the
             * receiver's class is known. */
            if (callee->kind == TESS_EXPR_MEMBER && !module_call) {
                const char *mname = callee->as.member.name;
                tess_class *cls = receiver_class(s, callee->as.member.object);
                if (cls != NULL && mname != NULL) {
                    tess_method *method = class_find_method(cls, mname);
                    if (strcmp(mname, "new") == 0) {
                        if (argc != 0) {
                            report(s, e->start, e->end,
                                   "`new` does not take arguments");
                            return false;
                        }
                    } else if (strcmp(mname, "init") == 0) {
                        if (method != NULL) {
                            if (!check_method_args(s, e, cls, method, mname, argc))
                                return false;
                        } else {
                            char msg[256];
                            snprintf(msg, sizeof msg,
                                     "class `%s` has no `init` method",
                                     cls->name);
                            report(s, e->start, e->end, msg);
                            return false;
                        }
                    } else if (method != NULL) {
                        if (!check_method_args(s, e, cls, method, mname, argc))
                            return false;
                    } else if (class_find_field(cls, mname) != NULL) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "`%s.%s` is a field, not a method",
                                 cls->name, mname);
                        report(s, e->start, e->end, msg);
                        return false;
                    } else if (method == NULL &&
                               strcmp(mname, "new") != 0 &&
                               strcmp(mname, "init") != 0) {
                        char msg[256];
                        uint32_t fix_start, fix_end;
                        member_name_span(callee, &fix_start, &fix_end);
                        snprintf(msg, sizeof msg,
                                 "class `%s` has no member `%s`",
                                 cls->name, mname);
                        report_with_hint(s, e->start, e->end, true, fix_start,
                                         fix_end, "E1003", msg,
                                         suggest_member(cls, mname));
                        return false;
                    }
                } else if (mname != NULL &&
                           channel_type_of_expr(s, callee->as.member.object) != NULL) {
                    const char *ctype = channel_type_of_expr(
                        s, callee->as.member.object);
                    char element[128];
                    const char *begin = ctype + 8;
                    size_t n = strcspn(begin, "]");
                    if (n >= sizeof element) n = sizeof element - 1;
                    memcpy(element, begin, n);
                    element[n] = '\0';
                    tess_class *element_cls = NULL;
                    (void)type_from_name(s, element, &element_cls);
                    if (element_cls != NULL) {
                        report(s, callee->start, callee->end,
                               "channel elements cannot be class references yet");
                        return false;
                    }
                    size_t arity = strcmp(mname, "send") == 0 ? 1
                        : (strcmp(mname, "recv") == 0 ||
                           strcmp(mname, "close") == 0) ? 0 : SIZE_MAX;
                    if (arity == SIZE_MAX) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "channel has no method `%s` (use send, recv or close)",
                                 mname);
                        report(s, callee->start, callee->end, msg);
                        return false;
                    }
                    if (e->as.call.arg_count != arity) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "`channel.%s` expects %zu argument%s, got %zu",
                                 mname, arity, arity == 1 ? "" : "s",
                                 e->as.call.arg_count);
                        report(s, e->start, e->end, msg);
                        return false;
                    }
                } else if (mname != NULL &&
                           atomic_type_of_expr(s, callee->as.member.object) != NULL) {
                    /* Atomic operations: fixed set, fixed arity. */
                    static const struct { const char *name; size_t arity; }
                        atomic_methods[] = {
                            {"load", 0}, {"store", 1}, {"exchange", 1},
                            {"fetch_add", 1}, {"fetch_sub", 1},
                            {"compare_exchange", 2},
                        };
                    const char *atomic_name = NULL;
                    size_t arity = 0;
                    for (size_t i = 0;
                         i < sizeof atomic_methods / sizeof atomic_methods[0];
                         i++) {
                        if (strcmp(atomic_methods[i].name, mname) == 0) {
                            atomic_name = atomic_methods[i].name;
                            arity = atomic_methods[i].arity;
                        }
                    }
                    if (atomic_name == NULL) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "atomic has no method `%s` (use load, store, exchange, fetch_add or fetch_sub)",
                                 mname);
                        report(s, callee->start, callee->end, msg);
                        return false;
                    }
                    if (e->as.call.arg_count != arity) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "`atomic.%s` expects %zu argument%s, got %zu",
                                 atomic_name, arity, arity == 1 ? "" : "s",
                                 e->as.call.arg_count);
                        report(s, e->start, e->end, msg);
                        return false;
                    }
                    if (strcmp(atomic_name, "compare_exchange") == 0 &&
                        !is_lvalue(e->as.call.args[0])) {
                        report(s, e->as.call.args[0]->start,
                               e->as.call.args[0]->end,
                               "the expected value of `compare_exchange` must be a variable: it is updated on failure");
                        return false;
                    }
                } else if (mname != NULL &&
                           infer_expr_type(s, callee->as.member.object) == TYPE_STR) {
                    /* Builtin string methods: validate name, arity, args. */
                    const str_method_entry *sm = str_method_lookup(mname);
                    if (sm == NULL) {
                        char msg[256];
                        uint32_t fix_start, fix_end;
                        member_name_span(callee, &fix_start, &fix_end);
                        snprintf(msg, sizeof msg, "str has no method `%s`", mname);
                        report_with_hint(s, callee->start, callee->end, true,
                                         fix_start, fix_end, "E1004", msg,
                                         suggest_str_method(mname));
                        return false;
                    }
                    if (e->as.call.arg_count != sm->arity) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "`str.%s` expects %zu argument%s, got %zu",
                                 mname, sm->arity,
                                 sm->arity == 1 ? "" : "s",
                                 e->as.call.arg_count);
                        report(s, e->start, e->end, msg);
                        return false;
                    }
                    for (size_t i = 0; i < e->as.call.arg_count; i++) {
                        tess_expr *arg = e->as.call.args[i];
                        if (arg == NULL) continue;
                        tess_type arg_type = infer_expr_type(s, arg);
                        if (sm->str_args && arg_type != TYPE_STR) {
                            char msg[256];
                            snprintf(msg, sizeof msg,
                                     "argument %zu of `str.%s` has type %s, expected str",
                                     i + 1, mname, type_label(arg_type));
                            report(s, arg->start, arg->end, msg);
                            return false;
                        }
                        if (sm->int_args && arg_type != TYPE_INT) {
                            char msg[256];
                            snprintf(msg, sizeof msg,
                                     "argument %zu of `str.%s` has type %s, expected int",
                                     i + 1, mname, type_label(arg_type));
                            report(s, arg->start, arg->end, msg);
                            return false;
                        }
                    }
                }
            }

            /* When the callee is a member access, checking it as a value would
             * wrongly demand that a parameterised method be called with no
             * arguments. Validate the receiver instead; the member itself was
             * checked above. */
            if (callee->kind == TESS_EXPR_MEMBER) {
                if (!check_expr(s, callee->as.member.object)) return false;
            } else if (callee->kind != TESS_EXPR_MEMBER && !check_expr(s, callee)) {
                return false;
            }
            for (size_t i = 0; i < argc; i++)
                if (!check_expr(s, e->as.call.args[i])) return false;
            return true;
        }

        case TESS_EXPR_ASSIGN: {
            if (e->as.assign.target == NULL || e->as.assign.value == NULL) {
                report(s, e->start, e->end, "invalid assignment");
                return false;
            }
            if (!is_lvalue(e->as.assign.target)) {
                report(s, e->as.assign.target->start, e->as.assign.target->end,
                       "expression is not assignable");
                return false;
            }
            
            /* Type checking for assignment */
            tess_type target_type = TYPE_NULL;
            tess_expr *target = e->as.assign.target;
            
            if (target->kind == TESS_EXPR_IDENT) {
                sym_entry *sym = scope_lookup(s->scope, target->as.ident);
                if (sym != NULL && sym->kind == SYM_VAR) {
                    target_type = sym->type;
                }
            }
            
            tess_type value_type = infer_expr_type(s, e->as.assign.value);
            
            /* Allow assign-to-declare (no prior type known) or compatible types */
            if (target_type != TYPE_NULL && !types_compatible(target_type, value_type)) {
                char msg[256];
                const char *t1 = "unknown", *t2 = "unknown";
                
                /* Convert types to names */
                switch (target_type) {
                    case TYPE_INT: t1 = "int"; break;
                    case TYPE_FLOAT: t1 = "float"; break;
                    case TYPE_STR: t1 = "str"; break;
                    case TYPE_BOOL: t1 = "bool"; break;
                    default: break;
                }
                
                switch (value_type) {
                    case TYPE_INT: t2 = "int"; break;
                    case TYPE_FLOAT: t2 = "float"; break;
                    case TYPE_STR: t2 = "str"; break;
                    case TYPE_BOOL: t2 = "bool"; break;
                    default: break;
                }
                
                const char *hint = conversion_hint(value_type, target_type);
                if (hint != NULL)
                    snprintf(msg, sizeof msg, "cannot assign %s to %s; %s", t2,
                             t1, hint);
                else
                    snprintf(msg, sizeof msg,
                             "cannot assign %s to %s", t2, t1);
                char why[640];
                format_conversion_why(why, sizeof why, value_type,
                                      target_type);
                report_why(s, e->start, e->end, why, msg);
                return false;
            }
            
            return check_expr(s, e->as.assign.target) &&
                   check_expr(s, e->as.assign.value);
        }

        case TESS_EXPR_BINARY: {
            if (e->as.binary.lhs == NULL || e->as.binary.rhs == NULL) {
                report(s, e->start, e->end, "invalid binary expression");
                return false;
            }
            if (!check_expr(s, e->as.binary.lhs)) return false;
            if (!check_expr(s, e->as.binary.rhs)) return false;
            
            /* Type checking for binary operations */
            tess_type lhs_type = infer_expr_type(s, e->as.binary.lhs);
            tess_type rhs_type = infer_expr_type(s, e->as.binary.rhs);
            tess_binary_op op = e->as.binary.op;

            /* Integer division or modulo by a constant zero is undefined
             * behavior in the generated C; reject it at compile time.
             * Float division by zero is well-defined IEEE arithmetic. */
            if ((op == TESS_BIN_DIV || op == TESS_BIN_MOD) &&
                lhs_type == TYPE_INT) {
                if (is_constant_zero_int(e->as.binary.rhs)) {
                    report(s, e->start, e->end,
                           op == TESS_BIN_DIV ? "division by zero"
                                              : "modulo by zero");
                    return false;
                }
                int64_t lhs_const = 0, rhs_const = 0;
                if (eval_const_int(e->as.binary.lhs, &lhs_const) &&
                    eval_const_int(e->as.binary.rhs, &rhs_const) &&
                    lhs_const == INT64_MIN && rhs_const == -1) {
                    report(s, e->start, e->end,
                           "signed division overflow (INT64_MIN / -1)");
                    return false;
                }
            }

            /* Comparison operators: operands must be comparable types */
            if (op >= TESS_BIN_EQ && op <= TESS_BIN_GE) {
                /* Can compare same types, or int/float */
                if (!types_compatible(lhs_type, rhs_type) && 
                    lhs_type != TYPE_NULL && rhs_type != TYPE_NULL) {
                    char msg[256];
                    const char *lt = "unknown", *rt = "unknown";
                    switch (lhs_type) { case TYPE_INT: lt = "int"; break; case TYPE_FLOAT: lt = "float"; break; case TYPE_STR: lt = "str"; break; case TYPE_BOOL: lt = "bool"; break; default: break; }
                    switch (rhs_type) { case TYPE_INT: rt = "int"; break; case TYPE_FLOAT: rt = "float"; break; case TYPE_STR: rt = "str"; break; case TYPE_BOOL: rt = "bool"; break; default: break; }
                    snprintf(msg, sizeof msg, "incompatible types in comparison: %s vs %s", lt, rt);
                    report(s, e->start, e->end, msg);
                    return false;
                }
            }
            
            /* Arithmetic operators: numeric types only */
            if (op >= TESS_BIN_ADD && op <= TESS_BIN_MOD) {
                bool lhs_numeric = (lhs_type == TYPE_INT || lhs_type == TYPE_FLOAT);
                bool rhs_numeric = (rhs_type == TYPE_INT || rhs_type == TYPE_FLOAT);
                
                /* String addition allowed */
                bool string_add = (lhs_type == TYPE_STR && rhs_type == TYPE_STR);
                bool pointer_step = (op == TESS_BIN_ADD || op == TESS_BIN_SUB) &&
                    ((lhs_type == TYPE_POINTER && rhs_type == TYPE_INT) ||
                     (op == TESS_BIN_ADD && rhs_type == TYPE_POINTER && lhs_type == TYPE_INT));
                bool pointer_difference = op == TESS_BIN_SUB &&
                    lhs_type == TYPE_POINTER && rhs_type == TYPE_POINTER;

                if (s->safe_mode && (pointer_step || pointer_difference) &&
                    s->unsafe_depth == 0) {
                    report(s, e->start, e->end,
                           "raw pointer arithmetic is unchecked in `--safe`; put it inside `unsafe { ... }`");
                    return false;
                }
                
                if (!((lhs_numeric && rhs_numeric) || string_add || pointer_step || pointer_difference)) {
                    char msg[256];
                    const char *lt = "unknown", *rt = "unknown";
                    switch (lhs_type) { case TYPE_INT: lt = "int"; break; case TYPE_FLOAT: lt = "float"; break; case TYPE_STR: lt = "str"; break; case TYPE_BOOL: lt = "bool"; break; default: break; }
                    switch (rhs_type) { case TYPE_INT: rt = "int"; break; case TYPE_FLOAT: rt = "float"; break; case TYPE_STR: rt = "str"; break; case TYPE_BOOL: rt = "bool"; break; default: break; }
                    snprintf(msg, sizeof msg, "binary operator requires numeric types, got %s and %s", lt, rt);
                    report(s, e->start, e->end, msg);
                    return false;
                }
            }
            
            /* Shift operators: integer operands only, so a float bit
             * pattern never reaches the generated C silently. */
            if (op == TESS_BIN_SHL || op == TESS_BIN_SHR) {
                if (lhs_type != TYPE_INT || rhs_type != TYPE_INT) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "shift operator requires integer operands, got %s and %s",
                             lhs_type == TYPE_INT ? "int" : "non-int",
                             rhs_type == TYPE_INT ? "int" : "non-int");
                    report(s, e->start, e->end, msg);
                    return false;
                }
                /* Shift counts outside [0, 63] are undefined behavior in the
                 * generated C; reject constants instead of emitting them. */
                int64_t shift = 0;
                if (eval_const_int(e->as.binary.rhs, &shift) &&
                    (shift < 0 || shift >= 64)) {
                    report(s, e->start, e->end,
                           "shift count out of range (expected 0..63)");
                    return false;
                }
            }

            /* Logical operators: both operands should be boolean;
             * emit a warning-level note but do not hard-fail, since many
             * languages allow truthy/falsy values in logical expressions. */
            if (op == TESS_BIN_AND || op == TESS_BIN_OR) {
                if (lhs_type != TYPE_BOOL && lhs_type != TYPE_INT &&
                    lhs_type != TYPE_FLOAT && lhs_type != TYPE_NULL) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "logical operator operand has unexpected type");
                    report(s, e->start, e->end, msg);
                    return false;
                }
            }
            
            return true;
        }

        case TESS_EXPR_UNARY: {
            if (e->as.unary.op == TESS_UN_ADDRESS && !is_lvalue(e->as.unary.operand)) {
                report(s, e->start, e->end, "address-of requires an assignable expression");
                return false;
            }
            if ((e->as.unary.op == TESS_UN_ADDRESS || e->as.unary.op == TESS_UN_DEREFERENCE) &&
                !check_expr(s, e->as.unary.operand)) return false;
            if (e->as.unary.operand == NULL) {
                report(s, e->start, e->end, "invalid unary expression");
                return false;
            }
            if (!check_expr(s, e->as.unary.operand)) return false;
            if (e->as.unary.op == TESS_UN_AWAIT) {
                if (task_type_of_expr(s, e->as.unary.operand) == NULL) {
                    report(s, e->start, e->end,
                           "`await` requires a task; assign the result of an async call first");
                    return false;
                }
                return true;
            }
            if (s->safe_mode && e->as.unary.op == TESS_UN_DEREFERENCE &&
                s->unsafe_depth == 0) {
                report(s, e->start, e->end,
                       "raw pointer dereference is unchecked in `--safe`; put it inside `unsafe { ... }`");
                return false;
            }
            
            /* Negation: numeric only */
            if (e->as.unary.op == TESS_UN_NEG) {
                tess_type operand_type = infer_expr_type(s, e->as.unary.operand);
                if (operand_type != TYPE_INT && operand_type != TYPE_FLOAT) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "unary negation requires numeric type, got %s",
                             operand_type == TYPE_INT ? "int" : 
                             operand_type == TYPE_FLOAT ? "float" : "non-numeric");
                    report(s, e->start, e->end, msg);
                    return false;
                }
            }
            
            /* NOT: boolean or numeric (integers/floats are truthy/falsy) */
            if (e->as.unary.op == TESS_UN_NOT) {
                tess_type operand_type = infer_expr_type(s, e->as.unary.operand);
                if (operand_type == TYPE_STR) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "logical NOT cannot be applied to str");
                    report(s, e->start, e->end, msg);
                    return false;
                }
            }
            
            return true;
        }

        case TESS_EXPR_TERNARY: {
            if (e->as.ternary.cond == NULL) {
                report(s, e->start, e->end, "invalid conditional expression");
                return false;
            }
            if (!check_expr(s, e->as.ternary.cond)) return false;
            if (!check_expr(s, e->as.ternary.then_expr)) return false;
            if (!check_expr(s, e->as.ternary.else_expr)) return false;
            
            /* Condition must be boolean */
            tess_type cond_type = infer_expr_type(s, e->as.ternary.cond);
            if (cond_type != TYPE_BOOL) {
                char msg[256];
                snprintf(msg, sizeof msg, "ternary condition must be bool, got %s",
                         cond_type == TYPE_BOOL ? "bool" : "non-bool");
                report(s, e->start, e->end, msg);
                return false;
            }
            
            /* Both branches must have compatible types */
            tess_type then_type = infer_expr_type(s, e->as.ternary.then_expr);
            tess_type else_type = infer_expr_type(s, e->as.ternary.else_expr);
            
            if (!types_compatible(then_type, else_type)) {
                char msg[256];
                const char *tt = "unknown", *et = "unknown";
                switch (then_type) { case TYPE_INT: tt = "int"; break; case TYPE_FLOAT: tt = "float"; break; case TYPE_STR: tt = "str"; break; default: break; }
                switch (else_type) { case TYPE_INT: et = "int"; break; case TYPE_FLOAT: et = "float"; break; case TYPE_STR: et = "str"; break; default: break; }
                snprintf(msg, sizeof msg, 
                         "ternary expression types must match: %s vs %s", tt, et);
                report(s, e->start, e->end, msg);
                return false;
            }
            
            return true;
        }
    }
    return true;
}

static bool check_fn_call(tess_sema *s, tess_expr *callee, size_t argc,
                          tess_expr **args) {
    if (callee == NULL) return true;
    const char *name = NULL;
    const char *module = NULL;
    if (callee->kind == TESS_EXPR_IDENT) {
        name = callee->as.ident;
    } else if (callee->kind == TESS_EXPR_MEMBER &&
               callee->as.member.object != NULL &&
               callee->as.member.object->kind == TESS_EXPR_MODULE) {
        module = module_table_find(&s->modules,
            callee->as.member.object->as.module);
        name = callee->as.member.name;
    }
    if (name == NULL) return true;
    tess_fn_entry *fn = fn_table_find(&s->fns, module, name);
    if (fn == NULL && module != NULL)
        fn = fn_table_find(&s->fns, NULL, name);
    if (fn == NULL) return true;
    if (s->safe_mode && s->unsafe_depth == 0) {
        for (size_t i = 0; i < argc; i++)
            if (args != NULL && expr_is_untrusted_slice(s, args[i])) {
                report(s, callee->start, callee->end,
                       "slice came from an unchecked boundary; pass it inside `unsafe { ... }` in `--safe`");
                return false;
            }
    }
    if (s->safe_mode && fn->external && s->unsafe_depth == 0) {
        report(s, callee->start, callee->end,
               "native C calls are unchecked in `--safe`; put the call inside `unsafe { ... }`");
        return false;
    }
    if (s->safe_mode && fn->requires_unsafe && s->unsafe_depth == 0) {
        report(s, callee->start, callee->end,
               "function contains unchecked operations; call it inside `unsafe { ... }` in `--safe`");
        return false;
    }
    if ((!fn->variadic && fn->param_count != argc) ||
        (fn->variadic && argc < fn->param_count)) {
        char msg[256];
        if (fn->variadic)
            snprintf(msg, sizeof msg,
                     "`%s` expects at least %zu argument%s, got %zu", name,
                     fn->param_count, fn->param_count == 1 ? "" : "s", argc);
        else
            snprintf(msg, sizeof msg, "`%s` expects %zu argument%s, got %zu",
                     name, fn->param_count,
                     fn->param_count == 1 ? "" : "s", argc);
        report(s, callee->start, callee->end, msg);
        return false;
    }
    /* Argument types are validated against the declared parameter types.
     * Header-imported functions are exempt: their Tesseract type names are
     * approximations of C typedefs, and the included header validates the
     * real prototype when the generated C is compiled. */
    size_t checked_args =
        fn->from_header ? 0
                        : (argc < fn->param_count ? argc : fn->param_count);
    for (size_t i = 0; i < checked_args; i++) {
        const char *want_name = fn->param_types != NULL
            ? fn->param_types[i] : NULL;
        if (want_name == NULL) continue;
        tess_class *want_cls = NULL;
        tess_type want = type_from_name(s, want_name, &want_cls);
        if (want == TYPE_NULL) continue;
        tess_type got = infer_expr_type(s, args != NULL ? args[i] : NULL);
        if (!can_assign(want, got) && got != TYPE_NULL) {
            char msg[256];
            snprintf(msg, sizeof msg,
                     "argument %zu of `%s` has type %s, expected %s",
                     i + 1, name, type_label(got), type_label(want));
            report(s, args != NULL && args[i] != NULL ? args[i]->start
                       : callee->start,
                   args != NULL && args[i] != NULL ? args[i]->end
                       : callee->end, msg);
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Statement checker with enhanced type checking
 * ------------------------------------------------------------------------- */

/* Resolves `@name` by convention: an unknown module is looked up as a C
 * header (`name.h`, then `name/name.h`) in the include path and imported on
 * first use. This is what lets `@gtk.gtk_init` work without an import line. */
static bool ensure_module(tess_sema *s, const char *name, uint32_t start,
                          uint32_t end) {
    if (name == NULL) return true;
    if (module_table_find(&s->modules, name) != NULL) return true;

    char header[512];
    snprintf(header, sizeof header, "%s.h", name);
    tess_c_header_status status = tess_c_header_scan(header, &s->header_fns);
    if (status == TESS_C_HEADER_NOT_FOUND) {
        snprintf(header, sizeof header, "%s/%s.h", name, name);
        status = tess_c_header_scan(header, &s->header_fns);
    }
    if (status == TESS_C_HEADER_NOT_FOUND || status == TESS_C_HEADER_ERROR) {
        char msg[256];
        snprintf(msg, sizeof msg, "unknown module `%s`", name);
        report_hint(s, start, end, "E1600", msg, NULL);
        return false;
    }

    /* Register through the ordinary import path (alias, prototypes, types). */
    tess_stmt imp = {0};
    imp.kind = TESS_STMT_IMPORT;
    imp.start = start;
    imp.end = end;
    imp.as.import.module = (char *)"c";
    imp.as.import.path = header;
    imp.as.import.alias = (char *)name;
    if (!check_stmt(s, &imp)) return false;

    /* The generated C must include the header too. */
    if (s->lazy_import_count <
        sizeof s->lazy_imports / sizeof s->lazy_imports[0]) {
        char *alias = tess_arena_strndup(&s->program->arena, name,
                                         strlen(name));
        char *path = tess_arena_strndup(&s->program->arena, header,
                                        strlen(header));
        if (alias != NULL && path != NULL) {
            s->lazy_imports[s->lazy_import_count].alias = alias;
            s->lazy_imports[s->lazy_import_count].path = path;
            s->lazy_import_count++;
        }
    }
    return true;
}

static bool check_stmt(tess_sema *s, tess_stmt *st) {
    if (s->failed || st == NULL) return !s->failed;

    switch (st->kind) {
        case TESS_STMT_EMPTY:
            return true;

        case TESS_STMT_EXPR:
            return check_expr(s, st->as.expr);

        case TESS_STMT_ASSIGN: {
            if (s->program->future_dialect && st->as.assign.explicit_let &&
                !s->warned_future_let) {
                s->warned_future_let = true;
                warn_lint(s, "future-style", st->start, st->end,
                         "W0003: `let` is redundant in the future dialect; write `name = value;` or `name: type = value;`");
            }
            tess_expr *target = st->as.assign.target;
            tess_expr *value  = st->as.assign.value;

            if (!is_lvalue(target)) {
                report(s, target->start, target->end,
                       "expression is not assignable");
                return false;
            }

            /* `let x: T;`: declare now, C zero-initializes. The variable is
             * usable after this statement; --verify can still flag reads
             * before the first assignment. */
            if (value == NULL) {
                if (!st->as.assign.declaration ||
                    st->as.assign.declared_type == NULL ||
                    target->kind != TESS_EXPR_IDENT) {
                    report(s, st->start, st->end,
                           "declaration without a value needs a type");
                    return false;
                }
                if (!type_name_known(s, st->as.assign.declared_type)) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "unknown type `%s`",
                             st->as.assign.declared_type);
                    report_hint(s, st->start, st->end, "E1005", msg,
                                suggest_type(s, st->as.assign.declared_type));
                    return false;
                }
                tess_type var_type =
                    type_from_name(s, st->as.assign.declared_type, NULL);
                if (!scope_define(s->scope, target->as.ident, SYM_VAR,
                                  var_type, NULL, -1, false)) {
                    report(s, target->start, target->end,
                           "out of memory while declaring variable");
                    return false;
                }
                sym_entry *declared =
                    scope_lookup_own(s->scope, target->as.ident);
                declared->start = target->start;
                declared->end = target->end;
                if (strncmp(st->as.assign.declared_type, "atomic[", 7) == 0)
                    declared->atomic_type = st->as.assign.declared_type;
                else if (strncmp(st->as.assign.declared_type, "channel[", 8) == 0)
                    declared->channel_type = st->as.assign.declared_type;
                else if (strchr(st->as.assign.declared_type, '[') != NULL)
                    declared->array_type = st->as.assign.declared_type;
                const char *record_name =
                    record_type_name(s, st->as.assign.declared_type);
                if (record_name != NULL)
                    declared->record_name = record_name;
                return true;
            }

            /* Built-in functions and class names are not variables. */
            if (target->kind == TESS_EXPR_IDENT) {
                sym_entry *existing = scope_lookup(s->scope, target->as.ident);
                if (fn_table_find(&s->fns, NULL, target->as.ident) != NULL) {
                    report(s, target->start, target->end,
                           "cannot assign to a function name");
                    return false;
                }
                if (existing != NULL && existing->kind != SYM_VAR) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "cannot assign to %s `%s`",
                             existing->kind == SYM_CLASS ? "class" : "builtin",
                             target->as.ident);
                    report(s, target->start, target->end, msg);
                    return false;
                }
            }
            
            /* Compound assignment reuses the binary-expression checks: the
             * target is read and written, so its type must combine with the
             * value exactly like `target op value`. */
            if (st->as.assign.compound) {
                if (target->kind == TESS_EXPR_IDENT &&
                    scope_lookup(s->scope, target->as.ident) == NULL) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "cannot use a compound assignment on undeclared "
                             "variable `%s`", target->as.ident);
                    report(s, target->start, target->end, msg);
                    return false;
                }
                if (!check_expr(s, target)) return false;
                tess_expr bin = {0};
                bin.kind = TESS_EXPR_BINARY;
                bin.start = target->start;
                bin.end = value->end;
                bin.as.binary.op = (tess_binary_op)st->as.assign.compound_op;
                bin.as.binary.lhs = target;
                bin.as.binary.rhs = value;
                return check_expr(s, &bin);
            }

            /* Check the value first so its type is known. */
            if (!check_expr(s, value)) return false;

            /* Fixed-size arrays are not first-class values: C cannot copy or
             * assign them. Treating one as a value silently generated a
             * scalar initialized from a pointer, so reject it and point at
             * the slice syntax instead. */
            const char *value_array = array_type_of_expr(s, value);
            if (value_array != NULL &&
                strncmp(value_array, "slice[", 6) != 0) {
                report(s, value->start, value->end,
                       "fixed-size arrays cannot be assigned or copied; "
                       "take a slice with `[start:end]`");
                return false;
            }
            if (target->kind == TESS_EXPR_IDENT) {
                const char *target_array = array_type_of_expr(s, target);
                if (target_array != NULL &&
                    strncmp(target_array, "slice[", 6) != 0) {
                    report(s, target->start, target->end,
                           "fixed-size arrays cannot be reassigned; "
                           "assign to an element or use a slice");
                    return false;
                }
            }

            /* A call whose function/method returns nothing has no value to
             * assign; the backend cannot spell it in C either. */
            if (value->kind == TESS_EXPR_CALL && value->as.call.callee != NULL) {
                if (value->as.call.callee->kind == TESS_EXPR_IDENT) {
                    tess_fn_entry *fn = fn_table_find(
                        &s->fns, NULL, value->as.call.callee->as.ident);
                    if (fn != NULL && fn->ret_type == NULL) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "function `%s` returns no value",
                                 fn->name);
                        report(s, value->start, value->end, msg);
                        return false;
                    }
                } else if (value->as.call.callee->kind == TESS_EXPR_MEMBER &&
                           value->as.call.callee->as.member.object != NULL &&
                           value->as.call.callee->as.member.object->kind
                               != TESS_EXPR_MODULE) {
                    tess_class *cls = receiver_class(
                        s, value->as.call.callee->as.member.object);
                    const char *mname = value->as.call.callee->as.member.name;
                    /* `Class.init(...)` constructs an instance; it is not a
                     * plain method call and always yields a value. */
                    if (cls != NULL && mname != NULL &&
                        strcmp(mname, "new") != 0 &&
                        strcmp(mname, "init") != 0) {
                        tess_method *m = class_find_method(cls, mname);
                        if (m != NULL && m->ret_type == NULL) {
                            char msg[256];
                            snprintf(msg, sizeof msg,
                                     "method `%s.%s` returns no value",
                                     cls->name, mname);
                            report(s, value->start, value->end, msg);
                            return false;
                        }
                    }
                }
            }

            if (target->kind == TESS_EXPR_IDENT) {
                /* Declare the variable if this is its first assignment
                 * (Tesseract uses assign-to-declare). */
                sym_entry *visible = scope_lookup(s->scope, target->as.ident);
                if (st->as.assign.declaration) {
                    if (visible != NULL) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "variable `%s` is already declared",
                                 target->as.ident);
                        if (visible->start < visible->end)
                            report_full(s, target->start, target->end,
                                        visible->start, visible->end,
                                        "first declared here", msg);
                        else
                            report(s, target->start, target->end, msg);
                        return false;
                    }
                    if (st->as.assign.is_const && s->scope->parent == NULL &&
                        !expr_is_constant(value)) {
                        report(s, value->start, value->end,
                               "a top-level const needs a constant initializer");
                        return false;
                    }
                    if (st->as.assign.declared_type &&
                        !type_name_known(s, st->as.assign.declared_type)) {
                        char msg[256];
                        snprintf(msg, sizeof msg, "unknown type `%s`",
                                 st->as.assign.declared_type);
                        report_hint(s, st->start, st->end, "E1005", msg,
                                    suggest_type(s, st->as.assign.declared_type));
                        return false;
                    }
                    tess_type var_type = st->as.assign.declared_type
                        ? type_from_name(s, st->as.assign.declared_type, NULL)
                        : infer_expr_type(s, value);
                    tess_type init_type = infer_expr_type(s, value);
                    if (st->as.assign.declared_type &&
                        !can_assign(var_type, init_type) && init_type != TYPE_NULL) {
                        const char *hint = conversion_hint(init_type, var_type);
                        char msg[256];
                        if (hint != NULL)
                            snprintf(msg, sizeof msg,
                                     "initializer is incompatible with declared variable type; %s",
                                     hint);
                        else
                            snprintf(msg, sizeof msg,
                                     "initializer is incompatible with declared variable type");
                        char why[640];
                        format_conversion_why(why, sizeof why, init_type,
                                              var_type);
                        report_why(s, st->start, st->end, why, msg);
                        return false;
                    }
                    tess_class *var_cls = class_from_construction(s, value);
                    if (var_type == TYPE_NULL) {
                        var_type = var_cls != NULL ? TYPE_CLASS : TYPE_INT;
                    }
                    if (!scope_define(s->scope, target->as.ident, SYM_VAR,
                                      var_type, var_cls, -1, false)) {
                        report(s, target->start, target->end,
                               "out of memory while declaring variable");
                        return false;
                    }
                    scope_lookup_own(s->scope, target->as.ident)->start =
                        target->start;
                    scope_lookup_own(s->scope, target->as.ident)->end =
                        target->end;
                    const char *record_name = st->as.assign.declared_type
                        ? record_type_name(s, st->as.assign.declared_type)
                        : record_name_of_expr(s, value);
                    if (record_name != NULL)
                        scope_lookup_own(s->scope, target->as.ident)->record_name = record_name;
                    const char *task_element = task_type_of_expr(s, value);
                    if (task_element != NULL)
                        scope_lookup_own(s->scope, target->as.ident)->task_type =
                            task_element;
                    if (st->as.assign.declared_type != NULL &&
                        strncmp(st->as.assign.declared_type, "atomic[", 7) == 0)
                        scope_lookup_own(s->scope, target->as.ident)->atomic_type =
                            st->as.assign.declared_type;
                    else if (st->as.assign.declared_type != NULL &&
                        strncmp(st->as.assign.declared_type, "channel[", 8) == 0)
                        scope_lookup_own(s->scope, target->as.ident)->channel_type =
                            st->as.assign.declared_type;
                    else if (st->as.assign.declared_type != NULL &&
                        strncmp(st->as.assign.declared_type, "slice[", 6) == 0)
                        scope_lookup_own(s->scope, target->as.ident)->array_type =
                            st->as.assign.declared_type;
                    else if (st->as.assign.declared_type != NULL &&
                        strchr(st->as.assign.declared_type, '[') != NULL &&
                        strncmp(st->as.assign.declared_type, "slice[", 6) != 0)
                        scope_lookup_own(s->scope, target->as.ident)->array_type =
                            st->as.assign.declared_type;
                    else if (value->kind == TESS_EXPR_ARRAY)
                        scope_lookup_own(s->scope, target->as.ident)->array_type =
                            array_literal_type(s, value);
                    else if (value->kind == TESS_EXPR_CALL &&
                             value->as.call.callee != NULL &&
                             value->as.call.callee->kind == TESS_EXPR_MEMBER &&
                             value->as.call.callee->as.member.name != NULL &&
                             strcmp(value->as.call.callee->as.member.name,
                                    "split") == 0) {
                        sym_entry *sym =
                            scope_lookup_own(s->scope, target->as.ident);
                        if (sym != NULL) sym->array_type = "slice[str]";
                    }
                    sym_entry *declared = scope_lookup_own(
                        s->scope, target->as.ident);
                    if (declared != NULL && st->as.assign.is_const)
                        declared->is_const = true;
                    if (declared != NULL)
                        declared->stack_slice =
                            infer_expr_type(s, value) == TYPE_SLICE &&
                            expr_is_stack_slice(s, value);
                    if (declared != NULL)
                        declared->untrusted_slice =
                            infer_expr_type(s, value) == TYPE_SLICE &&
                            expr_is_untrusted_slice(s, value);
                } else if (visible == NULL || visible->kind != SYM_VAR) {
                    tess_type var_type = infer_expr_type(s, value);
                    tess_class *var_cls = NULL;

                    if (var_type == TYPE_NULL) {
                        var_cls = class_from_construction(s, value);
                        var_type = var_cls != NULL ? TYPE_CLASS : TYPE_INT;
                    }

                    if (!scope_define(s->scope, target->as.ident,
                                      SYM_VAR, var_type, var_cls, -1, false)) {
                        report(s, target->start, target->end,
                               "out of memory while declaring variable");
                        return false;
                    }
                    scope_lookup_own(s->scope, target->as.ident)->start =
                        target->start;
                    scope_lookup_own(s->scope, target->as.ident)->end =
                        target->end;
                    const char *record_name = record_name_of_expr(s, value);
                    if (record_name != NULL)
                        scope_lookup_own(s->scope, target->as.ident)->record_name = record_name;
                    if (value->kind == TESS_EXPR_ARRAY)
                        scope_lookup_own(s->scope, target->as.ident)->array_type =
                            array_literal_type(s, value);
                    if (value->kind == TESS_EXPR_CALL &&
                        value->as.call.callee != NULL &&
                        value->as.call.callee->kind == TESS_EXPR_MEMBER &&
                        value->as.call.callee->as.member.name != NULL &&
                        strcmp(value->as.call.callee->as.member.name,
                               "split") == 0) {
                        sym_entry *sym =
                            scope_lookup_own(s->scope, target->as.ident);
                        if (sym != NULL) sym->array_type = "slice[str]";
                    }
                    sym_entry *declared = scope_lookup_own(
                        s->scope, target->as.ident);
                    if (declared != NULL && st->as.assign.is_const)
                        declared->is_const = true;
                    if (declared != NULL)
                        declared->stack_slice =
                            infer_expr_type(s, value) == TYPE_SLICE &&
                            expr_is_stack_slice(s, value);
                    if (declared != NULL)
                        declared->untrusted_slice =
                            infer_expr_type(s, value) == TYPE_SLICE &&
                            expr_is_untrusted_slice(s, value);
                } else {
                    /* Existing variable: enforce assignment compatibility. */
                    if (visible->is_const) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "cannot assign to constant `%s`",
                                 target->as.ident);
                        report(s, target->start, target->end, msg);
                        return false;
                    }
                    tess_type target_type = infer_expr_type(s, target);
                    tess_type value_type = infer_expr_type(s, value);
                    /* A construction value is class-typed even though the
                     * lightweight inference reports NULL. */
                    if (class_from_construction(s, value) != NULL) {
                        value_type = TYPE_CLASS;
                    }
                    if (!can_assign(target_type, value_type) &&
                        value_type != TYPE_NULL) {
                        char msg[256];
                        const char *hint = conversion_hint(value_type,
                                                           target_type);
                        if (hint != NULL)
                            snprintf(msg, sizeof msg,
                                     "cannot assign %s to %s; %s",
                                     type_label(value_type),
                                     type_label(target_type), hint);
                        else
                            snprintf(msg, sizeof msg,
                                     "cannot assign %s to %s",
                                     type_label(value_type),
                                     type_label(target_type));
                        char why[640];
                        format_conversion_why(why, sizeof why, value_type,
                                              target_type);
                        report_why(s, st->start, st->end, why, msg);
                        return false;
                    }
                    if (visible->type == TYPE_SLICE) {
                        visible->stack_slice = expr_is_stack_slice(s, value);
                        visible->untrusted_slice =
                            expr_is_untrusted_slice(s, value);
                    }
                }
            } else {
                /* Member assignment: the object must resolve, and the field
                 * type must accept the value. */
                if (!check_expr(s, target)) return false;
                tess_type target_type = infer_expr_type(s, target);
                tess_type value_type = infer_expr_type(s, value);
                if (!can_assign(target_type, value_type) &&
                    value_type != TYPE_NULL && target_type != TYPE_NULL) {
                    char msg[256];
                    const char *hint = conversion_hint(value_type,
                                                       target_type);
                    if (hint != NULL)
                        snprintf(msg, sizeof msg,
                                 "cannot assign %s to %s; %s",
                                 type_label(value_type),
                                 type_label(target_type), hint);
                    else
                        snprintf(msg, sizeof msg,
                                 "cannot assign %s to %s",
                                 type_label(value_type),
                                 type_label(target_type));
                    char why[640];
                    format_conversion_why(why, sizeof why, value_type,
                                          target_type);
                    report_why(s, st->start, st->end, why, msg);
                    return false;
                }
            }
            return true;
        }

        case TESS_STMT_IF: {
            if (!check_expr(s, st->as.if_stmt.cond)) return false;
            
            /* Condition must be boolean */
            tess_type cond_type = infer_expr_type(s, st->as.if_stmt.cond);
            if (cond_type != TYPE_BOOL) {
                char msg[256];
                snprintf(msg, sizeof msg, 
                         "if condition must be bool, got %s",
                         cond_type == TYPE_BOOL ? "bool" : "non-bool");
                report(s, st->as.if_stmt.cond->start, st->as.if_stmt.cond->end, msg);
                return false;
            }

            tess_scope then_sc;
            if (!push_scope(s, &then_sc, false)) {
                report(s, st->start, st->end, "out of memory while analysing scope");
                return false;
            }
            bool ok = check_stmt(s, st->as.if_stmt.then_branch);
            pop_scope(s);
            if (!ok) return false;

            if (st->as.if_stmt.else_branch != NULL) {
                tess_scope else_sc;
                if (!push_scope(s, &else_sc, false)) {
                    report(s, st->start, st->end,
                           "out of memory while analysing scope");
                    return false;
                }
                ok = check_stmt(s, st->as.if_stmt.else_branch);
                pop_scope(s);
                if (!ok) return false;
            }
            return true;
        }

        case TESS_STMT_FOR: {
            if (st->as.for_stmt.parallel && s->safe_mode &&
                s->unsafe_depth == 0) {
                report(s, st->start, st->end,
                       "parallel loops are unchecked in `--safe`; put them inside `unsafe { ... }`");
                return false;
            }
            if (st->as.for_stmt.reduction_count > 0) {
                if (!st->as.for_stmt.parallel) {
                    report(s, st->start, st->end,
                           "a reduction clause is only valid on a parallel loop");
                    return false;
                }
                for (size_t i = 0; i < st->as.for_stmt.reduction_count; i++) {
                    const char *name = st->as.for_stmt.reduction_vars[i];
                    sym_entry *sym = scope_lookup(s->scope, name);
                    if (sym == NULL || sym->kind != SYM_VAR) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "reduction variable `%s` is not declared", name);
                        report(s, st->start, st->end, msg);
                        return false;
                    }
                    if (sym->type != TYPE_INT && sym->type != TYPE_FLOAT) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "reduction variable `%s` must be numeric", name);
                        report(s, st->start, st->end, msg);
                        return false;
                    }
                }
            }
            if (st->as.for_stmt.foreach) {
                if (!check_expr(s, st->as.for_stmt.iterable)) return false;
                const char *iter_type =
                    array_type_of_expr(s, st->as.for_stmt.iterable);
                char element[128] = "";
                if (iter_type != NULL) {
                    if (strncmp(iter_type, "slice[", 6) == 0) {
                        const char *close = strchr(iter_type + 6, ']');
                        size_t n = close != NULL
                                       ? (size_t)(close - (iter_type + 6)) : 0;
                        if (n > 0 && n < sizeof element) {
                            memcpy(element, iter_type + 6, n);
                            element[n] = '\0';
                        }
                    } else {
                        const char *open = strchr(iter_type, '[');
                        size_t n = open != NULL ? (size_t)(open - iter_type)
                                                : strlen(iter_type);
                        if (n > 0 && n < sizeof element) {
                            memcpy(element, iter_type, n);
                            element[n] = '\0';
                        }
                    }
                }
                if (element[0] == '\0' &&
                    infer_expr_type(s, st->as.for_stmt.iterable) == TYPE_STR)
                    snprintf(element, sizeof element, "str");
                if (element[0] == '\0') {
                    report(s, st->as.for_stmt.iterable->start,
                           st->as.for_stmt.iterable->end,
                           "cannot iterate over this value; expected an array or slice");
                    return false;
                }
                tess_scope loop_scope;
                if (!push_scope(s, &loop_scope, false)) {
                    report(s, st->start, st->end,
                           "out of memory while analysing loop scope");
                    return false;
                }
                tess_class *elem_cls = NULL;
                tess_type elem_type = type_from_name(s, element, &elem_cls);
                if (!scope_define(s->scope, st->as.for_stmt.foreach_var,
                                  SYM_VAR, elem_type, elem_cls, -1, false)) {
                    report(s, st->start, st->end, "duplicate loop variable");
                    pop_scope(s);
                    return false;
                }
                const char *elem_record = record_type_name(s, element);
                if (elem_record != NULL)
                    scope_lookup_own(s->scope, st->as.for_stmt.foreach_var)
                        ->record_name = elem_record;
                if (strchr(element, '[') != NULL)
                    scope_lookup_own(s->scope, st->as.for_stmt.foreach_var)
                        ->array_type = element;
                s->loop_depth++;
                bool ok = check_stmt(s, st->as.for_stmt.body);
                s->loop_depth--;
                pop_scope(s);
                return ok;
            }
            tess_scope loop_scope;
            if (!push_scope(s, &loop_scope, false)) {
                report(s, st->start, st->end,
                       "out of memory while analysing loop scope");
                return false;
            }
            bool ok = check_stmt(s, st->as.for_stmt.init);
            if (ok && st->as.for_stmt.condition != NULL) {
                ok = check_expr(s, st->as.for_stmt.condition);
                if (ok && infer_expr_type(s, st->as.for_stmt.condition) !=
                              TYPE_BOOL) {
                    report(s, st->as.for_stmt.condition->start,
                           st->as.for_stmt.condition->end,
                           "for condition must be bool");
                    ok = false;
                }
            }
            if (ok) {
                s->loop_depth++;
                ok = check_stmt(s, st->as.for_stmt.body);
                s->loop_depth--;
            }
            if (ok && st->as.for_stmt.step != NULL)
                ok = check_expr(s, st->as.for_stmt.step);
            pop_scope(s);
            return ok;
        }

        case TESS_STMT_WHILE: {
            if (!check_expr(s, st->as.while_stmt.cond)) return false;
            
            /* Condition must be boolean */
            tess_type cond_type = infer_expr_type(s, st->as.while_stmt.cond);
            if (cond_type != TYPE_BOOL) {
                char msg[256];
                snprintf(msg, sizeof msg,
                         "while condition must be bool, got %s",
                         cond_type == TYPE_BOOL ? "bool" : "non-bool");
                report(s, st->as.while_stmt.cond->start, st->as.while_stmt.cond->end, msg);
                return false;
            }
            
            tess_scope body_sc;
            if (!push_scope(s, &body_sc, false)) {
                report(s, st->start, st->end, "out of memory while analysing scope");
                return false;
            }
            s->loop_depth++;
            bool ok = check_stmt(s, st->as.while_stmt.body);
            s->loop_depth--;
            pop_scope(s);
            return ok;
        }

        case TESS_STMT_BREAK:
        case TESS_STMT_CONTINUE:
            if (s->loop_depth == 0) {
                report(s, st->start, st->end,
                       st->kind == TESS_STMT_BREAK
                           ? "`break` is only valid inside a loop"
                           : "`continue` is only valid inside a loop");
                return false;
            }
            return true;

        case TESS_STMT_RETURN: {
            /* Search enclosing scopes so returns remain valid inside nested
             * blocks while top-level returns are rejected. */
            if (!s->scope->in_function) {
                report(s, st->start, st->end,
                       "`return` outside a function or method body");
                return false;
            }
            const char *want_name = NULL;
            const char *what = NULL;
            if (s->current_method != NULL) {
                want_name = s->current_method->ret_type;
                what = "method";
            } else if (s->current_fn != NULL) {
                want_name = s->current_fn->as.fn.ret_type;
                what = "function";
            }
            if (want_name == NULL) {
                if (st->as.ret != NULL) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "void %s cannot return a value",
                             what != NULL ? what : "function");
                    report(s, st->start, st->end, msg);
                    return false;
                }
                return true;
            }
            if (st->as.ret == NULL) {
                char msg[256];
                snprintf(msg, sizeof msg,
                         "%s declares a return value; `return` needs one",
                         what != NULL ? what : "function");
                report(s, st->start, st->end, msg);
                return false;
            }
            if (!check_expr(s, st->as.ret)) return false;
            tess_class *want_cls = NULL;
            tess_type want = type_from_name(s, want_name, &want_cls);
            tess_type got = infer_expr_type(s, st->as.ret);
            if (s->safe_mode && want == TYPE_SLICE &&
                expr_is_stack_slice(s, st->as.ret)) {
                report(s, st->start, st->end,
                       "cannot return a slice of local storage in `--safe`; it would outlive its backing array");
                return false;
            }
            if (!can_assign(want, got) && got != TYPE_NULL) {
                char msg[256];
                snprintf(msg, sizeof msg,
                         "return value has type %s, expected %s",
                         type_label(got), type_label(want));
                report(s, st->as.ret->start, st->as.ret->end, msg);
                return false;
            }
            return true;
        }

        case TESS_STMT_BLOCK: {
            tess_scope block_sc;
            if (!push_scope(s, &block_sc, false)) {
                report(s, st->start, st->end, "out of memory while analysing scope");
                return false;
            }
            bool terminated = false;
            for (size_t i = 0; i < st->as.block.count; i++) {
                tess_stmt *item = st->as.block.items[i];
                if (terminated && item != NULL) {
                    warn_lint(s, "unreachable-code", item->start, item->end,
                             "W0002: unreachable statement");
                    terminated = false; /* report once per dead region */
                }
                if (!check_stmt(s, item)) {
                    pop_scope(s);
                    return false;
                }
                if (item != NULL &&
                    (item->kind == TESS_STMT_RETURN ||
                     item->kind == TESS_STMT_BREAK ||
                     item->kind == TESS_STMT_CONTINUE))
                    terminated = true;
            }
            pop_scope(s);
            return true;
        }

        case TESS_STMT_PARALLEL: {
            if (s->safe_mode && s->unsafe_depth == 0) {
                report(s, st->start, st->end,
                       "parallel regions are unchecked in `--safe`; put them inside `unsafe { ... }`");
                return false;
            }
            if (st->as.parallel_body == NULL) {
                report(s, st->start, st->end, "parallel region has no body");
                return false;
            }
            return check_stmt(s, st->as.parallel_body);
        }

        case TESS_STMT_UNSAFE: {
            if (st->as.unsafe_body == NULL) {
                report(s, st->start, st->end, "unsafe block has no body");
                return false;
            }
            s->unsafe_depth++;
            bool ok = check_stmt(s, st->as.unsafe_body);
            s->unsafe_depth--;
            return ok;
        }

        case TESS_STMT_CLASS: {
            tess_class *cls = st->as.class_decl;
            if (s->program->future_dialect && cls->explicit_class &&
                !s->warned_future_class) {
                s->warned_future_class = true;
                warn_lint(s, "future-style", st->start, st->end,
                         "W0005: `class` is optional in the future dialect; declare types as `Name { ... }`");
            }
            if (record_decl_find(s, cls->name) != NULL) {
                report(s, st->start, st->end,
                       "class name conflicts with a struct or union name");
                return false;
            }

            /* Field types must name a primitive or a known class. */
            for (size_t i = 0; i < cls->field_count; i++) {
                if (!type_name_known(s, cls->fields[i].type)) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "unknown type `%s` for field `%s`",
                             cls->fields[i].type ? cls->fields[i].type : "?",
                             cls->fields[i].name);
                    report_hint(s, cls->fields[i].start, cls->fields[i].end,
                                "E1005", msg,
                                suggest_type(s, cls->fields[i].type));
                    return false;
                }
            }

            /* Duplicate field names. */
            for (size_t i = 0; i < cls->field_count; i++) {
                for (size_t j = 0; j < i; j++) {
                    if (strcmp(cls->fields[i].name, cls->fields[j].name) == 0) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "duplicate field `%s` in class `%s`",
                                 cls->fields[i].name, cls->name);
                        report_full(s, cls->fields[i].start, cls->fields[i].end,
                                    cls->fields[j].start, cls->fields[j].end,
                                    "first declared here", msg);
                        return false;
                    }
                }
            }
            /* Duplicate method names, and collisions with fields. */
            for (size_t i = 0; i < cls->method_count; i++) {
                for (size_t j = 0; j < i; j++) {
                    if (strcmp(cls->methods[i].name, cls->methods[j].name) == 0) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "duplicate method `%s` in class `%s`",
                                 cls->methods[i].name, cls->name);
                        report_full(s, cls->methods[i].start,
                                    cls->methods[i].end,
                                    cls->methods[j].start,
                                    cls->methods[j].end,
                                    "first declared here", msg);
                        return false;
                    }
                }
                for (size_t j = 0; j < cls->field_count; j++) {
                    if (strcmp(cls->methods[i].name, cls->fields[j].name) == 0) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "member `%s` in class `%s` is both a field and a method",
                                 cls->methods[i].name, cls->name);
                        report(s, cls->methods[i].start, cls->methods[i].end, msg);
                        return false;
                    }
                }
            }

            /* Method return types must name a primitive or a known class. */
            for (size_t i = 0; i < cls->method_count; i++) {
                const char *ret = cls->methods[i].ret_type;
                if (ret != NULL && !type_name_known(s, ret)) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             "unknown return type `%s` for method `%s`",
                             ret, cls->methods[i].name);
                    report(s, cls->methods[i].start, cls->methods[i].end, msg);
                    return false;
                }
            }

            /* Check each method body in its own scope. */
            tess_class *saved_class = s->current_class;
            s->current_class = cls;

            for (size_t i = 0; i < cls->method_count; i++) {
                tess_method *m = &cls->methods[i];
                s->current_method = m;
                tess_scope msc;
                if (!push_scope(s, &msc, true)) {
                    report(s, m->start, m->end,
                           "out of memory while analysing method");
                    s->current_class = saved_class;
                    return false;
                }

                /* Declare 'self' as implicit first parameter */
                scope_define(s->scope, "self", SYM_VAR, TYPE_CLASS, cls, -1, false);

                /* Declare parameters, rejecting duplicates and unknown types. */
                for (size_t j = 0; j < m->param_count; j++) {
                    if (!type_name_known(s, m->params[j].type)) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "unknown type `%s` for parameter `%s`",
                                 m->params[j].type ? m->params[j].type : "?",
                                 m->params[j].name);
                        report_hint(s, m->start, m->end, "E1005", msg,
                                    suggest_type(s, m->params[j].type));
                        pop_scope(s);
                        s->current_class = saved_class;
                        return false;
                    }
                    tess_class *param_cls = NULL;
                    tess_type param_type = type_from_name(s, m->params[j].type,
                                                          &param_cls);
                    if (!scope_define(s->scope, m->params[j].name,
                                      SYM_VAR, param_type, param_cls,
                                      -1, false)) {
                        char msg[256];
                        snprintf(msg, sizeof msg,
                                 "duplicate parameter `%s` in method `%s`",
                                 m->params[j].name, m->name);
                        report(s, m->start, m->end, msg);
                        pop_scope(s);
                        s->current_class = saved_class;
                        return false;
                    }
                    const char *record_name = record_type_name(s, m->params[j].type);
                    scope_lookup_own(s->scope, m->params[j].name)->is_parameter = true;
                    if (record_name != NULL)
                        scope_lookup_own(s->scope, m->params[j].name)->record_name = record_name;
                    if (m->params[j].type != NULL && strchr(m->params[j].type, '[') != NULL)
                        scope_lookup_own(s->scope, m->params[j].name)->array_type =
                            m->params[j].type;
                }

                /* Fields are visible as bare names inside methods, carrying
                 * their declared types. */
                for (size_t j = 0; j < cls->field_count && !s->failed; j++) {
                    if (scope_lookup_own(s->scope, cls->fields[j].name) == NULL) {
                        tess_class *field_cls = NULL;
                        tess_type field_type = type_from_name(
                            s, cls->fields[j].type, &field_cls);
                        scope_define(s->scope, cls->fields[j].name,
                                     SYM_VAR, field_type, field_cls,
                                     -1, false);
                    }
                }

                if (s->failed) {
                    pop_scope(s);
                    break;
                }

                bool ok = check_stmt(s, m->body);
                pop_scope(s);
                s->current_method = NULL;
                if (!ok) {
                    s->current_class = saved_class;
                    return false;
                }
            }
            s->current_class = saved_class;
            return !s->failed;
        }

        case TESS_STMT_IMPORT: {
            const char *module = st->as.import.module;
            const char *path = st->as.import.path;
            const char *alias = st->as.import.alias;
            if (module == NULL && path == NULL) {
                report(s, st->start, st->end, "invalid module import");
                return false;
            }
            if (path != NULL &&
                (module == NULL || strcmp(module, "c") != 0)) {
                report(s, st->start, st->end,
                       "file imports are not supported; only C header imports are available");
                return false;
            }
            if (path != NULL && !safe_c_header(path)) {
                report(s, st->start, st->end,
                       "C header must be a relative system header name without traversal");
                return false;
            }
            const char *module_key = module;
            if (module_key == NULL) module_key = "";
            if (module_table_find(&s->modules, module_key) == NULL) {
                char msg[256];
                snprintf(msg, sizeof msg, "unknown module `%s`", module_key);
                report(s, st->start, st->end, msg);
                return false;
            }
            for (size_t i = 0; i < s->modules.count; i++) {
                if (s->modules.items[i].builtin) continue;
                if (strcmp(s->modules.items[i].alias, alias) == 0 &&
                    strcmp(s->modules.items[i].module, module_key) != 0) {
                    report(s, st->start, st->end,
                           "duplicate import alias bound to another module");
                    return false;
                }
            }
            if (!module_table_add(&s->modules, alias, module_key, false)) {
                report(s, st->start, st->end,
                       "out of memory while declaring module");
                return false;
            }
            /* Auto-import: parse the header's prototypes so its functions
             * are callable without manual `extern fn` declarations. The
             * included header remains the ABI source of truth in the
             * generated C; the parsed names only admit calls at compile
             * time, and a user declaration always wins over a parsed one. */
            if (path != NULL && strcmp(module_key, "c") == 0) {
                tess_c_header_status header_status =
                    tess_c_header_scan(path, &s->header_fns);
                if (header_status == TESS_C_HEADER_NOT_FOUND ||
                    header_status == TESS_C_HEADER_ERROR) {
                    char msg[256];
                    snprintf(msg, sizeof msg,
                             header_status == TESS_C_HEADER_NOT_FOUND
                                 ? "cannot find C header `%s` in the system include paths"
                                 : "out of memory while parsing C header `%s`",
                             path);
                    report(s, st->start, st->end, msg);
                    return false;
                }
                for (size_t i = 0; i < s->header_fns.fn_count; i++) {
                    tess_c_header_fn *hfn = &s->header_fns.fns[i];
                    if (fn_table_find(&s->fns, NULL, hfn->name) != NULL)
                        continue;
                    tess_param *params = NULL;
                    if (hfn->param_count != 0) {
                        params = core_alloc(hfn->param_count * sizeof *params);
                        if (params == NULL) {
                            report(s, st->start, st->end,
                                   "out of memory while declaring an imported function");
                            return false;
                        }
                        for (size_t j = 0; j < hfn->param_count; j++) {
                            params[j].name = NULL;
                            params[j].type = hfn->param_types[j];
                        }
                    }
                    bool added = fn_table_add(&s->fns, NULL, hfn->name,
                                              hfn->ret_type, params,
                                              hfn->param_count,
                                              hfn->variadic, true, false);
                    core_free(params);
                    if (!added) {
                        report(s, st->start, st->end,
                               "out of memory while declaring an imported function");
                        return false;
                    }
                    tess_fn_entry *imported =
                        fn_table_find(&s->fns, NULL, hfn->name);
                    if (imported != NULL) imported->from_header = true;
                    /* Publish the signature for the C code generator, with
                     * strings owned by the program arena. */
                    if (s->program->c_fn_count == s->program->c_fn_cap) {
                        size_t cap = s->program->c_fn_cap == 0 ? 8
                                                          : s->program->c_fn_cap * 2;
                        tess_c_fn_type *arr = tess_arena_alloc(
                            &s->program->arena, cap * sizeof *arr);
                        if (arr == NULL) {
                            report(s, st->start, st->end,
                                   "out of memory while declaring an imported function");
                            return false;
                        }
                        if (s->program->c_fns != NULL)
                            memcpy(arr, s->program->c_fns,
                                   s->program->c_fn_count * sizeof *arr);
                        s->program->c_fns = arr;
                        s->program->c_fn_cap = cap;
                    }
                    char *pub_name = tess_arena_strndup(
                        &s->program->arena, hfn->name, strlen(hfn->name));
                    char *pub_ret = hfn->ret_type != NULL
                        ? tess_arena_strndup(&s->program->arena, hfn->ret_type,
                                             strlen(hfn->ret_type))
                        : NULL;
                    if (pub_name == NULL) {
                        report(s, st->start, st->end,
                               "out of memory while declaring an imported function");
                        return false;
                    }
                    s->program->c_fns[s->program->c_fn_count].name = pub_name;
                    s->program->c_fns[s->program->c_fn_count].ret_type = pub_ret;
                    s->program->c_fn_count++;
                }
            }
            if (alias != NULL) {
                sym_entry *existing = scope_lookup_own(s->scope, alias);
                if (existing != NULL) {
                    report(s, st->start, st->end,
                           "module alias conflicts with an existing name");
                    return false;
                }
                if (!scope_define(s->scope, alias, SYM_VAR, TYPE_NULL, NULL,
                                  -1, false)) {
                    report(s, st->start, st->end,
                           "out of memory while declaring module alias");
                    return false;
                }
            }
            return true;
        }

        case TESS_STMT_RECORD: {
            tess_record *record = st->as.record_decl;
            if (s->scope->parent != NULL) {
                report(s, st->start, st->end, "struct and union declarations are only allowed at top level");
                return false;
            }
            sym_entry *type_clash = scope_lookup(s->scope, record->name);
            if (type_clash != NULL && type_clash->kind == SYM_CLASS) {
                report(s, st->start, st->end, "duplicate type name");
                return false;
            }
            for (size_t i = 0; i < s->program->count; i++) {
                tess_stmt *prior = s->program->items[i];
                if (prior == st) break;
                const char *other = NULL;
                if (prior && prior->kind == TESS_STMT_RECORD && prior->as.record_decl)
                    other = prior->as.record_decl->name;
                if (prior && prior->kind == TESS_STMT_CLASS && prior->as.class_decl)
                    other = prior->as.class_decl->name;
                if (other && strcmp(other, record->name) == 0) {
                    report_full(s, st->start, st->end, prior->start,
                                prior->end, "first declared here",
                                "duplicate type name");
                    return false;
                }
            }
            for (size_t i = 0; i < record->field_count; i++) {
                if (!type_name_known(s, record->fields[i].type)) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "unknown field type `%s`", record->fields[i].type);
                    report(s, record->fields[i].start, record->fields[i].end, msg);
                    return false;
                }
                for (size_t j = 0; j < i; j++) {
                    if (strcmp(record->fields[i].name, record->fields[j].name) == 0) {
                        report_full(s, record->fields[i].start,
                                    record->fields[i].end,
                                    record->fields[j].start,
                                    record->fields[j].end,
                                    "first declared here",
                                    "duplicate field name in struct or union");
                        return false;
                    }
                }
            }
            return true;
        }

        case TESS_STMT_LINK:
            if (s->scope->parent != NULL) {
                report(s, st->start, st->end,
                       "link declarations are only allowed at top level");
                return false;
            }
            if (!safe_library_name(st->as.link.library)) {
                report(s, st->start, st->end,
                       "invalid library name; use a simple linker name such as `sqlite3`");
                return false;
            }
            return true;

        case TESS_STMT_ASM:
            if (s->safe_mode && s->unsafe_depth == 0) {
                report(s, st->start, st->end,
                       "inline assembly is unchecked in `--safe`; put it inside `unsafe { ... }`");
                return false;
            }
            return true;

        case TESS_STMT_FN: {
            const char *name = st->as.fn.name;
            if (s->program->future_dialect && st->as.fn.explicit_fn &&
                !s->warned_future_fn) {
                s->warned_future_fn = true;
                warn_lint(s, "future-style", st->start, st->end,
                         "W0004: `fn` is optional in the future dialect; declare functions as `name(...) { ... }`");
            }
            if (name == NULL) {
                report(s, st->start, st->end, "function without a name");
                return false;
            }
            /* C has a single ordinary-identifier namespace for functions,
             * typedefs (classes) and objects. A function named like a class
             * emitted two incompatible declarations and never compiled. */
            sym_entry *clash = scope_lookup(s->scope, name);
            if ((clash != NULL && clash->kind != SYM_VAR) ||
                record_decl_find(s, name) != NULL) {
                char msg[256];
                snprintf(msg, sizeof msg,
                         "function name `%s` conflicts with an existing type, "
                         "builtin, or module alias", name);
                report(s, st->start, st->end, msg);
                return false;
            }
            if (strcmp(name, "main") == 0) {
                if (st->as.fn.external || st->as.fn.param_count != 0 ||
                    (st->as.fn.ret_type != NULL &&
                     strcmp(st->as.fn.ret_type, "int") != 0 &&
                     strcmp(st->as.fn.ret_type, "i32") != 0 &&
                     strcmp(st->as.fn.ret_type, "c_int") != 0)) {
                    report(s, st->start, st->end,
                           "`main` must be a Tesseract function with no parameters and an optional int return");
                    return false;
                }
            }
            for (size_t i = 0; i < st->as.fn.param_count; i++) {
                for (size_t j = 0; j < i; j++) {
                    if (strcmp(st->as.fn.params[i].name,
                               st->as.fn.params[j].name) == 0) {
                        report(s, st->start, st->end,
                               "duplicate function parameter");
                        return false;
                    }
                }
            }
            if (st->as.fn.external) {
                for (size_t i = 0; i < st->as.fn.param_count; i++) {
                    /* Unknown identifier types in extern signatures are
                     * opaque C typedefs; the imported header validates them. */
                    if (st->as.fn.params[i].type == NULL) {
                        report(s, st->start, st->end,
                               "missing type in extern function declaration");
                        return false;
                    }
                }
                return true;
            }
            if (st->as.fn.fn_body == NULL) return true;
            tess_scope fn_sc;
            if (!push_scope(s, &fn_sc, true)) {
                report(s, st->start, st->end,
                       "out of memory while analysing scope");
                return false;
            }
            fn_sc.in_function = true;
            for (size_t i = 0; i < st->as.fn.param_count; i++) {
                tess_param *param = &st->as.fn.params[i];
                tess_class *param_cls = NULL;
                tess_type param_type = type_from_name(s, param->type,
                                                      &param_cls);
                if (!type_name_known(s, param->type)) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "unknown type `%s` for parameter `%s`",
                             param->type ? param->type : "?", param->name);
                    report_hint(s, st->start, st->end, "E1005", msg,
                                suggest_type(s, param->type));
                    pop_scope(s);
                    return false;
                }
                if (!scope_define(s->scope, param->name, SYM_VAR, param_type,
                                  param_cls, -1, false)) {
                    report(s, st->start, st->end,
                           "duplicate function parameter");
                    pop_scope(s);
                    return false;
                }
                const char *record_name = record_type_name(s, param->type);
                scope_lookup_own(s->scope, param->name)->is_parameter = true;
                if (record_name != NULL)
                    scope_lookup_own(s->scope, param->name)->record_name = record_name;
                if (param->type != NULL && strchr(param->type, '[') != NULL)
                    scope_lookup_own(s->scope, param->name)->array_type = param->type;
            }
            if (st->as.fn.ret_type != NULL &&
                !type_name_known(s, st->as.fn.ret_type)) {
                char msg[256];
                snprintf(msg, sizeof msg, "unknown return type `%s`",
                         st->as.fn.ret_type);
                report(s, st->start, st->end, msg);
                pop_scope(s);
                return false;
            }
            s->current_fn = st;
            if (st->as.fn.is_unsafe) s->unsafe_depth++;
            bool ok = check_stmt(s, st->as.fn.fn_body);
            if (st->as.fn.is_unsafe) s->unsafe_depth--;
            s->current_fn = NULL;
            pop_scope(s);
            return ok;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Public entry point
 * ------------------------------------------------------------------------- */

/* -------------------------------------------------------------------------
 * Flow analysis: interval abstract interpretation
 *
 * A sound over-approximation of every integer value at each program point,
 * used by --verify. It proves array indices in bounds, divisors non-zero and
 * shift counts in range, and reports operations that can only fail. Branches
 * are joined by hull, conditions refine the ranges on the taken path, and
 * loops are analysed to a fixpoint with widening. All allocations live in the
 * program arena, so the analysis cannot leak.
 * ------------------------------------------------------------------------- */

typedef struct {
    bool known;   /* false: the whole int64 range */
    int64_t lo, hi;
} flow_interval;

typedef struct {
    const char *name;
    flow_interval value;
    bool is_array;
    int64_t length;
} flow_binding;

typedef struct {
    tess_arena *arena;
    flow_binding *items;
    size_t count, cap;
} flow_env;

typedef struct {
    flow_env breaks;
    bool has_breaks;
    flow_env continues;
    bool has_continues;
} flow_loop;

typedef struct {
    tess_sema *s;
    flow_env env;
    flow_loop *loop;
    bool terminated;
    int budget;
} flow_state;

static flow_interval flow_top(void) {
    flow_interval v = {false, INT64_MIN, INT64_MAX};
    return v;
}

static flow_interval flow_const(int64_t c) {
    flow_interval v = {true, c, c};
    return v;
}

static flow_interval flow_range(int64_t lo, int64_t hi) {
    flow_interval v = {true, lo, hi};
    return v;
}

static bool flow_is_empty(flow_interval v) { return v.known && v.lo > v.hi; }

static flow_interval flow_intersect(flow_interval a, flow_interval b) {
    if (!a.known) return b;
    if (!b.known) return a;
    return flow_range(a.lo > b.lo ? a.lo : b.lo, a.hi < b.hi ? a.hi : b.hi);
}

static flow_interval flow_join_iv(flow_interval a, flow_interval b) {
    if (!a.known || !b.known) return flow_top();
    return flow_range(a.lo < b.lo ? a.lo : b.lo, a.hi > b.hi ? a.hi : b.hi);
}

static flow_interval flow_widen_iv(flow_interval old, flow_interval neu) {
    if (!old.known || !neu.known) return flow_top();
    return flow_range(neu.lo < old.lo ? INT64_MIN : old.lo,
                      neu.hi > old.hi ? INT64_MAX : old.hi);
}

static bool flow_same_iv(flow_interval a, flow_interval b) {
    if (a.known != b.known) return false;
    return !a.known || (a.lo == b.lo && a.hi == b.hi);
}

static flow_binding *flow_lookup(flow_env *env, const char *name) {
    if (env == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < env->count; i++)
        if (strcmp(env->items[i].name, name) == 0) return &env->items[i];
    return NULL;
}

static flow_binding *flow_ensure(flow_env *env, const char *name) {
    flow_binding *b = flow_lookup(env, name);
    if (b != NULL) return b;
    if (env->count == env->cap) {
        size_t cap = env->cap == 0 ? 8 : env->cap * 2;
        flow_binding *items = tess_arena_alloc(env->arena, cap * sizeof *items);
        if (items == NULL) return NULL;
        if (env->items != NULL && env->count != 0)
            memcpy(items, env->items, env->count * sizeof *items);
        env->items = items;
        env->cap = cap;
    }
    b = &env->items[env->count++];
    b->name = name;
    b->value = flow_top();
    b->is_array = false;
    b->length = 0;
    return b;
}

static void flow_set_scalar(flow_env *env, const char *name,
                            flow_interval v) {
    flow_binding *b = flow_ensure(env, name);
    if (b == NULL) return;
    b->value = v;
    b->is_array = false;
    b->length = 0;
}

static void flow_set_array(flow_env *env, const char *name, int64_t len) {
    flow_binding *b = flow_ensure(env, name);
    if (b == NULL) return;
    b->is_array = true;
    b->length = len;
}

static flow_env flow_clone(flow_env *env) {
    flow_env out = *env;
    if (env->count != 0) {
        out.items = tess_arena_alloc(env->arena,
                                     env->count * sizeof *out.items);
        if (out.items == NULL) {
            out.items = NULL;
            out.count = out.cap = 0;
            return out;
        }
        memcpy(out.items, env->items, env->count * sizeof *out.items);
        out.cap = env->count;
    }
    return out;
}

static flow_env flow_join_env(flow_env *a, flow_env *b) {
    flow_env out = flow_clone(a);
    for (size_t i = 0; i < b->count; i++) {
        flow_binding *src = &b->items[i];
        flow_binding *dst = flow_lookup(&out, src->name);
        if (dst == NULL) {
            dst = flow_ensure(&out, src->name);
            if (dst == NULL) continue;
            dst->value = flow_top();
            dst->is_array = false;
            continue;
        }
        dst->value = flow_join_iv(dst->value, src->value);
        if (!(dst->is_array && src->is_array && dst->length == src->length)) {
            dst->is_array = false;
            dst->length = 0;
        }
    }
    for (size_t i = 0; i < out.count; i++) {
        if (flow_lookup(b, out.items[i].name) == NULL) {
            out.items[i].value = flow_top();
            out.items[i].is_array = false;
        }
    }
    return out;
}

static bool flow_same_env(flow_env *a, flow_env *b) {
    if (a->count != b->count) return false;
    for (size_t i = 0; i < a->count; i++) {
        flow_binding *x = &a->items[i];
        flow_binding *y = flow_lookup(b, x->name);
        if (y == NULL || !flow_same_iv(x->value, y->value) ||
            x->is_array != y->is_array ||
            (x->is_array && x->length != y->length))
            return false;
    }
    return true;
}

static flow_env flow_widen_env(flow_env *old, flow_env *neu) {
    flow_env out = flow_clone(neu);
    for (size_t i = 0; i < out.count; i++) {
        flow_binding *prev = flow_lookup(old, out.items[i].name);
        if (prev == NULL) {
            out.items[i].value = flow_top();
            out.items[i].is_array = false;
            continue;
        }
        out.items[i].value = flow_widen_iv(prev->value, out.items[i].value);
        if (!(prev->is_array && out.items[i].is_array &&
              prev->length == out.items[i].length))
            out.items[i].is_array = false;
    }
    return out;
}

/* 128-bit intermediates keep interval arithmetic from overflowing. GCC and
 * Clang both provide terra_wide, but ISO C does not, so the extension wrapper
 * keeps -Wpedantic quiet; platforms without it fall back to 64 bits. */
#if defined(__SIZEOF_INT128__)
__extension__ typedef __int128 terra_wide;
#else
typedef int64_t terra_wide;
#endif

static flow_interval flow_add_iv(flow_interval a, flow_interval b) {
    if (!a.known || !b.known) return flow_top();
    terra_wide lo = (terra_wide)a.lo + b.lo;
    terra_wide hi = (terra_wide)a.hi + b.hi;
    if (lo < INT64_MIN || hi > INT64_MAX) return flow_top();
    return flow_range((int64_t)lo, (int64_t)hi);
}

static flow_interval flow_sub_iv(flow_interval a, flow_interval b) {
    if (!a.known || !b.known) return flow_top();
    terra_wide lo = (terra_wide)a.lo - b.hi;
    terra_wide hi = (terra_wide)a.hi - b.lo;
    if (lo < INT64_MIN || hi > INT64_MAX) return flow_top();
    return flow_range((int64_t)lo, (int64_t)hi);
}

static flow_interval flow_mul_iv(flow_interval a, flow_interval b) {
    if (!a.known || !b.known) return flow_top();
    terra_wide p[4] = {( terra_wide)a.lo * b.lo, (terra_wide)a.lo * b.hi,
                    (terra_wide)a.hi * b.lo, (terra_wide)a.hi * b.hi};
    terra_wide lo = p[0], hi = p[0];
    for (int i = 1; i < 4; i++) {
        if (p[i] < lo) lo = p[i];
        if (p[i] > hi) hi = p[i];
    }
    if (lo < INT64_MIN || hi > INT64_MAX) return flow_top();
    return flow_range((int64_t)lo, (int64_t)hi);
}

static flow_interval flow_div_iv(flow_interval a, flow_interval b) {
    if (!a.known || !b.known) return flow_top();
    if (b.lo <= 0 && b.hi >= 0) return flow_top(); /* zero is possible */
    if (b.lo == 0 || b.hi == 0) return flow_top();
    terra_wide q[4] = {( terra_wide)a.lo / b.lo, (terra_wide)a.lo / b.hi,
                    (terra_wide)a.hi / b.lo, (terra_wide)a.hi / b.hi};
    terra_wide lo = q[0], hi = q[0];
    for (int i = 1; i < 4; i++) {
        if (q[i] < lo) lo = q[i];
        if (q[i] > hi) hi = q[i];
    }
    if (lo < INT64_MIN || hi > INT64_MAX) return flow_top();
    return flow_range((int64_t)lo, (int64_t)hi);
}

static flow_interval flow_eval(flow_state *f, tess_expr *e);
static bool flow_length_of(flow_state *f, tess_expr *e, int64_t *out);

static bool flow_type_length(const char *type, int64_t *out) {
    if (type == NULL) return false;
    if (strncmp(type, "volatile ", 9) == 0) type += 9;
    const char *open = strchr(type, '[');
    if (open == NULL) return false;
    const char *q = open + 1;
    if (*q < '0' || *q > '9') return false; /* slice[T] carries a type */
    int64_t v = 0;
    while (*q >= '0' && *q <= '9') {
        if (v > (INT64_MAX - 9) / 10) return false;
        v = v * 10 + (*q - '0');
        q++;
    }
    if (*q != ']') return false;
    *out = v;
    return true;
}

static bool flow_length_of(flow_state *f, tess_expr *e, int64_t *out) {
    if (e == NULL) return false;
    if (e->kind == TESS_EXPR_IDENT) {
        flow_binding *b = flow_lookup(&f->env, e->as.ident);
        if (b != NULL && b->is_array) {
            *out = b->length;
            return true;
        }
        return false;
    }
    if (e->kind == TESS_EXPR_ARRAY) {
        *out = (int64_t)e->as.array.count;
        return true;
    }
    if (e->kind == TESS_EXPR_SLICE) {
        int64_t base = 0;
        if (!flow_length_of(f, e->as.slice.object, &base)) return false;
        int64_t start = 0, end = base;
        if (e->as.slice.start != NULL) {
            flow_interval s = flow_eval(f, e->as.slice.start);
            if (!s.known || s.lo != s.hi) return false;
            start = s.lo;
        }
        if (e->as.slice.end != NULL) {
            flow_interval en = flow_eval(f, e->as.slice.end);
            if (!en.known || en.lo != en.hi) return false;
            end = en.lo;
        }
        if (start < 0 || end > base || start > end) return false;
        *out = end - start;
        return true;
    }
    return false;
}

static void flow_check_index(flow_state *f, tess_expr *e) {
    if (e == NULL || e->as.index.index == NULL) return;
    int64_t len = 0;
    if (!flow_length_of(f, e->as.index.object, &len)) return;
    flow_interval idx = flow_eval(f, e->as.index.index);
    if (!idx.known) return;
    if (idx.hi < 0 || idx.lo >= len) {
        char msg[200];
        snprintf(msg, sizeof msg,
                 "E2001: index is always out of bounds for a sequence of length %lld",
                 (long long)len);
        char why[640];
        snprintf(why, sizeof why,
                 "The index is in [%lld, %lld] on every path and the sequence "
                 "has length %lld. --verify propagates value ranges through "
                 "assignments, branches and loops, so this range covers every "
                 "value the index can take; even its best case is outside the "
                 "sequence. Check where the index is computed.",
                 (long long)idx.lo, (long long)idx.hi, (long long)len);
        report_why(f->s, e->as.index.index->start, e->as.index.index->end,
                   why, msg);
    }
}

/* Every possible result of a signed operation is outside int64: this is a
 * guaranteed overflow, not merely a possible one. */
static bool flow_iv_overflows(terra_wide lo, terra_wide hi) {
    return hi < (terra_wide)INT64_MIN || lo > (terra_wide)INT64_MAX;
}

static void flow_report_overflow(flow_state *f, tess_expr *e) {
    char why[640];
    snprintf(why, sizeof why,
             "The operands' value ranges are known on every path and every "
             "possible result is outside the signed 64-bit range. Signed "
             "overflow is undefined behaviour in C, so the compiler rejects "
             "it instead of generating code that could wrap or be "
             "miscompiled. Narrow or guard the operands first.");
    report_why(f->s, e->start, e->end, why,
               "E2004: integer overflow is guaranteed here");
}

static flow_interval flow_eval(flow_state *f, tess_expr *e) {
    if (e == NULL) return flow_top();
    switch (e->kind) {
        case TESS_EXPR_INT:
            return flow_const(e->as.int_value);
        case TESS_EXPR_IDENT: {
            flow_binding *b = flow_lookup(&f->env, e->as.ident);
            return b != NULL ? b->value : flow_top();
        }
        case TESS_EXPR_UNARY: {
            flow_interval v = flow_eval(f, e->as.unary.operand);
            if (e->as.unary.op == TESS_UN_NEG && v.known &&
                v.lo != INT64_MIN)
                return flow_range(-v.hi, -v.lo);
            return flow_top();
        }
        case TESS_EXPR_BINARY: {
            flow_interval l = flow_eval(f, e->as.binary.lhs);
            flow_interval r = flow_eval(f, e->as.binary.rhs);
            switch (e->as.binary.op) {
                case TESS_BIN_ADD:
                    if (l.known && r.known &&
                        flow_iv_overflows((terra_wide)l.lo + r.lo,
                                          (terra_wide)l.hi + r.hi))
                        flow_report_overflow(f, e);
                    return flow_add_iv(l, r);
                case TESS_BIN_SUB:
                    if (l.known && r.known &&
                        flow_iv_overflows((terra_wide)l.lo - r.hi,
                                          (terra_wide)l.hi - r.lo))
                        flow_report_overflow(f, e);
                    return flow_sub_iv(l, r);
                case TESS_BIN_MUL:
                    if (l.known && r.known) {
                        terra_wide p0 = (terra_wide)l.lo * r.lo;
                        terra_wide p1 = (terra_wide)l.lo * r.hi;
                        terra_wide p2 = (terra_wide)l.hi * r.lo;
                        terra_wide p3 = (terra_wide)l.hi * r.hi;
                        terra_wide lo = p0, hi = p0;
                        if (p1 < lo) lo = p1; if (p1 > hi) hi = p1;
                        if (p2 < lo) lo = p2; if (p2 > hi) hi = p2;
                        if (p3 < lo) lo = p3; if (p3 > hi) hi = p3;
                        if (flow_iv_overflows(lo, hi)) flow_report_overflow(f, e);
                    }
                    return flow_mul_iv(l, r);
                case TESS_BIN_DIV:
                    if (l.known && r.known && !(r.lo <= 0 && r.hi >= 0)) {
                        terra_wide q0 = (terra_wide)l.lo / r.lo;
                        terra_wide q1 = (terra_wide)l.lo / r.hi;
                        terra_wide q2 = (terra_wide)l.hi / r.lo;
                        terra_wide q3 = (terra_wide)l.hi / r.hi;
                        terra_wide lo = q0, hi = q0;
                        if (q1 < lo) lo = q1; if (q1 > hi) hi = q1;
                        if (q2 < lo) lo = q2; if (q2 > hi) hi = q2;
                        if (q3 < lo) lo = q3; if (q3 > hi) hi = q3;
                        if (flow_iv_overflows(lo, hi)) flow_report_overflow(f, e);
                    }
                    if (r.known && r.lo == 0 && r.hi == 0) {
                        char why[640];
                        snprintf(why, sizeof why,
                                 "The divisor's value range is exactly [0, 0] "
                                 "on every path reaching this operation. "
                                 "--verify computes those ranges from the "
                                 "surrounding assignments and conditions, so "
                                 "the denominator can only be zero here. Guard "
                                 "it with `if (d != 0)` or fix the expression "
                                 "that makes it zero.");
                        report_why(f->s, e->start, e->end, why,
                                   "E2002: division by zero is guaranteed here");
                    }
                    return flow_div_iv(l, r);
                case TESS_BIN_MOD:
                    if (r.known && r.lo == 0 && r.hi == 0) {
                        char why[640];
                        snprintf(why, sizeof why,
                                 "The divisor's value range is exactly [0, 0] "
                                 "on every path reaching this operation, so "
                                 "the remainder is undefined. Guard it with "
                                 "`if (d != 0)` first.");
                        report_why(f->s, e->start, e->end, why,
                                   "E2002: division by zero is guaranteed here");
                    }
                    return flow_top();
                case TESS_BIN_SHL:
                case TESS_BIN_SHR:
                    if (r.known && (r.hi < 0 || r.lo >= 64)) {
                        char why[640];
                        snprintf(why, sizeof why,
                                 "The shift count is in [%lld, %lld], but C "
                                 "only defines shifts by 0 to 63. A negative "
                                 "or oversized count is undefined behaviour, "
                                 "so clamp it before shifting.",
                                 (long long)r.lo, (long long)r.hi);
                        report_why(f->s, e->start, e->end, why,
                                   "E2003: shift count is out of range");
                    }
                    return flow_top();
                default:
                    return flow_top();
            }
        }
        case TESS_EXPR_TERNARY: {
            (void)flow_eval(f, e->as.ternary.cond);
            flow_interval a = flow_eval(f, e->as.ternary.then_expr);
            flow_interval b = flow_eval(f, e->as.ternary.else_expr);
            return flow_join_iv(a, b);
        }
        case TESS_EXPR_INDEX:
            (void)flow_eval(f, e->as.index.object);
            flow_check_index(f, e);
            return flow_top();
        case TESS_EXPR_SLICE:
            (void)flow_eval(f, e->as.slice.object);
            if (e->as.slice.start != NULL) (void)flow_eval(f, e->as.slice.start);
            if (e->as.slice.end != NULL) (void)flow_eval(f, e->as.slice.end);
            return flow_top();
        case TESS_EXPR_MEMBER:
            (void)flow_eval(f, e->as.member.object);
            return flow_top();
        case TESS_EXPR_ARRAY:
            for (size_t i = 0; i < e->as.array.count; i++)
                (void)flow_eval(f, e->as.array.items[i]);
            return flow_top();
        case TESS_EXPR_RECORD_INIT:
            for (size_t i = 0; i < e->as.record_init.count; i++)
                (void)flow_eval(f, e->as.record_init.values[i]);
            return flow_top();
        case TESS_EXPR_CALL: {
            if (e->as.call.callee != NULL &&
                e->as.call.callee->kind == TESS_EXPR_IDENT &&
                strcmp(e->as.call.callee->as.ident, "len") == 0 &&
                e->as.call.arg_count == 1) {
                int64_t len = 0;
                if (flow_length_of(f, e->as.call.args[0], &len))
                    return flow_const(len);
            }
            for (size_t i = 0; i < e->as.call.arg_count; i++)
                (void)flow_eval(f, e->as.call.args[i]);
            return flow_top();
        }
        case TESS_EXPR_ASSIGN: {
            flow_interval v = flow_eval(f, e->as.assign.value);
            if (e->as.assign.target != NULL &&
                e->as.assign.target->kind == TESS_EXPR_IDENT)
                flow_set_scalar(&f->env, e->as.assign.target->as.ident, v);
            else
                (void)flow_eval(f, e->as.assign.target);
            return v;
        }
        default:
            return flow_top();
    }
}

static tess_binary_op flow_invert(tess_binary_op op) {
    switch (op) {
        case TESS_BIN_LT: return TESS_BIN_GE;
        case TESS_BIN_LE: return TESS_BIN_GT;
        case TESS_BIN_GT: return TESS_BIN_LE;
        case TESS_BIN_GE: return TESS_BIN_LT;
        case TESS_BIN_EQ: return TESS_BIN_NE;
        case TESS_BIN_NE: return TESS_BIN_EQ;
        default: return op;
    }
}

static bool flow_refine(flow_state *f, tess_expr *cond, bool truth) {
    if (cond == NULL) return true;
    if (cond->kind == TESS_EXPR_BOOL)
        return cond->as.bool_value == truth;
    if (cond->kind != TESS_EXPR_BINARY) return true;
    tess_binary_op op = cond->as.binary.op;
    tess_expr *lhs = cond->as.binary.lhs;
    tess_expr *rhs = cond->as.binary.rhs;
    if (op == TESS_BIN_AND && truth)
        return flow_refine(f, lhs, true) && flow_refine(f, rhs, true);
    if (op == TESS_BIN_OR && !truth)
        return flow_refine(f, lhs, false) && flow_refine(f, rhs, false);
    if (op != TESS_BIN_EQ && op != TESS_BIN_NE && op != TESS_BIN_LT &&
        op != TESS_BIN_LE && op != TESS_BIN_GT && op != TESS_BIN_GE)
        return true;

    tess_expr *var_e = NULL;
    tess_expr *bound_e = NULL;
    if (lhs != NULL && lhs->kind == TESS_EXPR_IDENT) {
        var_e = lhs;
        bound_e = rhs;
    } else if (rhs != NULL && rhs->kind == TESS_EXPR_IDENT) {
        var_e = rhs;
        bound_e = lhs;
        switch (op) {
            case TESS_BIN_LT: op = TESS_BIN_GT; break;
            case TESS_BIN_LE: op = TESS_BIN_GE; break;
            case TESS_BIN_GT: op = TESS_BIN_LT; break;
            case TESS_BIN_GE: op = TESS_BIN_LE; break;
            default: break;
        }
    }
    if (var_e == NULL) return true;
    flow_interval bound = flow_eval(f, bound_e);
    flow_binding *b = flow_lookup(&f->env, var_e->as.ident);
    flow_interval cur = b != NULL ? b->value : flow_top();
    flow_interval target = cur;
    bool constrain = false;
    if (op == TESS_BIN_EQ) {
        target = flow_intersect(cur, bound);
        constrain = true;
    } else if (op == TESS_BIN_NE) {
        if (!truth) {
            target = flow_intersect(cur, bound);
            constrain = true;
        }
    } else {
        tess_binary_op eff = truth ? op : flow_invert(op);
        if (bound.known) switch (eff) {
            case TESS_BIN_LT:
                if (bound.hi > INT64_MIN) {
                    target = flow_intersect(cur,
                                            flow_range(INT64_MIN, bound.hi - 1));
                    constrain = true;
                }
                break;
            case TESS_BIN_LE:
                target = flow_intersect(cur, flow_range(INT64_MIN, bound.hi));
                constrain = true;
                break;
            case TESS_BIN_GT:
                if (bound.lo < INT64_MAX) {
                    target = flow_intersect(cur,
                                            flow_range(bound.lo + 1, INT64_MAX));
                    constrain = true;
                }
                break;
            case TESS_BIN_GE:
                target = flow_intersect(cur, flow_range(bound.lo, INT64_MAX));
                constrain = true;
                break;
            default:
                break;
        }
    }
    if (!constrain) return true;
    if (flow_is_empty(target)) return false;
    if (b != NULL) b->value = target;
    return true;
}

static void flow_add_break(flow_loop *lp, flow_env *env) {
    if (lp == NULL) return;
    flow_env copy = flow_clone(env);
    if (!lp->has_breaks) {
        lp->breaks = copy;
        lp->has_breaks = true;
    } else {
        lp->breaks = flow_join_env(&lp->breaks, &copy);
    }
}

static void flow_add_continue(flow_loop *lp, flow_env *env) {
    if (lp == NULL) return;
    flow_env copy = flow_clone(env);
    if (!lp->has_continues) {
        lp->continues = copy;
        lp->has_continues = true;
    } else {
        lp->continues = flow_join_env(&lp->continues, &copy);
    }
}

static flow_env flow_join_path(flow_env *acc, bool has_acc, flow_env *path,
                               bool has_path) {
    if (has_acc && has_path) return flow_join_env(acc, path);
    if (has_acc) return *acc;
    if (has_path) return *path;
    return *acc;
}

static bool flow_stmt(flow_state *f, tess_stmt *st) {
    if (f == NULL || st == NULL) return true;
    if (f->budget-- <= 0) return true;
    switch (st->kind) {
        case TESS_STMT_BLOCK:
            for (size_t i = 0; i < st->as.block.count; i++)
                if (!flow_stmt(f, st->as.block.items[i])) return false;
            return true;
        case TESS_STMT_ASSIGN: {
            flow_interval v = flow_eval(f, st->as.assign.value);
            tess_expr *t = st->as.assign.target;
            if (t != NULL && t->kind == TESS_EXPR_IDENT) {
                flow_set_scalar(&f->env, t->as.ident, v);
                int64_t len = 0;
                if (st->as.assign.declared_type != NULL &&
                    flow_type_length(st->as.assign.declared_type, &len))
                    flow_set_array(&f->env, t->as.ident, len);
                else if (flow_length_of(f, st->as.assign.value, &len))
                    flow_set_array(&f->env, t->as.ident, len);
            } else if (t != NULL) {
                (void)flow_eval(f, t);
            }
            return true;
        }
        case TESS_STMT_EXPR:
            (void)flow_eval(f, st->as.expr);
            return true;
        case TESS_STMT_IF: {
            (void)flow_eval(f, st->as.if_stmt.cond);
            flow_env base = f->env;
            flow_state t = {f->s, flow_clone(&base), f->loop, false, f->budget};
            bool then_reach = flow_refine(&t, st->as.if_stmt.cond, true) &&
                              flow_stmt(&t, st->as.if_stmt.then_branch);
            flow_state e = {f->s, flow_clone(&base), f->loop, false, f->budget};
            bool else_reach = true;
            if (st->as.if_stmt.else_branch != NULL)
                else_reach = flow_refine(&e, st->as.if_stmt.cond, false) &&
                             flow_stmt(&e, st->as.if_stmt.else_branch);
            else
                (void)flow_refine(&e, st->as.if_stmt.cond, false);
            f->budget = t.budget < e.budget ? t.budget : e.budget;
            if (then_reach && else_reach) f->env = flow_join_env(&t.env, &e.env);
            else if (then_reach) f->env = t.env;
            else if (else_reach) f->env = e.env;
            else return false;
            return true;
        }
        case TESS_STMT_WHILE: {
            tess_expr *cond = st->as.while_stmt.cond;
            (void)flow_eval(f, cond);
            flow_env entry = f->env;
            flow_env header = flow_clone(&entry);
            flow_loop lp = {0};
            for (int iter = 0; iter < 5; iter++) {
                flow_state b = {f->s, flow_clone(&header), &lp, false, f->budget};
                bool reach = flow_refine(&b, cond, true);
                if (reach) {
                    (void)flow_eval(&b, cond);
                    (void)flow_stmt(&b, st->as.while_stmt.body);
                }
                f->budget = b.budget;
                bool has_back = reach && !b.terminated;
                flow_env back = flow_join_path(&b.env, has_back,
                                               &lp.continues,
                                               lp.has_continues);
                has_back = has_back || lp.has_continues;
                flow_env next = has_back ? flow_join_env(&entry, &back)
                                         : flow_clone(&entry);
                if (flow_same_env(&header, &next)) { header = next; break; }
                header = flow_widen_env(&header, &next);
            }
            flow_state x = {f->s, header, NULL, false, f->budget};
            bool can_exit = flow_refine(&x, cond, false);
            flow_env exit = x.env;
            if (lp.has_breaks)
                exit = can_exit ? flow_join_env(&exit, &lp.breaks) : lp.breaks;
            else if (!can_exit)
                return false;
            f->env = exit;
            return true;
        }
        case TESS_STMT_FOR: {
            if (st->as.for_stmt.foreach) {
                (void)flow_eval(f, st->as.for_stmt.iterable);
                flow_env entry = f->env;
                flow_loop lp = {0};
                flow_state b = {f->s, flow_clone(&entry), &lp, false, f->budget};
                flow_set_scalar(&b.env, st->as.for_stmt.foreach_var,
                                flow_top());
                (void)flow_stmt(&b, st->as.for_stmt.body);
                f->budget = b.budget;
                flow_env after = b.terminated ? entry : b.env;
                if (lp.has_breaks) after = flow_join_env(&after, &lp.breaks);
                if (lp.has_continues)
                    after = flow_join_env(&after, &lp.continues);
                f->env = after;
                return true;
            }
            if (!flow_stmt(f, st->as.for_stmt.init)) return false;
            flow_env entry = f->env;
            flow_env header = flow_clone(&entry);
            flow_loop lp = {0};
            for (int iter = 0; iter < 5; iter++) {
                flow_state b = {f->s, flow_clone(&header), &lp, false, f->budget};
                bool reach = st->as.for_stmt.condition == NULL ||
                             flow_refine(&b, st->as.for_stmt.condition, true);
                if (reach && st->as.for_stmt.condition != NULL)
                    (void)flow_eval(&b, st->as.for_stmt.condition);
                if (reach)
                    (void)flow_stmt(&b, st->as.for_stmt.body);
                f->budget = b.budget;
                bool has_back = reach && !b.terminated;
                flow_env back = flow_join_path(&b.env, has_back,
                                               &lp.continues,
                                               lp.has_continues);
                has_back = has_back || lp.has_continues;
                if (has_back && st->as.for_stmt.step != NULL) {
                    flow_state stp = {f->s, back, &lp, false, f->budget};
                    (void)flow_eval(&stp, st->as.for_stmt.step);
                    back = stp.env;
                    f->budget = stp.budget;
                }
                flow_env next = has_back ? flow_join_env(&entry, &back)
                                         : flow_clone(&entry);
                if (flow_same_env(&header, &next)) { header = next; break; }
                header = flow_widen_env(&header, &next);
            }
            flow_state x = {f->s, header, NULL, false, f->budget};
            bool can_exit = st->as.for_stmt.condition != NULL &&
                            flow_refine(&x, st->as.for_stmt.condition, false);
            flow_env exit = x.env;
            if (lp.has_breaks)
                exit = can_exit ? flow_join_env(&exit, &lp.breaks) : lp.breaks;
            else if (!can_exit)
                return false;
            f->env = exit;
            return true;
        }
        case TESS_STMT_UNSAFE:
            return flow_stmt(f, st->as.unsafe_body);
        case TESS_STMT_PARALLEL:
            return flow_stmt(f, st->as.parallel_body);
        case TESS_STMT_RETURN:
            if (st->as.ret != NULL) (void)flow_eval(f, st->as.ret);
            return false;
        case TESS_STMT_BREAK:
            flow_add_break(f->loop, &f->env);
            return false;
        case TESS_STMT_CONTINUE:
            flow_add_continue(f->loop, &f->env);
            return false;
        default:
            return true;
    }
}

static void flow_run_body(tess_sema *s, tess_param *params, size_t param_count,
                          tess_stmt *body) {
    if (s == NULL || body == NULL) return;
    flow_env env = {0};
    env.arena = &s->program->arena;
    for (size_t i = 0; i < param_count; i++) {
        tess_param *prm = &params[i];
        if (prm->name == NULL) continue;
        flow_set_scalar(&env, prm->name, flow_top());
        int64_t len = 0;
        if (flow_type_length(prm->type, &len))
            flow_set_array(&env, prm->name, len);
    }
    flow_state f = {s, env, NULL, false, 200000};
    (void)flow_stmt(&f, body);
}

static void flow_run_program(tess_sema *s, tess_program *program) {
    /* Top-level statements run in order as the body of main, sharing one
     * environment. */
    flow_env top = {0};
    top.arena = &s->program->arena;
    flow_state tf = {s, top, NULL, false, 200000};
    for (size_t i = 0; i < program->count && !s->failed; i++) {
        tess_stmt *st = program->items[i];
        if (st == NULL) continue;
        if (st->kind == TESS_STMT_FN && !st->as.fn.external)
            flow_run_body(s, st->as.fn.params, st->as.fn.param_count,
                          st->as.fn.fn_body);
        else if (st->kind == TESS_STMT_CLASS && st->as.class_decl != NULL) {
            tess_class *cls = st->as.class_decl;
            for (size_t j = 0; j < cls->method_count && !s->failed; j++)
                flow_run_body(s, cls->methods[j].params,
                              cls->methods[j].param_count,
                              cls->methods[j].body);
        } else if (st->kind != TESS_STMT_RECORD &&
                   st->kind != TESS_STMT_IMPORT &&
                   st->kind != TESS_STMT_LINK) {
            (void)flow_stmt(&tf, st);
        }
    }
}

bool tess_sema_check_mode(tess_program *program, const char *src, size_t srclen,
                         const char *path, bool safe_mode, bool verify_mode,
                         int warning_level) {
    return tess_sema_check_mode_fix(program, src, srclen, path, safe_mode,
                                    verify_mode, warning_level, NULL);
}

bool tess_sema_check_mode_fix(tess_program *program, const char *src,
                              size_t srclen, const char *path, bool safe_mode,
                              bool verify_mode, int warning_level,
                              tess_fix *fix) {
    if (fix != NULL) fix->valid = false;
    if (program == NULL) return false;

    tess_sema s = {0};
    s.program = program;
    s.src  = src  ? src  : "";
    s.srclen = src ? srclen : 0;
    s.path = path ? path : "<input>";
    s.safe_mode = safe_mode;
    s.warning_level = warning_level;
    /* A file-level `unsafe;` opt-in makes every statement an unchecked
     * boundary, exactly like wrapping the file in `unsafe { }`. */
    if (program->unsafe_all) s.unsafe_depth = 1;

    /* Global scope */
    tess_scope global;
    if (!push_scope(&s, &global, false)) {
        return false; /* nothing to free: the table was never allocated */
    }

    /* Register built-in functions */
    bool builtins_ok =
        scope_define(s.scope, "put",    SYM_BUILTIN, TYPE_NULL, NULL, 0, true) &&
        scope_define(s.scope, "assert", SYM_BUILTIN, TYPE_NULL, NULL, 1, false) &&
        scope_define(s.scope, "len",    SYM_BUILTIN, TYPE_INT, NULL, 1, false) &&
        scope_define(s.scope, "str",    SYM_BUILTIN, TYPE_STR, NULL, 1, false) &&
        scope_define(s.scope, "int",    SYM_BUILTIN, TYPE_INT, NULL, 1, false) &&
        scope_define(s.scope, "float",  SYM_BUILTIN, TYPE_FLOAT, NULL, 1, false) &&
        scope_define(s.scope, "print",  SYM_BUILTIN, TYPE_NULL, NULL, 0, true) &&
        scope_define(s.scope, "input",  SYM_BUILTIN, TYPE_STR, NULL, 0, false) &&
        scope_define(s.scope, "putln",  SYM_BUILTIN, TYPE_NULL, NULL, 0, true) &&
        scope_define(s.scope, "join",   SYM_BUILTIN, TYPE_STR, NULL, 2, false) &&
        scope_define(s.scope, "secure_zero", SYM_BUILTIN, TYPE_NULL, NULL, 1, false) &&
        scope_define(s.scope, "int_from_str",   SYM_BUILTIN, TYPE_BOOL, NULL, 2, false) &&
        scope_define(s.scope, "float_from_str", SYM_BUILTIN, TYPE_BOOL, NULL, 2, false) &&
        scope_define(s.scope, "weak",   SYM_BUILTIN, TYPE_NULL, NULL, 1, false) &&
        scope_define(s.scope, "strong", SYM_BUILTIN, TYPE_NULL, NULL, 1, false) &&
        scope_define(s.scope, "collect", SYM_BUILTIN, TYPE_NULL, NULL, 0, false) &&
        scope_define(s.scope, "spawn",  SYM_BUILTIN, TYPE_NULL, NULL, 1, true) &&
        scope_define(s.scope, "wait",   SYM_BUILTIN, TYPE_NULL, NULL, 1, false) &&
        scope_define(s.scope, "channel", SYM_BUILTIN, TYPE_POINTER, NULL, 1, false);

    /* Built-in native modules available for `import`. */
    const char *native_modules[] = {"math", "c", "std", "libc"};
    for (size_t i = 0; builtins_ok &&
         i < sizeof native_modules / sizeof native_modules[0]; i++) {
        builtins_ok = module_table_add(&s.modules, native_modules[i],
                                       native_modules[i], true);
    }
    if (!builtins_ok) {
        report(&s, 0, 0, "out of memory while registering built-ins");
    }

    /* Pass 1: pre-declare classes for forward type references. Functions are
     * collected in a separate pass below for the same source-order freedom. */
    for (size_t i = 0; i < program->count && !s.failed; i++) {
        tess_stmt *st = program->items[i];
        if (st == NULL) continue;
        if (st->kind == TESS_STMT_CLASS) {
            tess_class *cls = st->as.class_decl;
            if (record_decl_find(&s, cls->name) != NULL ||
                !scope_define(s.scope, cls->name, SYM_CLASS, TYPE_CLASS, cls, -1, false)) {
                char msg[256];
                snprintf(msg, sizeof msg, "duplicate type name `%s`",
                         cls->name);
                uint32_t prior_start = 0, prior_end = 0;
                for (size_t j = 0; j < i; j++) {
                    tess_stmt *prior = program->items[j];
                    const char *other = NULL;
                    if (prior && prior->kind == TESS_STMT_CLASS &&
                        prior->as.class_decl)
                        other = prior->as.class_decl->name;
                    else if (prior && prior->kind == TESS_STMT_RECORD &&
                             prior->as.record_decl)
                        other = prior->as.record_decl->name;
                    if (other && strcmp(other, cls->name) == 0) {
                        prior_start = prior->start;
                        prior_end = prior->end;
                        break;
                    }
                }
                report_full(&s, cls->start, cls->end, prior_start, prior_end,
                            "first declared here", msg);
                break;
            }
        }
    }

    /* Mark functions whose implementation crosses an unchecked boundary so
     * safe callers must opt into that contract as well. */
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *st = program->items[i];
        if (st == NULL) continue;
        if (st->kind == TESS_STMT_CLASS && st->as.class_decl != NULL) {
            tess_class *cls = st->as.class_decl;
            for (size_t j = 0; j < cls->method_count; j++)
                cls->methods[j].requires_unsafe =
                    stmt_contains_unsafe(cls->methods[j].body);
        }
    }

    /* Pass 2: check all statements */
    for (size_t i = 0; i < program->count && !s.failed; i++) {
        tess_stmt *st = program->items[i];
        if (!st || st->kind != TESS_STMT_FN) continue;
        for (size_t j = 0; j < i; j++) {
            tess_stmt *prior = program->items[j];
            if (prior && prior->kind == TESS_STMT_FN &&
                strcmp(prior->as.fn.name, st->as.fn.name) == 0) {
                report_full(&s, st->start, st->end, prior->start, prior->end,
                            "first declared here", "duplicate function name");
                break;
            }
        }
        if (!s.failed && fn_table_add(&s.fns, NULL, st->as.fn.name,
                                      st->as.fn.ret_type,
                                      st->as.fn.params,
                                      st->as.fn.param_count,
                                      st->as.fn.variadic,
                                      st->as.fn.external,
                                      st->as.fn.is_unsafe ||
                                      stmt_contains_unsafe(st->as.fn.fn_body))) {
            tess_fn_entry *entry = fn_table_find(&s.fns, NULL, st->as.fn.name);
            if (entry != NULL) entry->is_async = st->as.fn.is_async;
        } else if (!s.failed) {
            report(&s, st->start, st->end,
                   "out of memory while declaring function");
        }
    }
    for (size_t i = 0; i < program->count && !s.failed; i++) {
        check_stmt(&s, program->items[i]);
    }

    if (!s.failed && verify_mode) flow_run_program(&s, program);

    if (fix != NULL && s.failed && s.has_fix) {
        fix->valid = true;
        fix->start = s.fix_start;
        fix->end = s.fix_end;
        memcpy(fix->replacement, s.fix_text, sizeof fix->replacement);
    }

    if (!s.failed && s.lazy_import_count != 0) {
        size_t old_count = program->count;
        tess_stmt **items = tess_arena_alloc(
            &program->arena,
            (old_count + s.lazy_import_count) * sizeof *items);
        if (items != NULL) {
            if (old_count != 0)
                memcpy(items, program->items, old_count * sizeof *items);
            program->items = items;
            for (size_t i = 0; i < s.lazy_import_count; i++) {
                tess_stmt *imp =
                    tess_arena_alloc(&program->arena, sizeof *imp);
                if (imp == NULL) break;
                memset(imp, 0, sizeof *imp);
                imp->kind = TESS_STMT_IMPORT;
                imp->as.import.module =
                    tess_arena_strndup(&program->arena, "c", 1);
                imp->as.import.path = s.lazy_imports[i].path;
                imp->as.import.alias = s.lazy_imports[i].alias;
                program->items[program->count++] = imp;
            }
        }
    }

    bool ok = !s.failed;
    pop_scope(&s);
    module_table_destroy(&s.modules);
    fn_table_destroy(&s.fns);
    tess_c_header_set_free(&s.header_fns);
    return ok;
}

bool tess_sema_check(tess_program *program, const char *src, size_t srclen,
                      const char *path) {
    return tess_sema_check_mode(program, src, srclen, path, false, false, 0);
}
