#include "c99_codegen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <inttypes.h>
#include <limits.h>
#include "../../constants.h"

/* Runtime helpers referenced by the generated program. Bits are set at
 * emission time, when the argument types are already known, and the runtime
 * block is built from this mask after the program body is generated. */
/* Runtime helper bitmask. `#define`s (not an enum) so bits above 31 stay
 * well-defined; the mask is stored as unsigned long long. */
#define RT_PUT_INT    (1ull << 0)
#define RT_PUT_FLOAT  (1ull << 1)
#define RT_PUT_STR    (1ull << 2)
#define RT_CONCAT     (1ull << 3)
#define RT_LEN        (1ull << 4)
#define RT_STR_INT    (1ull << 5)
#define RT_STR_FLOAT  (1ull << 6)
#define RT_INT_FLOAT  (1ull << 7)
#define RT_INT_STR    (1ull << 8)
#define RT_FLOAT_INT  (1ull << 9)
#define RT_FLOAT_STR  (1ull << 10)
#define RT_ASSERT     (1ull << 11)
#define RT_INPUT      (1ull << 12)
#define RT_PUT_LEN    (1ull << 13)
#define RT_STR_AT     (1ull << 14)
#define RT_STR_FIND   (1ull << 15)
#define RT_STR_COUNT  (1ull << 16)
#define RT_STR_CONTAINS (1ull << 17)
#define RT_STR_STARTS (1ull << 18)
#define RT_STR_ENDS   (1ull << 19)
#define RT_STR_ISEMPTY (1ull << 20)
#define RT_STR_UPPER  (1ull << 21)
#define RT_STR_LOWER  (1ull << 22)
#define RT_STR_TRIM   (1ull << 23)
#define RT_STR_REPLACE (1ull << 24)
#define RT_STR_REVERSE (1ull << 25)
#define RT_STR_REPEAT (1ull << 26)
#define RT_STR_SUBSTR (1ull << 27)
#define RT_PANIC      (1ull << 28)
#define RT_STR_SPLIT  (1ull << 29)
#define RT_STR_JOIN   (1ull << 30)
#define RT_INT_TRY_STR  (1ull << 31)
#define RT_FLOAT_TRY_STR (1ull << 32)
#define RT_SECURE_ZERO (1ull << 33)

/* Builtin string methods, dispatched as `receiver.method(args)` calls on
 * string receivers. `helper` is the emitted C function; `ret_str` marks
 * methods whose result is itself a string value (char*), used to keep
 * chains like `s.trim().len()` and `put(s.upper())` string-dispatched. */
typedef struct {
    const char *name;
    const char *helper;
    unsigned long long flag;
    bool ret_str;
} c99_str_method;

static const char *module_resolve(c99_codegen *gen, const char *alias);

static const c99_str_method c99_str_methods[] = {
    {"len",         "terra_len",           RT_LEN,           false},
    {"at",          "terra_str_at",        RT_STR_AT,        false},
    {"find",        "terra_str_find",      RT_STR_FIND,      false},
    {"count",       "terra_str_count",     RT_STR_COUNT,     false},
    {"is_empty",    "terra_str_is_empty",  RT_STR_ISEMPTY,   false},
    {"contains",    "terra_str_contains",  RT_STR_CONTAINS,  false},
    {"starts_with", "terra_str_starts",    RT_STR_STARTS,    false},
    {"ends_with",   "terra_str_ends",      RT_STR_ENDS,      false},
    {"upper",       "terra_str_upper",     RT_STR_UPPER,     true},
    {"lower",       "terra_str_lower",     RT_STR_LOWER,     true},
    {"trim",        "terra_str_trim",      RT_STR_TRIM,      true},
    {"replace",     "terra_str_replace",   RT_STR_REPLACE,   true},
    {"reverse",     "terra_str_reverse",   RT_STR_REVERSE,   true},
    {"repeat",      "terra_str_repeat",    RT_STR_REPEAT,    true},
    {"substr",      "terra_str_substr",    RT_STR_SUBSTR,    true},
    /* split returns a slice of strings, not a string value, so chains
     * through it dispatch as slice expressions. */
    {"split",       "terra_str_split",     RT_STR_SPLIT,     false},
};

static const c99_str_method *c99_str_method_lookup(const char *name) {
    if (name == NULL) return NULL;
    for (size_t i = 0; i < sizeof c99_str_methods / sizeof c99_str_methods[0];
         i++) {
        if (strcmp(c99_str_methods[i].name, name) == 0) {
            return &c99_str_methods[i];
        }
    }
    return NULL;
}

/* C99 <math.h> surface exposed through the `math` module. `min`/`max`/`abs`
 * have no direct C names for doubles, so they map to fmin/fmax/fabs. */
static bool c99_is_math_function(const char *name) {
    if (name == NULL) return false;
    static const char *const fns[] = {
        "sqrt", "pow", "floor", "ceil", "round", "fabs", "abs",
        "min", "max", "exp", "log", NULL
    };
    for (size_t i = 0; fns[i] != NULL; i++) {
        if (strcmp(fns[i], name) == 0) return true;
    }
    return false;
}

static const char *c99_math_c_name(const char *name) {
    if (strcmp(name, "abs") == 0) return "fabs";
    if (strcmp(name, "min") == 0) return "fmin";
    if (strcmp(name, "max") == 0) return "fmax";
    return name;
}

/**
 * @brief Ensure buffer has enough space
 */
static bool ensure_capacity(c99_codegen *gen, size_t extra) {
    if (!gen || extra == 0) return true;
    /* Include one byte for the trailing NUL and reject arithmetic wraparound
     * before computing the new allocation size. */
    if (extra > SIZE_MAX - gen->size - 1) return false;
    size_t needed = gen->size + extra + 1;
    if (needed > gen->capacity) {
        size_t new_capacity = gen->capacity ? gen->capacity : 64;
        while (new_capacity < needed) {
            if (new_capacity > SIZE_MAX / 2) {
                new_capacity = needed;
                break;
            }
            new_capacity *= 2;
        }
        char *nb = realloc(gen->buffer, new_capacity);
        if (!nb) return false;
        gen->buffer = nb;
        gen->capacity = new_capacity;
    }
    return true;
}

/**
 * @brief Internal helper: append string to buffer
 */
static bool append_str(c99_codegen *gen, const char *str) {
    if (!gen || !str) { if (gen) gen->failed = true; return false; }
    
    size_t len = strlen(str);
    if (!ensure_capacity(gen, len)) { gen->failed = true; return false; }
    
    memcpy(gen->buffer + gen->size, str, len);
    gen->size += len;
    return true;
}

/**
 * @brief Internal helper: append formatted string
 */
#if defined(__GNUC__) || defined(__clang__)
#define TERRA_PRINTF_LIKE(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define TERRA_PRINTF_LIKE(fmt, args)
#endif

static bool append_fprintf(c99_codegen *gen, const char *format, ...)
    TERRA_PRINTF_LIKE(2, 3);
static bool append_fprintf(c99_codegen *gen, const char *format, ...) {
    if (!gen || !format) return false;
    
    va_list args;
    va_start(args, format);
    
    // First pass: determine required size
    int written = vsnprintf(NULL, 0, format, args);
    va_end(args);
    
    if (written < 0) {
        if (gen) gen->failed = true;
        return false;
    }
    
    size_t needed = (size_t)written + 1;
    if (!ensure_capacity(gen, needed)) {
        gen->failed = true;
        return false;
    }
    
    va_start(args, format);
    int actual_written = vsnprintf(gen->buffer + gen->size, gen->capacity - gen->size, format, args);
    va_end(args);
    
    if (actual_written < 0) { gen->failed = true; return false; }
    gen->size += (size_t)actual_written;
    return true;
}

/**
 * @brief Internal helper: add indentation
 */
/* Emit a Tesseract string literal as a valid C string literal, escaping every
 * byte that is not safely printable ASCII. */
static void append_c_string_literal(c99_codegen *gen, const char *data,
                                    size_t len) {
    if (data == NULL && len != 0) {
        gen->failed = true;
        return;
    }
    append_str(gen, "\"");
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        switch (c) {
            case '"': append_str(gen, "\\\""); break;
            case '\\': append_str(gen, "\\\\"); break;
            case '\n': append_str(gen, "\\n"); break;
            case '\t': append_str(gen, "\\t"); break;
            case '\r': append_str(gen, "\\r"); break;
            default:
                if (c == 0) {
                    append_str(gen, "\\000");
                } else if (c < 0x20 || c >= 0x7f) {
                    char buf[8];
                    snprintf(buf, sizeof buf, "\\%03o", c);
                    append_str(gen, buf);
                } else {
                    char buf[2] = { (char)c, '\0' };
                    append_str(gen, buf);
                }
                break;
        }
    }
    append_str(gen, "\"");
}

static void append_indent(c99_codegen *gen) {
    int level = gen->indent_level > 256 ? 256 : gen->indent_level;
    for (int i = 0; i < level; i++) {
        append_str(gen, "    ");  // 4-space indent
    }
}

static void reset_function_state(c99_codegen *gen) {
    /* Name/type tracking is local to one generated C function. */
    gen->declared_count = 0;
    gen->var_count = 0;
    gen->owned_count = 0;
    gen->in_function = false;
    gen->fn_returns_void = false;
    gen->fn_return_type = NULL;
}

/* C reserves a set of keywords the Tesseract lexer does not, so a Tesseract
 * identifier may collide with one. Emit such names with a trailing underscore
 * to keep the generated C valid. */
static bool is_c_keyword(const char *name) {
    static const char *const keywords[] = {
        "auto", "break", "case", "char", "const", "continue", "default",
        "do", "double", "else", "enum", "extern", "float", "for", "goto",
        "if", "inline", "int", "long", "register", "restrict", "return",
        "short", "signed", "sizeof", "static", "struct", "switch", "typedef",
        "union", "unsigned", "void", "volatile", "while", "_Bool",
    };
    if (name == NULL) return false;
    for (size_t i = 0; i < sizeof keywords / sizeof keywords[0]; i++) {
        if (strcmp(keywords[i], name) == 0) return true;
    }
    return false;
}

static void append_ident(c99_codegen *gen, const char *name) {
    append_str(gen, name);
    if (is_c_keyword(name)) append_str(gen, "_");
}

static bool safe_header_name(const char *header) {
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
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                     c == '.' || c == '+')) {
            return false;
        }
    }
}

static bool is_declared_var(c99_codegen *gen, const char *name) {
    for (size_t i = 0; i < gen->declared_count; i++) {
        if (strcmp(gen->declared[i], name) == 0) return true;
    }
    return false;
}

static void mark_declared_var(c99_codegen *gen, const char *name) {
    if (is_declared_var(gen, name)) return;
    if (gen->declared_count == gen->declared_cap) {
        size_t cap = gen->declared_cap == 0 ? 8 : gen->declared_cap * 2;
        char **arr = realloc(gen->declared, cap * sizeof(char*));
        if (!arr) { gen->failed = true; return; }
        gen->declared = arr;
        gen->declared_cap = cap;
    }
    gen->declared[gen->declared_count++] = (char*)name;
}

static const char* get_var_class(c99_codegen *gen, const char *name) {
    if (!gen || !name) return NULL;
    for (size_t i = 0; i < gen->var_count; i++) {
        if (strcmp(gen->var_names[i], name) == 0) return gen->var_classes[i];
    }
    return NULL;
}

/* Owned-reference bookkeeping for one generated function. */
static long owned_index(c99_codegen *gen, const char *name) {
    if (gen == NULL || name == NULL) return -1;
    for (size_t i = 0; i < gen->owned_count; i++) {
        if (strcmp(gen->owned_names[i], name) == 0) return (long)i;
    }
    return -1;
}

static bool mark_owned_var(c99_codegen *gen, const char *name,
                           const char *cls) {
    if (gen == NULL || name == NULL) return false;
    long idx = owned_index(gen, name);
    if (idx >= 0) {
        gen->owned_classes[idx] = (char*)cls;
        gen->owned_released[idx] = 0;
        gen->owned_stack[idx] = 0;
        return false;
    }
    if (gen->owned_count == gen->owned_cap) {
        size_t cap = gen->owned_cap == 0 ? 8 : gen->owned_cap * 2;
        char **names = realloc(gen->owned_names, cap * sizeof(char*));
        if (names == NULL) { gen->failed = true; return false; }
        gen->owned_names = names;
        char **classes = realloc(gen->owned_classes, cap * sizeof(char*));
        if (classes == NULL) { gen->failed = true; return false; }
        gen->owned_classes = classes;
        char *released = realloc(gen->owned_released, cap);
        if (released == NULL) { gen->failed = true; return false; }
        gen->owned_released = released;
        char *stack = realloc(gen->owned_stack, cap);
        if (stack == NULL) { gen->failed = true; return false; }
        gen->owned_stack = stack;
        gen->owned_cap = cap;
    }
    gen->owned_names[gen->owned_count] = (char*)name;
    gen->owned_classes[gen->owned_count] = (char*)cls;
    gen->owned_released[gen->owned_count] = 0;
    gen->owned_stack[gen->owned_count] = 0;
    gen->owned_count++;
    return true;
}

/* True when `name` still owns a live reference at this point. */
static bool owns_live_reference(c99_codegen *gen, const char *name) {
    long idx = owned_index(gen, name);
    return idx >= 0 && gen->owned_released[idx] == 0;
}

static bool is_record_name(c99_codegen *gen, const char *name);
static bool record_needs_rc(c99_codegen *gen, const char *name);

/* Emit the release matching an owned entry: classes use the RC helpers,
 * records use their generated release helper. */
static void append_owned_release(c99_codegen *gen, size_t idx) {
    const char *name = gen->owned_names[idx];
    const char *type = gen->owned_classes[idx];
    if (gen->owned_stack != NULL && gen->owned_stack[idx] != 0) {
        /* Fail closed: if the escape analysis was wrong, abort instead of
         * letting a pointer to a dead stack frame survive. */
        gen->runtime_used |= RT_PANIC;
        append_indent(gen);
        append_fprintf(gen,
            "if (terra_rc_count(%s) != 1) terra_panic(\"stack object escaped its scope\");\n",
            name);
        append_indent(gen);
        append_fprintf(gen, "terra_rc_release(%s);\n", name);
        gen->owned_released[idx] = 1;
        return;
    }
    append_indent(gen);
    if (type != NULL && is_record_name(gen, type))
        append_fprintf(gen, "%s_rc_release(&%s);\n", type, name);
    else
        append_fprintf(gen, "terra_rc_release(%s);\n", name);
    gen->owned_released[idx] = 1;
}

/* Release every live owned reference in reverse declaration order, as a C
 * scope exit would. */
static void release_all_owned(c99_codegen *gen) {
    for (size_t i = gen->owned_count; i > 0; i--) {
        long idx = (long)(i - 1);
        if (gen->owned_released[idx] != 0) continue;
        append_owned_release(gen, (size_t)idx);
    }
}

/* Release live owned references created since index `from`, then let the
 * caller truncate the table. Entries from outer scopes are never touched, so
 * a variable reassigned inside a block keeps its ownership in its own scope. */
static void release_owned_since(c99_codegen *gen, size_t from) {
    for (size_t i = gen->owned_count; i > from; i--) {
        size_t idx = i - 1;
        if (gen->owned_released[idx] != 0) continue;
        append_owned_release(gen, idx);
    }
}

/* A value that already carries a fresh owned reference (a construction, a
 * class-returning call, or a weak upgrade). Assigning it is a move; anything
 * else is a borrow that must be retained. */
static bool expr_is_builtin_call(tess_expr *e, const char *name) {
    return e != NULL && e->kind == TESS_EXPR_CALL &&
           e->as.call.callee != NULL &&
           e->as.call.callee->kind == TESS_EXPR_IDENT &&
           e->as.call.callee->as.ident != NULL &&
           strcmp(e->as.call.callee->as.ident, name) == 0;
}
static const char *construction_class(c99_codegen *gen, tess_expr *value);
static const char *await_element_type(c99_codegen *gen, tess_expr *e);
static bool is_class_name(c99_codegen *gen, const char *name);
static const char *fn_ret_type_name(c99_codegen *gen, const char *name);
static const char *method_ret_type_name(c99_codegen *gen, tess_expr *obj_expr,
                                        const char *method_name);
static bool expr_produces_owned(c99_codegen *gen, tess_expr *value) {
    if (value == NULL) return false;
    if (construction_class(gen, value) != NULL) return true;
    if (value->kind == TESS_EXPR_UNARY && value->as.unary.op == TESS_UN_AWAIT) {
        /* The task result is an owned reference already. */
        const char *element = await_element_type(gen, value->as.unary.operand);
        return element != NULL && is_class_name(gen, element);
    }
    if (value->kind != TESS_EXPR_CALL) return false;
    tess_expr *callee = value->as.call.callee;
    const char *ret = NULL;
    if (callee != NULL && callee->kind == TESS_EXPR_IDENT)
        ret = fn_ret_type_name(gen, callee->as.ident);
    else if (callee != NULL && callee->kind == TESS_EXPR_MEMBER)
        ret = method_ret_type_name(gen, callee->as.member.object,
                                   callee->as.member.name);
    if (ret != NULL && is_class_name(gen, ret)) return true;
    return ret != NULL && is_record_name(gen, ret) && record_needs_rc(gen, ret);
}

/* Conservative escape analysis for stack allocation (M3 prototype).
 *
 * `expr_escapes` answers whether `name` may leave the current block through
 * this expression. `object_position` is true while walking the object of a
 * member access or the base of an index, where the object itself is not used
 * as a value. `expose` is used for address-of: every occurrence counts.
 * Unknown constructs count as escapes, so a missed case only disables the
 * optimization, never allows a dangling reference. */
static bool expr_escapes(tess_expr *e, const char *name,
                         bool object_position, bool expose) {
    if (e == NULL) return false;
    switch (e->kind) {
        case TESS_EXPR_INT:
        case TESS_EXPR_FLOAT:
        case TESS_EXPR_STRING:
        case TESS_EXPR_BOOL:
        case TESS_EXPR_NULL:
        case TESS_EXPR_MODULE:
            return false;
        case TESS_EXPR_IDENT:
            return e->as.ident != NULL && strcmp(e->as.ident, name) == 0 &&
                   (expose || !object_position);
        case TESS_EXPR_MEMBER:
            return expr_escapes(e->as.member.object, name, true, expose);
        case TESS_EXPR_INDEX:
            return expr_escapes(e->as.index.object, name, true, expose) ||
                   expr_escapes(e->as.index.index, name, false, expose);
        case TESS_EXPR_CALL: {
            if (e->as.call.callee != NULL) {
                if (e->as.call.callee->kind == TESS_EXPR_MEMBER) {
                    /* The receiver is passed to the method: it escapes. */
                    if (expr_escapes(e->as.call.callee->as.member.object,
                                     name, false, expose))
                        return true;
                } else if (expr_escapes(e->as.call.callee, name, false,
                                        expose)) {
                    return true;
                }
            }
            for (size_t i = 0; i < e->as.call.arg_count; i++)
                if (expr_escapes(e->as.call.args[i], name, false, expose))
                    return true;
            return false;
        }
        case TESS_EXPR_ASSIGN:
            return expr_escapes(e->as.assign.target, name, false, expose) ||
                   expr_escapes(e->as.assign.value, name, false, expose);
        case TESS_EXPR_BINARY:
            return expr_escapes(e->as.binary.lhs, name, false, expose) ||
                   expr_escapes(e->as.binary.rhs, name, false, expose);
        case TESS_EXPR_UNARY:
            if (e->as.unary.op == TESS_UN_ADDRESS)
                return expr_escapes(e->as.unary.operand, name, true, true);
            return expr_escapes(e->as.unary.operand, name, false, expose);
        case TESS_EXPR_TERNARY:
            return expr_escapes(e->as.ternary.cond, name, false, expose) ||
                   expr_escapes(e->as.ternary.then_expr, name, false, expose) ||
                   expr_escapes(e->as.ternary.else_expr, name, false, expose);
        case TESS_EXPR_ARRAY:
            for (size_t i = 0; i < e->as.array.count; i++)
                if (expr_escapes(e->as.array.items[i], name, false, expose))
                    return true;
            return false;
        case TESS_EXPR_SLICE:
            /* Slices point into the object; any slice use escapes. */
            return true;
        case TESS_EXPR_RECORD_INIT:
            for (size_t i = 0; i < e->as.record_init.count; i++)
                if (expr_escapes(e->as.record_init.values[i], name, false,
                                 expose))
                    return true;
            return false;
        default:
            return true;
    }
}

/* Does `name` escape within `st`? `decl` is the declaration statement of the
 * candidate, which is the only place where assigning to `name` is expected. */
static bool stmt_escapes(tess_stmt *st, const char *name, tess_stmt *decl) {
    if (st == NULL) return false;
    switch (st->kind) {
        case TESS_STMT_EMPTY:
        case TESS_STMT_CLASS:
        case TESS_STMT_RECORD:
        case TESS_STMT_FN:
        case TESS_STMT_IMPORT:
        case TESS_STMT_LINK:
        case TESS_STMT_BREAK:
        case TESS_STMT_CONTINUE:
            return false;
        case TESS_STMT_ASM:
            return true;
        case TESS_STMT_EXPR:
            return expr_escapes(st->as.expr, name, false, false);
        case TESS_STMT_ASSIGN:
            if (st->as.assign.target != NULL &&
                st->as.assign.target->kind == TESS_EXPR_IDENT &&
                st->as.assign.target->as.ident != NULL &&
                strcmp(st->as.assign.target->as.ident, name) == 0) {
                if (st != decl) return true; /* reassigned */
                return expr_escapes(st->as.assign.value, name, false, false);
            }
            return expr_escapes(st->as.assign.target, name, false, false) ||
                   expr_escapes(st->as.assign.value, name, false, false);
        case TESS_STMT_IF:
            return expr_escapes(st->as.if_stmt.cond, name, false, false) ||
                   stmt_escapes(st->as.if_stmt.then_branch, name, decl) ||
                   stmt_escapes(st->as.if_stmt.else_branch, name, decl);
        case TESS_STMT_WHILE:
            return expr_escapes(st->as.while_stmt.cond, name, false, false) ||
                   stmt_escapes(st->as.while_stmt.body, name, decl);
        case TESS_STMT_RETURN:
            return expr_escapes(st->as.ret, name, false, false);
        case TESS_STMT_BLOCK:
            for (size_t i = 0; i < st->as.block.count; i++)
                if (stmt_escapes(st->as.block.items[i], name, decl))
                    return true;
            return false;
        case TESS_STMT_UNSAFE:
            return stmt_escapes(st->as.unsafe_body, name, decl);
        case TESS_STMT_FOR:
            if (st->as.for_stmt.foreach) {
                if (st->as.for_stmt.foreach_var != NULL &&
                    strcmp(st->as.for_stmt.foreach_var, name) == 0)
                    return true;
                return expr_escapes(st->as.for_stmt.iterable, name, false,
                                    false) ||
                       stmt_escapes(st->as.for_stmt.body, name, decl);
            }
            return stmt_escapes(st->as.for_stmt.init, name, decl) ||
                   expr_escapes(st->as.for_stmt.condition, name, false, false) ||
                   expr_escapes(st->as.for_stmt.step, name, false, false) ||
                   stmt_escapes(st->as.for_stmt.body, name, decl);
        default:
            return true;
    }
}

/* Return `value` to the caller. The caller becomes the owner of the returned
 * reference, so this variable must not release it on the way out. */
static void return_transfer(c99_codegen *gen, tess_expr *value) {
    if (value != NULL && value->kind == TESS_EXPR_IDENT) {
        long idx = owned_index(gen, value->as.ident);
        if (idx >= 0) gen->owned_released[idx] = 1;
    }
}

static bool expr_is_string_like(c99_codegen *gen, tess_expr *e);
static bool expr_is_float_like(c99_codegen *gen, tess_expr *e);
static bool is_class_name(c99_codegen *gen, const char *name);
static bool is_record_name(c99_codegen *gen, const char *name);
static bool record_needs_rc(c99_codegen *gen, const char *name);
static tess_record *find_record(c99_codegen *gen, const char *name);
static tess_field *find_field(tess_class *cls, const char *name);
static tess_class *find_class(c99_codegen *gen, const char *name);
static const char *expr_class(c99_codegen *gen, tess_expr *e);
static const char *fn_ret_type_name(c99_codegen *gen, const char *name);
static bool fn_returns_opaque_pointer(c99_codegen *gen, const char *name);
static bool is_builtin_type_name(const char *tess_type);
static const char *method_ret_type_name(c99_codegen *gen, tess_expr *obj_expr,
                                        const char *method_name);
static void c99_codegen_expr(c99_codegen *gen, tess_expr *expr);
static void c99_codegen_array_initializer(c99_codegen *gen, tess_expr *expr);
static void c99_codegen_typed_array_initializer(c99_codegen *gen,
                                                tess_expr *expr,
                                                const char *array_type);
static const char *tess_type_to_c(const char *tess_type);
static const char *expr_type_name(c99_codegen *gen, tess_expr *expr);
static const char *expr_element_type(c99_codegen *gen, tess_expr *expr);
static const char *expr_record_type(c99_codegen *gen, tess_expr *expr);
static bool expr_is_float_like(c99_codegen *gen, tess_expr *e);
static const char *member_field_type(c99_codegen *gen, tess_expr *e);
static const char *slice_object_element_type(c99_codegen *gen,
                                             tess_expr *object);
static bool object_is_fixed_array(c99_codegen *gen, tess_expr *e);
static bool sequence_length_known(c99_codegen *gen, tess_expr *object);
static void append_sequence_length(c99_codegen *gen, tess_expr *object);
static int safe_index_bound_kind(c99_codegen *gen, tess_expr *object);
static void append_safe_index_bound(c99_codegen *gen, tess_expr *object,
                                    int kind);
static const char *construction_class(c99_codegen *gen, tess_expr *value);
static const char *atomic_c_type(c99_codegen *gen, const char *type);
static const char *atomic_receiver_type(c99_codegen *gen, tess_expr *e);
static const char *channel_element_type(const char *type);
static const char *channel_receiver_type(c99_codegen *gen, tess_expr *e);
static tess_stmt *find_fn_decl(c99_codegen *gen, const char *name);
static const char *await_element_type(c99_codegen *gen, tess_expr *e);

static void append_class_receiver(c99_codegen *gen, const char *cls,
                                  tess_expr *object) {
    if (gen->safe) {
        append_fprintf(gen, "(%s*)terra_safe_nonnull((void*)(", cls);
        if (object != NULL) c99_codegen_expr(gen, object);
        else append_str(gen, "self");
        append_str(gen, "))");
    } else if (object != NULL) {
        c99_codegen_expr(gen, object);
    } else {
        append_str(gen, "self");
    }
}

static bool array_is_float(c99_codegen *gen, tess_expr *expr) {
    if (expr == NULL || expr->kind != TESS_EXPR_ARRAY) return false;
    for (size_t i = 0; i < expr->as.array.count; i++)
        if (expr_is_float_like(gen, expr->as.array.items[i])) return true;
    return false;
}

static bool array_is_string(c99_codegen *gen, tess_expr *expr) {
    if (expr == NULL || expr->kind != TESS_EXPR_ARRAY ||
        expr->as.array.count == 0) return false;
    return expr_is_string_like(gen, expr->as.array.items[0]);
}

static void append_array_length(c99_codegen *gen, tess_expr *array) {
    if (!sequence_length_known(gen, array)) {
        gen->failed = true;
        return;
    }
    append_sequence_length(gen, array);
}
static bool is_float_type_name(const char *name) {
    if (name != NULL && strncmp(name, "volatile ", 9) == 0) name += 9;
    return name != NULL && (strcmp(name, "float") == 0 ||
        strcmp(name, "f64") == 0 || strcmp(name, "f32") == 0 ||
        strcmp(name, "c_float") == 0 ||
        strcmp(name, "c_double") == 0);
}

static bool is_pointer_type_name(const char *name) {
    return name != NULL && (strchr(name, '*') != NULL || strcmp(name, "ptr") == 0 ||
        strcmp(name, "c_void") == 0 || strcmp(name, "null") == 0 ||
        strcmp(name, "None") == 0);
}

static bool is_unsigned_integer_type_name(const char *name) {
    if (name == NULL) return false;
    if (strncmp(name, "volatile ", 9) == 0) name += 9;
    static const char *const names[] = {
        "u8", "u16", "u32", "u64", "usize", "size_t", "c_uchar",
        "c_ushort", "c_uint", "c_ulong", "c_ulonglong"
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcmp(name, names[i]) == 0) return true;
    return false;
}

static const char *unsigned_type_max(const char *name) {
    if (name == NULL) return NULL;
    if (strncmp(name, "volatile ", 9) == 0) name += 9;
    if (strcmp(name, "u8") == 0) return "UINT8_MAX";
    if (strcmp(name, "u16") == 0) return "UINT16_MAX";
    if (strcmp(name, "u32") == 0) return "UINT32_MAX";
    if (strcmp(name, "c_uchar") == 0) return "UCHAR_MAX";
    if (strcmp(name, "c_ushort") == 0) return "USHRT_MAX";
    if (strcmp(name, "c_uint") == 0) return "UINT_MAX";
    if (strcmp(name, "c_ulong") == 0) return "ULONG_MAX";
    if (strcmp(name, "size_t") == 0 || strcmp(name, "usize") == 0)
        return "SIZE_MAX";
    if (strcmp(name, "u64") == 0 || strcmp(name, "c_ulonglong") == 0)
        return "ULLONG_MAX";
    return NULL;
}

static bool expr_is_unsigned_integer(c99_codegen *gen, tess_expr *expr);

static int unsigned_max_rank(const char *max_value) {
    if (max_value == NULL) return 0;
    if (strcmp(max_value, "UINT8_MAX") == 0 ||
        strcmp(max_value, "UCHAR_MAX") == 0) return 8;
    if (strcmp(max_value, "UINT16_MAX") == 0 ||
        strcmp(max_value, "USHRT_MAX") == 0) return 16;
    if (strcmp(max_value, "UINT32_MAX") == 0 ||
        strcmp(max_value, "UINT_MAX") == 0) return 32;
    return 64;
}

static const char *expr_unsigned_max(c99_codegen *gen, tess_expr *expr) {
    const char *type = NULL;
    if (expr == NULL) return "ULLONG_MAX";
    if (expr->kind == TESS_EXPR_IDENT)
        type = get_var_class(gen, expr->as.ident);
    else if (expr->kind == TESS_EXPR_MEMBER)
        type = member_field_type(gen, expr);
    else if (expr->kind == TESS_EXPR_INDEX)
        type = expr_element_type(gen, expr->as.index.object);
    else if (expr->kind == TESS_EXPR_CALL && expr->as.call.callee != NULL) {
        if (expr->as.call.callee->kind == TESS_EXPR_IDENT)
            type = fn_ret_type_name(gen, expr->as.call.callee->as.ident);
        else if (expr->as.call.callee->kind == TESS_EXPR_MEMBER)
            type = method_ret_type_name(gen,
                expr->as.call.callee->as.member.object,
                expr->as.call.callee->as.member.name);
    } else if (expr->kind == TESS_EXPR_UNARY) {
        return expr_unsigned_max(gen, expr->as.unary.operand);
    } else if (expr->kind == TESS_EXPR_TERNARY) {
        const char *left = expr_unsigned_max(gen, expr->as.ternary.then_expr);
        const char *right = expr_unsigned_max(gen, expr->as.ternary.else_expr);
        bool left_unsigned = expr_is_unsigned_integer(gen,
                                                     expr->as.ternary.then_expr);
        bool right_unsigned = expr_is_unsigned_integer(gen,
                                                      expr->as.ternary.else_expr);
        if (left_unsigned && right_unsigned)
            return unsigned_max_rank(left) >= unsigned_max_rank(right)
                ? left : right;
        if (left_unsigned) return left;
        if (right_unsigned) return right;
    } else if (expr->kind == TESS_EXPR_BINARY) {
        if (expr->as.binary.op == TESS_BIN_SHL ||
            expr->as.binary.op == TESS_BIN_SHR)
            return expr_unsigned_max(gen, expr->as.binary.lhs);
        const char *left = expr_unsigned_max(gen, expr->as.binary.lhs);
        const char *right = expr_unsigned_max(gen, expr->as.binary.rhs);
        bool left_unsigned = expr_is_unsigned_integer(gen, expr->as.binary.lhs);
        bool right_unsigned = expr_is_unsigned_integer(gen, expr->as.binary.rhs);
        if (left_unsigned && right_unsigned)
            return unsigned_max_rank(left) >= unsigned_max_rank(right)
                ? left : right;
        if (left_unsigned) return left;
        if (right_unsigned) return right;
    }
    const char *max_value = unsigned_type_max(type);
    return max_value != NULL ? max_value : "ULLONG_MAX";
}

static bool expr_is_unsigned_integer(c99_codegen *gen, tess_expr *expr) {
    if (expr == NULL) return false;
    if (expr->kind == TESS_EXPR_IDENT)
        return is_unsigned_integer_type_name(
            get_var_class(gen, expr->as.ident));
    if (expr->kind == TESS_EXPR_MEMBER)
        return is_unsigned_integer_type_name(member_field_type(gen, expr));
    if (expr->kind == TESS_EXPR_INDEX)
        return is_unsigned_integer_type_name(
            expr_element_type(gen, expr->as.index.object));
    if (expr->kind == TESS_EXPR_UNARY)
        return expr_is_unsigned_integer(gen, expr->as.unary.operand);
    if (expr->kind == TESS_EXPR_BINARY) {
        bool bitwise = expr->as.binary.op == TESS_BIN_BIT_OR ||
                       expr->as.binary.op == TESS_BIN_BIT_XOR ||
                       expr->as.binary.op == TESS_BIN_BIT_AND;
        if (!bitwise && (expr->as.binary.op < TESS_BIN_ADD ||
                         expr->as.binary.op > TESS_BIN_SHR)) return false;
        if (expr->as.binary.op == TESS_BIN_SHL ||
            expr->as.binary.op == TESS_BIN_SHR)
            return expr_is_unsigned_integer(gen, expr->as.binary.lhs);
        return expr_is_unsigned_integer(gen, expr->as.binary.lhs) ||
               expr_is_unsigned_integer(gen, expr->as.binary.rhs);
    }
    if (expr->kind == TESS_EXPR_TERNARY)
        return expr_is_unsigned_integer(gen, expr->as.ternary.then_expr) ||
               expr_is_unsigned_integer(gen, expr->as.ternary.else_expr);
    if (expr->kind == TESS_EXPR_CALL && expr->as.call.callee != NULL) {
        const char *ret = NULL;
        if (expr->as.call.callee->kind == TESS_EXPR_IDENT)
            ret = fn_ret_type_name(gen, expr->as.call.callee->as.ident);
        else if (expr->as.call.callee->kind == TESS_EXPR_MEMBER)
            ret = method_ret_type_name(gen,
                expr->as.call.callee->as.member.object,
                expr->as.call.callee->as.member.name);
        return is_unsigned_integer_type_name(ret);
    }
    return false;
}

static const char *expr_unsigned_type_name(c99_codegen *gen,
                                           tess_expr *expr) {
    if (expr == NULL) return NULL;
    if (expr->kind == TESS_EXPR_IDENT)
        return is_unsigned_integer_type_name(
            get_var_class(gen, expr->as.ident))
                ? get_var_class(gen, expr->as.ident) : NULL;
    if (expr->kind == TESS_EXPR_MEMBER) {
        const char *type = member_field_type(gen, expr);
        return is_unsigned_integer_type_name(type) ? type : NULL;
    }
    if (expr->kind == TESS_EXPR_INDEX) {
        const char *type = expr_element_type(gen, expr->as.index.object);
        return is_unsigned_integer_type_name(type) ? type : NULL;
    }
    if (expr->kind == TESS_EXPR_CALL && expr->as.call.callee != NULL) {
        const char *type = NULL;
        if (expr->as.call.callee->kind == TESS_EXPR_IDENT)
            type = fn_ret_type_name(gen, expr->as.call.callee->as.ident);
        else if (expr->as.call.callee->kind == TESS_EXPR_MEMBER)
            type = method_ret_type_name(gen,
                expr->as.call.callee->as.member.object,
                expr->as.call.callee->as.member.name);
        return is_unsigned_integer_type_name(type) ? type : NULL;
    }
    if (expr->kind == TESS_EXPR_UNARY)
        return expr_unsigned_type_name(gen, expr->as.unary.operand);
    if (expr->kind == TESS_EXPR_TERNARY) {
        const char *left = expr_unsigned_type_name(gen,
                                                   expr->as.ternary.then_expr);
        const char *right = expr_unsigned_type_name(gen,
                                                    expr->as.ternary.else_expr);
        if (left == NULL) return right;
        if (right == NULL) return left;
        return unsigned_max_rank(unsigned_type_max(left)) >=
                       unsigned_max_rank(unsigned_type_max(right))
                   ? left : right;
    }
    if (expr->kind == TESS_EXPR_BINARY) {
        bool bitwise = expr->as.binary.op == TESS_BIN_BIT_OR ||
                       expr->as.binary.op == TESS_BIN_BIT_XOR ||
                       expr->as.binary.op == TESS_BIN_BIT_AND;
        if (!bitwise && (expr->as.binary.op < TESS_BIN_ADD ||
                         expr->as.binary.op > TESS_BIN_SHR)) return NULL;
        if (expr->as.binary.op == TESS_BIN_SHL ||
            expr->as.binary.op == TESS_BIN_SHR)
            return expr_unsigned_type_name(gen, expr->as.binary.lhs);
        const char *left = expr_unsigned_type_name(gen, expr->as.binary.lhs);
        const char *right = expr_unsigned_type_name(gen, expr->as.binary.rhs);
        if (left == NULL) return right;
        if (right == NULL) return left;
        return unsigned_max_rank(unsigned_type_max(left)) >=
                       unsigned_max_rank(unsigned_type_max(right))
                   ? left : right;
    }
    return NULL;
}

/* Signed integer types narrower than Terra's default 64-bit `int` need an
 * explicit range check before C performs an out-of-range signed conversion. */
static bool narrow_signed_bounds(const char *type, const char **min_value,
                                 const char **max_value) {
    if (type == NULL) return false;
    if (strncmp(type, "volatile ", 9) == 0) type += 9;
    if (strcmp(type, "i8") == 0) {
        *min_value = "INT8_MIN"; *max_value = "INT8_MAX"; return true;
    }
    if (strcmp(type, "int8_t") == 0) {
        *min_value = "INT8_MIN"; *max_value = "INT8_MAX"; return true;
    }
    if (strcmp(type, "c_schar") == 0) {
        *min_value = "SCHAR_MIN"; *max_value = "SCHAR_MAX"; return true;
    }
    if (strcmp(type, "signed char") == 0) {
        *min_value = "SCHAR_MIN"; *max_value = "SCHAR_MAX"; return true;
    }
    if (strcmp(type, "i16") == 0) {
        *min_value = "INT16_MIN"; *max_value = "INT16_MAX"; return true;
    }
    if (strcmp(type, "int16_t") == 0) {
        *min_value = "INT16_MIN"; *max_value = "INT16_MAX"; return true;
    }
    if (strcmp(type, "c_short") == 0) {
        *min_value = "SHRT_MIN"; *max_value = "SHRT_MAX"; return true;
    }
    if (strcmp(type, "short") == 0) {
        *min_value = "SHRT_MIN"; *max_value = "SHRT_MAX"; return true;
    }
    if (strcmp(type, "i32") == 0) {
        *min_value = "INT32_MIN"; *max_value = "INT32_MAX"; return true;
    }
    if (strcmp(type, "int32_t") == 0) {
        *min_value = "INT32_MIN"; *max_value = "INT32_MAX"; return true;
    }
    if (strcmp(type, "int") == 0 || strcmp(type, "i64") == 0 ||
        strcmp(type, "int64_t") == 0) {
        *min_value = "INT64_MIN"; *max_value = "INT64_MAX"; return true;
    }
    if (strcmp(type, "c_int") == 0) {
        *min_value = "INT_MIN"; *max_value = "INT_MAX"; return true;
    }
    if (strcmp(type, "c_long") == 0) {
        *min_value = "LONG_MIN"; *max_value = "LONG_MAX"; return true;
    }
    if (strcmp(type, "long") == 0) {
        *min_value = "LONG_MIN"; *max_value = "LONG_MAX"; return true;
    }
    if (strcmp(type, "c_longlong") == 0) {
        *min_value = "LLONG_MIN"; *max_value = "LLONG_MAX"; return true;
    }
    if (strcmp(type, "long long") == 0) {
        *min_value = "LLONG_MIN"; *max_value = "LLONG_MAX"; return true;
    }
    if (strcmp(type, "isize") == 0 || strcmp(type, "ptrdiff_t") == 0) {
        *min_value = "PTRDIFF_MIN"; *max_value = "PTRDIFF_MAX"; return true;
    }
    if (strcmp(type, "c_char") == 0) {
        *min_value = "CHAR_MIN"; *max_value = "CHAR_MAX"; return true;
    }
    if (strcmp(type, "char") == 0) {
        *min_value = "CHAR_MIN"; *max_value = "CHAR_MAX"; return true;
    }
    return false;
}

static unsigned signed_integer_rank(const char *type) {
    if (type == NULL) return 0;
    if (strncmp(type, "volatile ", 9) == 0) type += 9;
    if (strcmp(type, "i8") == 0 || strcmp(type, "int8_t") == 0 ||
        strcmp(type, "c_char") == 0 || strcmp(type, "c_schar") == 0)
        return 8;
    if (strcmp(type, "i16") == 0 || strcmp(type, "int16_t") == 0)
        return 16;
    if (strcmp(type, "c_short") == 0 || strcmp(type, "short") == 0)
        return (unsigned)(sizeof(short) * CHAR_BIT);
    if (strcmp(type, "i32") == 0 || strcmp(type, "int32_t") == 0)
        return 32;
    if (strcmp(type, "c_int") == 0)
        return (unsigned)(sizeof(int) * CHAR_BIT);
    if (strcmp(type, "c_long") == 0 || strcmp(type, "long") == 0)
        return (unsigned)(sizeof(long) * CHAR_BIT);
    if (strcmp(type, "c_longlong") == 0 || strcmp(type, "long long") == 0)
        return (unsigned)(sizeof(long long) * CHAR_BIT);
    const char *min_value = NULL, *max_value = NULL;
    return narrow_signed_bounds(type, &min_value, &max_value) ? 64 : 0;
}

static void c99_codegen_assignment_value(c99_codegen *gen,
                                         const char *target_type,
                                         tess_expr *value) {
    const char *min_value = NULL, *max_value = NULL;
    const char *unsigned_max = NULL;
    if (gen->safe && narrow_signed_bounds(target_type, &min_value, &max_value)) {
        if (expr_is_float_like(gen, value)) {
            append_str(gen, "terra_checked_float_narrow((double)(");
            c99_codegen_expr(gen, value);
            append_fprintf(gen, "), %s, %s)", min_value, max_value);
        } else if (expr_is_unsigned_integer(gen, value)) {
            append_str(gen,
                       "terra_checked_unsigned_to_signed_narrow((unsigned long long)(");
            c99_codegen_expr(gen, value);
            append_fprintf(gen, "), %s)", max_value);
        } else {
            append_str(gen, "terra_checked_narrow((long long)(");
            c99_codegen_expr(gen, value);
            append_fprintf(gen, "), %s, %s)", min_value, max_value);
        }
    } else if (gen->safe && is_unsigned_integer_type_name(target_type))
        unsigned_max = unsigned_type_max(target_type);
    if (unsigned_max != NULL) {
        if (expr_is_float_like(gen, value)) {
            append_str(gen, "terra_checked_float_unsigned_narrow((double)(");
            c99_codegen_expr(gen, value);
            append_fprintf(gen, "), %s)", unsigned_max);
        } else if (expr_is_unsigned_integer(gen, value)) {
            append_str(gen, "terra_checked_unsigned_narrow((unsigned long long)(");
            c99_codegen_expr(gen, value);
            append_fprintf(gen, "), %s)", unsigned_max);
        } else {
            append_str(gen, "terra_checked_signed_to_unsigned((long long)(");
            c99_codegen_expr(gen, value);
            append_fprintf(gen, "), %s)", unsigned_max);
        }
    } else {
        if (!gen->safe || !narrow_signed_bounds(target_type, &min_value, &max_value))
            c99_codegen_expr(gen, value);
    }
}

static const char *float_c_type(const char *name) {
    if (name != NULL && strncmp(name, "volatile ", 9) == 0) name += 9;
    return strcmp(name, "c_float") == 0 || strcmp(name, "f32") == 0
               ? "float" : "double";
}

static const char *expr_type_name(c99_codegen *gen, tess_expr *expr) {
    if (!expr) return "int";
    const char *signed_min = NULL, *signed_max = NULL;
    switch (expr->kind) {
        case TESS_EXPR_INT:
            /* Terra's `int` is int64_t everywhere; spelling it `long long`
             * here made pointer types from `&x` incompatible with `*int`. */
            return tess_type_to_c("int");
        case TESS_EXPR_FLOAT: return "double";
        case TESS_EXPR_STRING: return "const char*";
        case TESS_EXPR_BOOL: return "bool";
        case TESS_EXPR_NULL: return "void*";
        case TESS_EXPR_IDENT: {
            /* This is intentionally lightweight inference for declaration
             * spelling; semantic analysis remains the source of type errors. */
            const char *cls = get_var_class(gen, expr->as.ident);
            if (is_unsigned_integer_type_name(cls))
                return tess_type_to_c(cls);
            if (narrow_signed_bounds(cls, &signed_min, &signed_max))
                return cls;
            if (cls && is_class_name(gen, cls)) return cls;
            if (cls && is_record_name(gen, cls)) return cls;
            if (cls && strncmp(cls, "atomic[", 7) == 0)
                return atomic_c_type(gen, cls);
            if (cls && strncmp(cls, "channel[", 8) == 0) return "void*";
            if (cls && strcmp(cls, "ptr") == 0) {
                static char pointer_type[160];
                snprintf(pointer_type, sizeof pointer_type, "%s*",
                         tess_type_to_c(expr_element_type(gen, expr)));
                return pointer_type;
            }
            if (is_pointer_type_name(cls)) return "void*";
            if (cls && strcmp(cls, "terra_slice") == 0) return "terra_slice";
            if (cls && (strcmp(cls, "str") == 0 || strcmp(cls, "string") == 0))
                return "const char*";
            if (is_float_type_name(cls)) return float_c_type(cls);
            if (gen->current_class != NULL) {
                tess_field *field = find_field(
                    find_class(gen, gen->current_class), expr->as.ident);
                if (field != NULL) {
                    if (strcmp(field->type, "str") == 0 ||
                        strcmp(field->type, "string") == 0) return "const char*";
                    if (is_float_type_name(field->type))
                        return float_c_type(field->type);
                    if (is_class_name(gen, field->type)) return "void*";
                }
            }
            return "long long";
        }
        case TESS_EXPR_CALL:
            if (expr->as.call.callee &&
                expr->as.call.callee->kind == TESS_EXPR_IDENT) {
                const char *name = expr->as.call.callee->as.ident;
                if (strcmp(name, "str") == 0 || strcmp(name, "input") == 0 ||
                    strcmp(name, "join") == 0)
                    return "const char*";
                if (strcmp(name, "int_from_str") == 0 ||
                    strcmp(name, "float_from_str") == 0)
                    return "int";
                if (strcmp(name, "float") == 0) return "double";
                if ((strcmp(name, "weak") == 0 || strcmp(name, "strong") == 0) &&
                    expr->as.call.arg_count == 1)
                    return expr_type_name(gen, expr->as.call.args[0]);
                if (strcmp(name, "collect") == 0) return "void";
                if (strcmp(name, "spawn") == 0) return "void*";
                if (strcmp(name, "channel") == 0) return "void*";
                {
                    tess_stmt *async_fn = find_fn_decl(gen, name);
                    if (async_fn != NULL && async_fn->as.fn.is_async)
                        return "void*";
                }
                if (strcmp(name, "wait") == 0) return "void";
                const char *ret = fn_ret_type_name(gen, name);
                if (ret != NULL) {
                    if (strcmp(ret, "slice") == 0 ||
                        strcmp(ret, "terra_slice") == 0 ||
                        strncmp(ret, "slice[", 6) == 0)
                        return "terra_slice";
                    if (fn_returns_opaque_pointer(gen, name)) return "void*";
                    if (is_unsigned_integer_type_name(ret))
                        return tess_type_to_c(ret);
                    if (narrow_signed_bounds(ret, &signed_min, &signed_max))
                        return tess_type_to_c(ret);
                    if (is_pointer_type_name(ret)) return "void*";
                    if (strcmp(ret, "str") == 0 || strcmp(ret, "string") == 0)
                        return "const char*";
                    if (is_float_type_name(ret)) return float_c_type(ret);
                    if (is_class_name(gen, ret)) return ret;
                    if (is_record_name(gen, ret)) return ret;
                }
            } else if (expr->as.call.callee &&
                       expr->as.call.callee->kind == TESS_EXPR_MEMBER) {
                /* Calls through a module (`@gtk.gtk_window_new(...)`) use the
                 * signature published by the header import. */
                tess_expr *callee = expr->as.call.callee;
                if (callee->as.member.object != NULL &&
                    callee->as.member.object->kind == TESS_EXPR_MODULE) {
                    const char *ret =
                        fn_ret_type_name(gen, callee->as.member.name);
                    if (ret != NULL) {
                        if (strcmp(ret, "str") == 0 ||
                            strcmp(ret, "string") == 0)
                            return "const char*";
                        if (strcmp(ret, "slice") == 0 ||
                            strcmp(ret, "terra_slice") == 0 ||
                            strncmp(ret, "slice[", 6) == 0)
                            return "terra_slice";
                        if (is_pointer_type_name(ret)) return "void*";
                        if (is_float_type_name(ret)) return float_c_type(ret);
                        if (is_unsigned_integer_type_name(ret))
                            return tess_type_to_c(ret);
                        if (narrow_signed_bounds(ret, &signed_min, &signed_max))
                            return tess_type_to_c(ret);
                        if (is_class_name(gen, ret)) return ret;
                        if (is_record_name(gen, ret)) return ret;
                    }
                }
                /* Channel methods: void for send, the element for recv. */
                const char *recv_channel = channel_receiver_type(
                    gen, expr->as.call.callee->as.member.object);
                if (recv_channel != NULL) {
                    const char *mname = expr->as.call.callee->as.member.name;
                    if (mname != NULL &&
                        (strcmp(mname, "send") == 0 || strcmp(mname, "close") == 0))
                        return "void";
                    const char *elem = channel_element_type(recv_channel);
                    return elem != NULL ? tess_type_to_c(elem) : "int64_t";
                }
                /* Atomic methods: the element type, or void for store. */
                const char *recv_atomic = atomic_receiver_type(
                    gen, expr->as.call.callee->as.member.object);
                if (recv_atomic != NULL) {
                    const char *mname = expr->as.call.callee->as.member.name;
                    if (mname != NULL && strcmp(mname, "store") == 0)
                        return "void";
                    if (mname != NULL && strcmp(mname, "compare_exchange") == 0)
                        return "bool";
                    return atomic_c_type(gen, recv_atomic);
                }
                /* Builtin string methods have fixed C result types. */
                const c99_str_method *sm = c99_str_method_lookup(
                    expr->as.call.callee->as.member.name);
                if (sm != NULL) {
                    if (sm->flag == RT_STR_SPLIT) return "terra_slice";
                    if (sm->ret_str) return "const char*";
                    return (sm->flag == RT_LEN || sm->flag == RT_STR_FIND ||
                            sm->flag == RT_STR_COUNT)
                               ? "long long" : "int";
                }
                const char *ret = method_ret_type_name(
                    gen, expr->as.call.callee->as.member.object,
                    expr->as.call.callee->as.member.name);
                if (ret != NULL) {
                    if (strcmp(ret, "slice") == 0 ||
                        strcmp(ret, "terra_slice") == 0 ||
                        strncmp(ret, "slice[", 6) == 0)
                        return "terra_slice";
                    if (is_pointer_type_name(ret)) return "void*";
                    if (is_unsigned_integer_type_name(ret))
                        return tess_type_to_c(ret);
                    if (narrow_signed_bounds(ret, &signed_min, &signed_max))
                        return tess_type_to_c(ret);
                    if (strcmp(ret, "str") == 0 || strcmp(ret, "string") == 0)
                        return "const char*";
                    if (is_float_type_name(ret)) return float_c_type(ret);
                    if (is_class_name(gen, ret)) return ret;
                    if (is_record_name(gen, ret)) return ret;
                }
            }
            return "long long";
        case TESS_EXPR_MEMBER: {
            /* Field copy: `v = q.p` has the declared type of the field. */
            if (expr->as.member.object != NULL &&
                expr->as.member.name != NULL) {
                const char *cls = expr_class(gen, expr->as.member.object);
                tess_field *field = cls != NULL
                    ? find_field(find_class(gen, cls), expr->as.member.name)
                    : NULL;
                if (field == NULL) {
                    tess_record *record = find_record(gen,
                        expr_record_type(gen, expr->as.member.object));
                    if (record != NULL) for (size_t i = 0; i < record->field_count; i++)
                        if (strcmp(record->fields[i].name, expr->as.member.name) == 0)
                            field = &record->fields[i];
                }
                if (field != NULL && field->type != NULL) {
                    if (is_unsigned_integer_type_name(field->type))
                        return tess_type_to_c(field->type);
                    if (narrow_signed_bounds(field->type, &signed_min, &signed_max))
                        return field->type;
                    if (strcmp(field->type, "str") == 0 ||
                        strcmp(field->type, "string") == 0)
                        return "const char*";
                    if (is_float_type_name(field->type))
                        return float_c_type(field->type);
                    if (is_pointer_type_name(field->type)) return "void*";
                    if (is_class_name(gen, field->type)) return field->type;
                    if (is_record_name(gen, field->type)) return field->type;
                } else if (field == NULL) {
                    /* A bare method reference (`n = a.get;`) calls it. */
                    const char *ret = method_ret_type_name(
                        gen, expr->as.member.object, expr->as.member.name);
                    if (ret != NULL) {
                        if (strcmp(ret, "str") == 0 ||
                            strcmp(ret, "string") == 0)
                            return "const char*";
                        if (is_float_type_name(ret))
                            return float_c_type(ret);
                        if (is_pointer_type_name(ret)) return "void*";
                        if (is_class_name(gen, ret)) return ret;
                    }
                }
            }
            return "long long";
        }
        case TESS_EXPR_BINARY: {
            if (expr_is_string_like(gen, expr)) return "const char*";
            if (expr_is_float_like(gen, expr)) return "double";
            if (((expr->as.binary.op >= TESS_BIN_ADD &&
                  expr->as.binary.op <= TESS_BIN_SHR) ||
                 expr->as.binary.op == TESS_BIN_BIT_OR ||
                 expr->as.binary.op == TESS_BIN_BIT_XOR ||
                 expr->as.binary.op == TESS_BIN_BIT_AND) &&
                expr_is_unsigned_integer(gen, expr))
                return "unsigned long long";
            const char *lhs_type = expr->as.binary.lhs != NULL &&
                expr->as.binary.lhs->kind == TESS_EXPR_IDENT
                ? get_var_class(gen, expr->as.binary.lhs->as.ident) : NULL;
            const char *rhs_type = expr->as.binary.rhs != NULL &&
                expr->as.binary.rhs->kind == TESS_EXPR_IDENT
                ? get_var_class(gen, expr->as.binary.rhs->as.ident) : NULL;
            if (expr->as.binary.op == TESS_BIN_SUB && lhs_type != NULL &&
                rhs_type != NULL && strcmp(lhs_type, "ptr") == 0 &&
                strcmp(rhs_type, "ptr") == 0) return "long long";
            if ((expr->as.binary.op == TESS_BIN_ADD || expr->as.binary.op == TESS_BIN_SUB) &&
                lhs_type != NULL && strcmp(lhs_type, "ptr") == 0)
                return expr_type_name(gen, expr->as.binary.lhs);
            if (expr->as.binary.op == TESS_BIN_ADD && expr->as.binary.rhs != NULL &&
                rhs_type != NULL && strcmp(rhs_type, "ptr") == 0)
                return expr_type_name(gen, expr->as.binary.rhs);
            if (expr->as.binary.op == TESS_BIN_SHL ||
                expr->as.binary.op == TESS_BIN_SHR)
                return expr_type_name(gen, expr->as.binary.lhs);
            const char *left_name = expr_type_name(gen, expr->as.binary.lhs);
            const char *right_name = expr_type_name(gen, expr->as.binary.rhs);
            unsigned left_rank = signed_integer_rank(left_name);
            unsigned right_rank = signed_integer_rank(right_name);
            if (left_rank != 0 || right_rank != 0)
                return left_rank >= right_rank ? left_name : right_name;
            return "long long";
        }
        case TESS_EXPR_UNARY: {
            if (expr->as.unary.op == TESS_UN_AWAIT) {
                const char *element = await_element_type(
                    gen, expr->as.unary.operand);
                return element != NULL ? tess_type_to_c(element) : "long long";
            }
            if (expr->as.unary.op == TESS_UN_DEREFERENCE)
                return tess_type_to_c(expr_element_type(gen, expr->as.unary.operand));
            if (expr->as.unary.op == TESS_UN_ADDRESS) {
                static char pointer_type[160];
                snprintf(pointer_type, sizeof pointer_type, "%s*",
                         expr_type_name(gen, expr->as.unary.operand));
                return pointer_type;
            }
            return expr_type_name(gen, expr->as.unary.operand);
        }
        case TESS_EXPR_TERNARY:
            if (expr_is_float_like(gen, expr)) return "double";
            if (expr_is_unsigned_integer(gen, expr))
                return "unsigned long long";
            {
                const char *left = expr_type_name(
                    gen, expr->as.ternary.then_expr);
                const char *right = expr_type_name(
                    gen, expr->as.ternary.else_expr);
                unsigned left_rank = signed_integer_rank(left);
                unsigned right_rank = signed_integer_rank(right);
                if (left_rank != 0 || right_rank != 0)
                    return left_rank >= right_rank ? left : right;
                return left;
            }
        case TESS_EXPR_ARRAY: return array_is_float(gen, expr) ? "double*" : "int64_t*";
        case TESS_EXPR_SLICE: return "terra_slice";
        case TESS_EXPR_INDEX: return tess_type_to_c(expr_element_type(gen, expr->as.index.object));
        case TESS_EXPR_RECORD_INIT: return expr->as.record_init.type_name;
        default: return "long long";
    }
}

static void record_var_class(c99_codegen *gen, const char *name, const char *cls) {
    if (!gen || !name || !cls) return;
    for (size_t i = 0; i < gen->var_count; i++) {
        if (strcmp(gen->var_names[i], name) == 0) {
            gen->var_classes[i] = (char*)cls;
            return;
        }
    }
    if (gen->var_count == gen->var_cap) {
        size_t cap = gen->var_cap == 0 ? 8 : gen->var_cap * 2;
        char **names = malloc(cap * sizeof(char*));
        char **classes = malloc(cap * sizeof(char*));
        char **elements = malloc(cap * sizeof(char*));
        if (!names || !classes || !elements) {
            free(names); free(classes); free(elements); gen->failed = true; return;
        }
        if (gen->var_count) {
            memcpy(names, gen->var_names, gen->var_count * sizeof(char*));
            memcpy(classes, gen->var_classes, gen->var_count * sizeof(char*));
            memcpy(elements, gen->var_element_types, gen->var_count * sizeof(char*));
        }
        free(gen->var_names); free(gen->var_classes); free(gen->var_element_types);
        gen->var_names = names;
        gen->var_classes = classes;
        gen->var_element_types = elements;
        gen->var_cap = cap;
    }
    gen->var_names[gen->var_count] = (char*)name;
    gen->var_classes[gen->var_count] = (char*)cls;
    gen->var_element_types[gen->var_count] = NULL;
    gen->var_count++;
}

static void record_var_element(c99_codegen *gen, const char *name,
                               const char *category, const char *element_type) {
    record_var_class(gen, name, category);
    const char *stable_type = element_type != NULL && gen->program != NULL
        ? tess_arena_strndup(&gen->program->arena, element_type, strlen(element_type))
        : element_type;
    if (stable_type == NULL) { gen->failed = true; return; }
    for (size_t i = 0; i < gen->var_count; i++) {
        if (strcmp(gen->var_names[i], name) == 0) {
            gen->var_element_types[i] = (char *)stable_type;
            return;
        }
    }
}

static const char *get_var_element(c99_codegen *gen, const char *name) {
    if (!gen || !name) return NULL;
    for (size_t i = 0; i < gen->var_count; i++)
        if (strcmp(gen->var_names[i], name) == 0) return gen->var_element_types[i];
    return NULL;
}

static void forget_var_class(c99_codegen *gen, const char *name) {
    if (!gen || !name) return;
    for (size_t i = 0; i < gen->var_count; i++) {
        if (strcmp(gen->var_names[i], name) == 0) {
            /* Swap-remove keeps updates O(1) after the lookup. */
            gen->var_names[i] = gen->var_names[gen->var_count - 1];
            gen->var_classes[i] = gen->var_classes[gen->var_count - 1];
            gen->var_element_types[i] = gen->var_element_types[gen->var_count - 1];
            gen->var_count--;
            return;
        }
    }
}

/* The tracked-variable table is restored at scope boundaries by truncating it
 * back to a saved length. That only works if entries are never reordered, but
 * forget_var_class swap-removes. A snapshot keeps the restore exact. */
typedef struct {
    char **names;
    char **classes;
    char **elements;
    size_t count;
} var_snapshot;

static var_snapshot snapshot_vars(c99_codegen *gen) {
    var_snapshot snap = {0};
    snap.count = gen->var_count;
    if (snap.count == 0) return snap;
    snap.names = malloc(snap.count * sizeof(char *));
    snap.classes = malloc(snap.count * sizeof(char *));
    snap.elements = malloc(snap.count * sizeof(char *));
    if (snap.names == NULL || snap.classes == NULL || snap.elements == NULL) {
        free(snap.names);
        free(snap.classes);
        free(snap.elements);
        snap.names = snap.classes = snap.elements = NULL;
        return snap;
    }
    memcpy(snap.names, gen->var_names, snap.count * sizeof(char *));
    memcpy(snap.classes, gen->var_classes, snap.count * sizeof(char *));
    memcpy(snap.elements, gen->var_element_types, snap.count * sizeof(char *));
    return snap;
}

static void restore_vars(c99_codegen *gen, var_snapshot snap) {
    if (snap.names != NULL && snap.count <= gen->var_cap) {
        memcpy(gen->var_names, snap.names, snap.count * sizeof(char *));
        memcpy(gen->var_classes, snap.classes, snap.count * sizeof(char *));
        memcpy(gen->var_element_types, snap.elements,
               snap.count * sizeof(char *));
        gen->var_count = snap.count;
    }
}

static void free_var_snapshot(var_snapshot snap) {
    free(snap.names);
    free(snap.classes);
    free(snap.elements);
}

static bool is_class_name(c99_codegen *gen, const char *name) {    if (!gen || !gen->program || !name) return false;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st && st->kind == TESS_STMT_CLASS && st->as.class_decl &&
            strcmp(st->as.class_decl->name, name) == 0) {
            return true;
        }
    }
    return false;
}

static tess_record *find_record(c99_codegen *gen, const char *name) {
    if (!gen || !gen->program || !name) return NULL;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st && st->kind == TESS_STMT_RECORD && st->as.record_decl &&
            strcmp(st->as.record_decl->name, name) == 0) return st->as.record_decl;
    }
    return NULL;
}

static bool is_record_name(c99_codegen *gen, const char *name) {
    return find_record(gen, name) != NULL;
}

/* True when a record (transitively through record fields) contains a class
 * reference, so copies of it must retain and destruction must release.
 * Unions are skipped: only one member is active and we cannot know which. */
static bool record_needs_rc(c99_codegen *gen, const char *name) {
    if (gen == NULL || name == NULL || gen->program == NULL) return false;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st == NULL || st->kind != TESS_STMT_RECORD ||
            st->as.record_decl == NULL ||
            strcmp(st->as.record_decl->name, name) != 0) continue;
        tess_record *record = st->as.record_decl;
        if (record->is_union) return false;
        for (size_t j = 0; j < record->field_count; j++) {
            const char *type = record->fields[j].type;
            if (type == NULL) continue;
            if (is_class_name(gen, type)) return true;
            if (is_record_name(gen, type) && record_needs_rc(gen, type))
                return true;
        }
        return false;
    }
    return false;
}

static const char *expr_record_type(c99_codegen *gen, tess_expr *expr) {
    if (expr == NULL) return NULL;
    if (expr->kind == TESS_EXPR_RECORD_INIT) return expr->as.record_init.type_name;
    if (expr->kind == TESS_EXPR_IDENT) {
        const char *type = get_var_class(gen, expr->as.ident);
        return is_record_name(gen, type) ? type : NULL;
    }
    if (expr->kind == TESS_EXPR_CALL && expr->as.call.callee != NULL) {
        if (expr->as.call.callee->kind == TESS_EXPR_IDENT) {
            const char *ret = fn_ret_type_name(gen, expr->as.call.callee->as.ident);
            return is_record_name(gen, ret) ? ret : NULL;
        }
    }
    if (expr->kind == TESS_EXPR_MEMBER) {
        const char *parent_type = expr_record_type(gen, expr->as.member.object);
        tess_record *record = find_record(gen, parent_type);
        if (record != NULL) {
            for (size_t i = 0; i < record->field_count; i++)
                if (strcmp(record->fields[i].name, expr->as.member.name) == 0 &&
                    is_record_name(gen, record->fields[i].type))
                    return record->fields[i].type;
        }
        /* A record-typed field of a class instance (h.pair). */
        const char *owner = expr_class(gen, expr->as.member.object);
        tess_class *cls = find_class(gen, owner);
        if (cls != NULL) {
            tess_field *field = find_field(cls, expr->as.member.name);
            if (field != NULL && is_record_name(gen, field->type))
                return field->type;
        }
    }
    return NULL;
}

static bool has_language_main(c99_codegen *gen) {
    if (gen == NULL || gen->program == NULL) return false;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st != NULL && st->kind == TESS_STMT_FN &&
            !st->as.fn.external && st->as.fn.name != NULL &&
            strcmp(st->as.fn.name, "main") == 0) return true;
    }
    return false;
}

static void append_function_ident(c99_codegen *gen, const char *name) {
    if (name != NULL && strcmp(name, "main") == 0 && has_language_main(gen))
        append_str(gen, "terra_user_main");
    else
        append_ident(gen, name);
}

/**
 * @brief Convert Tesseract type name to C99 type
 */
static const char* tess_type_to_c(const char *tess_type) {
    if (!tess_type) return "void";
    if (strncmp(tess_type, "volatile ", 9) == 0) tess_type += 9;
    const char *original_type = tess_type;
    char base_type[128];
    size_t base_len = strcspn(tess_type, "*[");
    if (base_len < sizeof base_type && tess_type[base_len] != '\0') {
        memcpy(base_type, tess_type, base_len);
        base_type[base_len] = '\0';
        tess_type = base_type;
    }
    
    if (strcmp(tess_type, "int") == 0) {
        /* Terra's `int` is a 64-bit signed integer. Use the fixed-width
         * spelling so untyped arrays (int64_t[]) and typed declarations use
         * the same element type at call boundaries. C interop keeps using
         * c_int/i32 where the C ABI requires 32 bits. */
        return "int64_t";
    } else if (strcmp(tess_type, "float") == 0 || strcmp(tess_type, "f64") == 0) {
        return "double";
    } else if (strcmp(tess_type, "f32") == 0) {
        return "float";
    } else if (strcmp(tess_type, "c_float") == 0) {
        return "float";
    } else if (strcmp(tess_type, "c_double") == 0) {
        return "double";
    } else if (strcmp(tess_type, "bool") == 0 || strcmp(tess_type, "boolean") == 0) {
        return "bool";
    } else if (strcmp(tess_type, "c_bool") == 0) {
        return "_Bool";
    } else if (strcmp(tess_type, "str") == 0 || strcmp(tess_type, "string") == 0) {
        return "const char*";
    } else if (strcmp(tess_type, "null") == 0 || strcmp(tess_type, "None") == 0) {
        return "void*";
    } else if (strcmp(tess_type, "ptr") == 0 ||
               strcmp(tess_type, "c_void") == 0) {
        return "void*";
    } else if (strcmp(tess_type, "void") == 0) {
        return "void";
    } else if (strcmp(tess_type, "slice") == 0 ||
               strcmp(tess_type, "terra_slice") == 0) {
        return "terra_slice";
    } else if (strcmp(tess_type, "i8") == 0) {
        return "int8_t";
    } else if (strcmp(tess_type, "u8") == 0) {
        return "uint8_t";
    } else if (strcmp(tess_type, "i16") == 0) {
        return "int16_t";
    } else if (strcmp(tess_type, "u16") == 0) {
        return "uint16_t";
    } else if (strcmp(tess_type, "i32") == 0) {
        return "int32_t";
    } else if (strcmp(tess_type, "u32") == 0) {
        return "uint32_t";
    } else if (strcmp(tess_type, "i64") == 0) {
        return "int64_t";
    } else if (strcmp(tess_type, "u64") == 0) {
        return "uint64_t";
    } else if (strcmp(tess_type, "usize") == 0) {
        return "size_t";
    } else if (strcmp(tess_type, "isize") == 0) {
        return "ptrdiff_t";
    } else if (strcmp(tess_type, "c_int") == 0) {
        return "int";
    } else if (strcmp(tess_type, "c_long") == 0) {
        return "long";
    } else if (strcmp(tess_type, "c_ulong") == 0) {
        return "unsigned long";
    } else if (strcmp(tess_type, "c_char") == 0) {
        return "char";
    } else if (strcmp(tess_type, "c_schar") == 0) {
        return "signed char";
    } else if (strcmp(tess_type, "c_uchar") == 0) {
        return "unsigned char";
    } else if (strcmp(tess_type, "c_short") == 0) {
        return "short";
    } else if (strcmp(tess_type, "c_ushort") == 0) {
        return "unsigned short";
    } else if (strcmp(tess_type, "c_uint") == 0) {
        return "unsigned int";
    } else if (strcmp(tess_type, "c_longlong") == 0) {
        return "long long";
    } else if (strcmp(tess_type, "c_ulonglong") == 0) {
        return "unsigned long long";
    } else if (strcmp(tess_type, "size_t") == 0) {
        return "size_t";
    } else if (strcmp(tess_type, "ptrdiff_t") == 0) {
        return "ptrdiff_t";
    }
    
    // Assume it's a class type (user-defined)
    return original_type;
}

static const char *expr_element_type(c99_codegen *gen, tess_expr *expr) {
    static char base[128];
    const char *type = NULL;
    if (expr == NULL) return "i64";
    if (expr->kind == TESS_EXPR_UNARY && expr->as.unary.op == TESS_UN_ADDRESS)
        return expr_type_name(gen, expr->as.unary.operand);
    if (expr->kind == TESS_EXPR_UNARY && expr->as.unary.op == TESS_UN_DEREFERENCE)
        return expr_element_type(gen, expr->as.unary.operand);
    if (expr->kind == TESS_EXPR_ARRAY)
        return array_is_float(gen, expr)
                   ? "f64"
                   : array_is_string(gen, expr) ? "str" : "i64";
    if (expr->kind == TESS_EXPR_SLICE) return expr_element_type(gen, expr->as.slice.object);
    if (expr->kind == TESS_EXPR_IDENT) type = get_var_element(gen, expr->as.ident);
    if (expr->kind == TESS_EXPR_MEMBER) type = member_field_type(gen, expr);
    if (expr->kind == TESS_EXPR_INDEX) return expr_element_type(gen, expr->as.index.object);
    if (type == NULL) return "i64";
    if (strncmp(type, "slice:", 6) == 0) type += 6;
    if (strncmp(type, "fixedarray:", 11) == 0) type += 11;
    if (strncmp(type, "volatile ", 9) == 0) type += 9;
    size_t n = strcspn(type, "*[");
    if (n >= sizeof base) n = sizeof base - 1;
    memcpy(base, type, n); base[n] = '\0';
    return base;
}

static const char *slice_element_decl_type(const char *type) {
    static char element[128];
    if (type == NULL || strncmp(type, "slice[", 6) != 0) return "i64";
    const char *begin = type + 6;
    size_t n = strcspn(begin, "]");
    if (n >= sizeof element) n = sizeof element - 1;
    memcpy(element, begin, n); element[n] = '\0';
    return element;
}

/**
 * @brief True when the type name is a built-in scalar/string type.
 */
static bool is_builtin_type_name(const char *tess_type) {
    if (!tess_type) return false;
    if (strncmp(tess_type, "volatile ", 9) == 0) tess_type += 9;
    if (strpbrk(tess_type, "*[") != NULL) return true;
    return strcmp(tess_type, "int") == 0 || strcmp(tess_type, "i32") == 0 ||
           strcmp(tess_type, "float") == 0 || strcmp(tess_type, "f64") == 0 ||
           strcmp(tess_type, "f32") == 0 ||
           strcmp(tess_type, "c_float") == 0 ||
           strcmp(tess_type, "c_double") == 0 ||
           strcmp(tess_type, "bool") == 0 || strcmp(tess_type, "boolean") == 0 ||
           strcmp(tess_type, "str") == 0 || strcmp(tess_type, "string") == 0 ||
           strcmp(tess_type, "null") == 0 || strcmp(tess_type, "None") == 0 ||
           strcmp(tess_type, "ptr") == 0 || strcmp(tess_type, "void") == 0 ||
           strcmp(tess_type, "c_void") == 0 || strcmp(tess_type, "c_bool") == 0 ||
           strcmp(tess_type, "i8") == 0 || strcmp(tess_type, "u8") == 0 ||
           strcmp(tess_type, "i16") == 0 || strcmp(tess_type, "u16") == 0 ||
           strcmp(tess_type, "u32") == 0 || strcmp(tess_type, "i64") == 0 ||
           strcmp(tess_type, "u64") == 0 || strcmp(tess_type, "usize") == 0 ||
           strcmp(tess_type, "isize") == 0 || strcmp(tess_type, "c_int") == 0 ||
           strcmp(tess_type, "c_long") == 0 || strcmp(tess_type, "c_ulong") == 0 ||
           strcmp(tess_type, "c_char") == 0 || strcmp(tess_type, "c_schar") == 0 ||
           strcmp(tess_type, "c_uchar") == 0 || strcmp(tess_type, "c_short") == 0 ||
           strcmp(tess_type, "c_ushort") == 0 || strcmp(tess_type, "c_uint") == 0 ||
           strcmp(tess_type, "c_longlong") == 0 ||
           strcmp(tess_type, "c_ulonglong") == 0 ||
           strcmp(tess_type, "size_t") == 0 || strcmp(tess_type, "ptrdiff_t") == 0 ||
           strcmp(tess_type, "terra_slice") == 0 || strcmp(tess_type, "slice") == 0 ||
           strcmp(tess_type, "int64_t*") == 0;
}

/**
 * @brief Emit a C declarator: "<type><* if class> <name>"
 *
 * Instances of user-defined classes are heap objects, so fields and
 * parameters of class type are pointers.
 */
/* True when an array type (`array[T, N]` or `T[N]`) has a class element, so
 * the C declarator must use `T*` for every element. */
static bool array_element_is_class(c99_codegen *gen, const char *tess_type,
                                   size_t base_len) {
    if (gen == NULL || tess_type == NULL) return false;
    const char *open = strchr(tess_type + base_len, '[');
    if (open == NULL) return false;
    char element[128];
    size_t n = 0;
    if (strncmp(tess_type, "array[", 6) == 0) {
        /* array[T, N]: the element is the first item. */
        const char *begin = tess_type + 6;
        const char *end = begin;
        while (*end != '\0' && *end != ',' && *end != ']') end++;
        n = (size_t)(end - begin);
        if (n == 0 || n >= sizeof element) return false;
        memcpy(element, begin, n);
    } else {
        /* T[N]: the element is the base before the bracket. */
        n = base_len;
        if (n == 0 || n >= sizeof element) return false;
        memcpy(element, tess_type, n);
    }
    element[n] = '\0';
    return is_class_name(gen, element);
}

/* C representation of an atomic value: the element type itself (or an
 * element pointer for class elements). Returns NULL when `type` is not
 * atomic. The result is a static buffer, valid until the next call. */
static const char *atomic_c_type(c99_codegen *gen, const char *type) {
    static char c_type[160];
    if (gen == NULL || type == NULL || strncmp(type, "atomic[", 7) != 0)
        return NULL;
    const char *begin = type + 7;
    size_t n = strcspn(begin, "]");
    char element[128];
    if (n >= sizeof element) return NULL;
    memcpy(element, begin, n);
    element[n] = '\0';
    const char *base = tess_type_to_c(element);
    snprintf(c_type, sizeof c_type, "%s%s", base,
             is_class_name(gen, element) ? "*" : "");
    return c_type;
}

/* Element type of a `channel[T]` type string, or NULL. The buffer is reused,
 * so consume it immediately. */
static const char *channel_element_type(const char *type) {
    static char element[128];
    if (type == NULL || strncmp(type, "channel[", 8) != 0) return NULL;
    const char *begin = type + 8;
    size_t n = strcspn(begin, "]");
    if (n == 0 || n >= sizeof element) return NULL;
    memcpy(element, begin, n);
    element[n] = '\0';
    return element;
}

/* Declared channel[T] type of a receiver expression, or NULL. */
static const char *channel_receiver_type(c99_codegen *gen, tess_expr *e) {
    if (gen == NULL || e == NULL) return NULL;
    const char *type = NULL;
    if (e->kind == TESS_EXPR_IDENT) type = get_var_class(gen, e->as.ident);
    else if (e->kind == TESS_EXPR_MEMBER) type = member_field_type(gen, e);
    return type != NULL && strncmp(type, "channel[", 8) == 0 ? type : NULL;
}

/* Declared atomic[T] type of a receiver expression, or NULL. */
static const char *atomic_receiver_type(c99_codegen *gen, tess_expr *e) {
    if (gen == NULL || e == NULL) return NULL;
    const char *type = NULL;
    if (e->kind == TESS_EXPR_IDENT) type = get_var_class(gen, e->as.ident);
    else if (e->kind == TESS_EXPR_MEMBER) type = member_field_type(gen, e);
    return type != NULL && strncmp(type, "atomic[", 7) == 0 ? type : NULL;
}

static void append_declarator(c99_codegen *gen, const char *tess_type,
                              const char *name) {
    bool is_volatile = tess_type != NULL && strncmp(tess_type, "volatile ", 9) == 0;
    if (is_volatile) tess_type += 9;
    if (tess_type != NULL && strncmp(tess_type, "channel[", 8) == 0) {
        append_fprintf(gen, "%svoid* ", is_volatile ? "volatile " : "");
        append_ident(gen, name);
        return;
    }
    const char *atomic_type = atomic_c_type(gen, tess_type);
    if (atomic_type != NULL) {
        append_fprintf(gen, "%s%s ", is_volatile ? "volatile " : "",
                       atomic_type);
        append_ident(gen, name);
        return;
    }
    bool generic_slice = tess_type != NULL && strncmp(tess_type, "slice[", 6) == 0;
    size_t base_len = generic_slice ? 5 : (tess_type != NULL ? strcspn(tess_type, "*[") : 0);
    char base[128];
    if (base_len >= sizeof base) base_len = sizeof base - 1;
    if (tess_type != NULL) memcpy(base, tess_type, base_len);
    base[base_len] = '\0';
    const char *c_type = tess_type_to_c(base);
    append_fprintf(gen, "%s%s", is_volatile ? "volatile " : "", c_type);
    size_t pointer_count = 0;
    for (size_t i = base_len; tess_type != NULL && tess_type[i] == '*'; i++) pointer_count++;
    if (pointer_count == 0 && !is_builtin_type_name(tess_type) && !is_record_name(gen, base))
        pointer_count = 1;
    /* An array of class instances is an array of pointers, not of structs. */
    if (pointer_count == 0 && !generic_slice &&
        array_element_is_class(gen, tess_type, base_len))
        pointer_count = 1;
    while (pointer_count--) append_str(gen, "*");
    append_str(gen, " ");
    append_ident(gen, name);
    if (!generic_slice && tess_type != NULL && tess_type[base_len] == '*') {
        size_t i = base_len;
        while (tess_type[i] == '*') i++;
        if (tess_type[i] == '[') append_str(gen, tess_type + i);
    } else if (!generic_slice && tess_type != NULL && tess_type[base_len] == '[') {
        append_str(gen, tess_type + base_len);
    }
}

static void append_return_type(c99_codegen *gen, const char *tess_type) {
    bool is_volatile = tess_type != NULL && strncmp(tess_type, "volatile ", 9) == 0;
    if (is_volatile) tess_type += 9;
    bool generic_slice = tess_type != NULL && strncmp(tess_type, "slice[", 6) == 0;
    size_t base_len = generic_slice ? 5 : (tess_type != NULL ? strcspn(tess_type, "*[") : 0);
    char base[128];
    if (base_len >= sizeof base) base_len = sizeof base - 1;
    if (tess_type != NULL)     memcpy(base, tess_type, base_len);
    base[base_len] = '\0';
    append_fprintf(gen, "%s%s", is_volatile ? "volatile " : "", tess_type_to_c(base));
    if (tess_type != NULL) {
        /* Instances of user-defined classes are heap objects. A return type
         * spelled `Node` must be emitted as `Node*`, exactly like fields and
         * parameters; otherwise the body returns a pointer into a value
         * return type and the generated C does not compile. */
        bool class_return = tess_type[base_len] == '\0' &&
            !is_builtin_type_name(tess_type) && !is_record_name(gen, base);
        if (class_return) append_str(gen, "*");
        for (size_t i = base_len; tess_type[i] == '*'; i++) append_str(gen, "*");
        if (!generic_slice && tess_type[base_len] == '[') append_str(gen, "*");
    }
}

static bool expr_is_string_like(c99_codegen *gen, tess_expr *e);
static bool expr_is_float_like(c99_codegen *gen, tess_expr *e);
static tess_field *find_field(tess_class *cls, const char *name);
static tess_class *find_class(c99_codegen *gen, const char *name);
static const char *expr_class(c99_codegen *gen, tess_expr *e);
static bool class_has_method(c99_codegen *gen, const char *cls,
                             const char *method);
static const char *fn_ret_type_name(c99_codegen *gen, const char *name);
static const char *method_ret_type_name(c99_codegen *gen, tess_expr *obj_expr,
                                        const char *method_name);
static void c99_codegen_generate_class_init_helpers(c99_codegen *gen,
                                                     tess_program *program);
static void c99_codegen_generate_class_deinits(c99_codegen *gen,
                                               tess_program *program);
static void c99_codegen_generate_record_rc(c99_codegen *gen,
                                           tess_program *program);
static void c99_codegen_generate_record_layout_asserts(c99_codegen *gen,
                                                       tess_program *program);
/**
 * @brief Check if an expression is a float literal or has float type
 */
static bool expr_is_float_like(c99_codegen *gen, tess_expr *e) {
    if (!e) return false;
    switch (e->kind) {
        case TESS_EXPR_FLOAT: return true;
        case TESS_EXPR_IDENT: {
            const char *cls = get_var_class(gen, e->as.ident);
            /* Bare field name inside a method (maps to self->field) */
            if (cls == NULL && gen->current_class) {
                tess_field *field = find_field(find_class(gen, gen->current_class),
                                               e->as.ident);
                if (field != NULL) cls = field->type;
            }
            return is_float_type_name(cls);
        }
        case TESS_EXPR_MEMBER: {
            /* Float-typed field access (self->b, t->value) */
            if (!e->as.member.object || !e->as.member.name) return false;
            const char *cls = expr_class(gen, e->as.member.object);
            if (cls == NULL) return false;
            tess_field *field = find_field(find_class(gen, cls), e->as.member.name);
            return field != NULL && is_float_type_name(field->type);
        }
        case TESS_EXPR_CALL: {
            if (e->as.call.callee && e->as.call.callee->kind == TESS_EXPR_IDENT) {
                if (strcmp(e->as.call.callee->as.ident, "float") == 0) {
                    return true;
                }
                const char *ret = fn_ret_type_name(
                    gen, e->as.call.callee->as.ident);
                if (is_float_type_name(ret)) {
                    return true;
                }
            } else if (e->as.call.callee &&
                       e->as.call.callee->kind == TESS_EXPR_MEMBER) {
                /* math.* functions all return double. */
                tess_expr *obj = e->as.call.callee->as.member.object;
                if (obj != NULL && (obj->kind == TESS_EXPR_MODULE ||
                                    obj->kind == TESS_EXPR_IDENT)) {
                    const char *mt = obj->kind == TESS_EXPR_MODULE
                        ? module_resolve(gen, obj->as.module)
                        : module_resolve(gen, obj->as.ident);
                    /* Native module names pass through when no user alias
                     * was registered for them (@math without an import). */
                    if (mt == NULL && obj->kind == TESS_EXPR_MODULE) {
                        mt = obj->as.module;
                    }
                    if (mt != NULL && strcmp(mt, "math") == 0 &&
                        c99_is_math_function(e->as.call.callee->as.member.name)) {
                        return true;
                    }
                }
                const char *ret = method_ret_type_name(
                    gen, e->as.call.callee->as.member.object,
                    e->as.call.callee->as.member.name);
                if (is_float_type_name(ret)) {
                    return true;
                }
            }
            return false;
        }
        case TESS_EXPR_INDEX:
            return is_float_type_name(expr_element_type(gen, e->as.index.object));
        case TESS_EXPR_UNARY:
            if (e->as.unary.op == TESS_UN_DEREFERENCE)
                return is_float_type_name(expr_element_type(gen, e->as.unary.operand));
            return e->as.unary.op != TESS_UN_ADDRESS &&
                   expr_is_float_like(gen, e->as.unary.operand);
        case TESS_EXPR_TERNARY:
            return expr_is_float_like(gen, e->as.ternary.then_expr) ||
                   expr_is_float_like(gen, e->as.ternary.else_expr);
        case TESS_EXPR_BINARY: {
            /* Arithmetic expressions with at least one float operand */
            bool lhs_float = expr_is_float_like(gen, e->as.binary.lhs);
            bool rhs_float = expr_is_float_like(gen, e->as.binary.rhs);
            return (lhs_float || rhs_float) &&
                   (e->as.binary.op == TESS_BIN_ADD || e->as.binary.op == TESS_BIN_SUB ||
                    e->as.binary.op == TESS_BIN_MUL || e->as.binary.op == TESS_BIN_DIV ||
                    e->as.binary.op == TESS_BIN_MOD);
        }
        default: return false;
    }
}

static bool expr_is_string_like(c99_codegen *gen, tess_expr *e) {
    if (!e) return false;
    switch (e->kind) {
        case TESS_EXPR_STRING: return true;
        case TESS_EXPR_IDENT: {
            const char *cls = get_var_class(gen, e->as.ident);
            /* Bare field name inside a method (maps to self->field) */
            if (cls == NULL && gen->current_class) {
                tess_field *field = find_field(find_class(gen, gen->current_class),
                                               e->as.ident);
                if (field != NULL) cls = field->type;
            }
            return cls != NULL && strcmp(cls, "str") == 0;
        }
        case TESS_EXPR_MEMBER: {
            /* String-typed field access (self->b, t->name), or a bare method
             * reference whose declared return type is str. */
            if (!e->as.member.object || !e->as.member.name) return false;
            const char *cls = expr_class(gen, e->as.member.object);
            if (cls == NULL) return false;
            tess_field *field = find_field(find_class(gen, cls), e->as.member.name);
            if (field != NULL) {
                return field->type != NULL &&
                       (strcmp(field->type, "str") == 0 ||
                        strcmp(field->type, "string") == 0);
            }
            const char *ret = method_ret_type_name(
                gen, e->as.member.object, e->as.member.name);
            return ret != NULL && (strcmp(ret, "str") == 0 ||
                                   strcmp(ret, "string") == 0);
        }
        case TESS_EXPR_BINARY:
            if (e->as.binary.op != TESS_BIN_ADD) return false;
            return expr_is_string_like(gen, e->as.binary.lhs) &&
                   expr_is_string_like(gen, e->as.binary.rhs);
        case TESS_EXPR_CALL: {
            if (e->as.call.callee && e->as.call.callee->kind == TESS_EXPR_IDENT) {
                const char *name = e->as.call.callee->as.ident;
                if (strcmp(name, "str") == 0 || strcmp(name, "input") == 0 ||
                    strcmp(name, "join") == 0) {
                    return true;
                }
                const char *ret = fn_ret_type_name(gen, name);
                if (ret != NULL && (strcmp(ret, "str") == 0 ||
                                    strcmp(ret, "string") == 0)) {
                    return true;
                }
            } else if (e->as.call.callee &&
                       e->as.call.callee->kind == TESS_EXPR_MEMBER) {
                /* Builtin string methods that produce a new string keep the
                 * chain string-dispatched (s.trim().len(), put(s.upper())). */
                const c99_str_method *sm = c99_str_method_lookup(
                    e->as.call.callee->as.member.name);
                if (sm != NULL && sm->ret_str &&
                    expr_is_string_like(gen, e->as.call.callee->as.member.object)) {
                    return true;
                }
                const char *ret = method_ret_type_name(
                    gen, e->as.call.callee->as.member.object,
                    e->as.call.callee->as.member.name);
                if (ret != NULL && (strcmp(ret, "str") == 0 ||
                                    strcmp(ret, "string") == 0)) {
                    return true;
                }
            }
            return false;
        }
        case TESS_EXPR_INDEX: {
            /* Indexing a string yields a character (int), not a string. Only
             * arrays/slices whose element type is `str` produce strings. */
            if (expr_is_string_like(gen, e->as.index.object)) return false;
            const char *element = expr_element_type(gen, e->as.index.object);
            return element != NULL &&
                   (strcmp(element, "str") == 0 ||
                    strcmp(element, "string") == 0);
        }
        case TESS_EXPR_TERNARY:
            return expr_is_string_like(gen, e->as.ternary.then_expr) &&
                   expr_is_string_like(gen, e->as.ternary.else_expr);
        default: return false;
    }
}

/* If `value` constructs an instance of a known class, return its name. */
static const char *construction_class(c99_codegen *gen, tess_expr *value) {
    if (value == NULL) return NULL;
    tess_expr *member = NULL;
    if (value->kind == TESS_EXPR_CALL &&
        value->as.call.callee != NULL &&
        value->as.call.callee->kind == TESS_EXPR_MEMBER) {
        member = value->as.call.callee;
    } else if (value->kind == TESS_EXPR_MEMBER) {
        member = value;
    }
    if (member == NULL || member->as.member.name == NULL) return NULL;
    if (strcmp(member->as.member.name, "new") != 0 &&
        strcmp(member->as.member.name, "init") != 0) {
        return NULL;
    }
    tess_expr *obj = member->as.member.object;
    if (obj == NULL || obj->kind != TESS_EXPR_IDENT) return NULL;
    return is_class_name(gen, obj->as.ident) ? obj->as.ident : NULL;
}

static bool expr_is_null(c99_codegen *gen, tess_expr *e) {
    (void)gen;
    return e != NULL && e->kind == TESS_EXPR_NULL;
}

/* Find a declared field named `name` on class `cls`. */
static tess_field *find_field(tess_class *cls, const char *name) {
    if (cls == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < cls->field_count; i++) {
        if (strcmp(cls->fields[i].name, name) == 0) return &cls->fields[i];
    }
    return NULL;
}

/* Find a declared class by name. */
static tess_class *find_class(c99_codegen *gen, const char *name) {
    if (gen == NULL || gen->program == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st && st->kind == TESS_STMT_CLASS && st->as.class_decl &&
            strcmp(st->as.class_decl->name, name) == 0) {
            return st->as.class_decl;
        }
    }
    return NULL;
}

/* True when `cls` declares a method named `method`. */
static bool class_has_method(c99_codegen *gen, const char *cls,
                             const char *method) {
    if (cls == NULL || method == NULL) return false;
    tess_class *c = find_class(gen, cls);
    if (c == NULL) return false;
    for (size_t i = 0; i < c->method_count; i++) {
        if (strcmp(c->methods[i].name, method) == 0) return true;
    }
    return false;
}

/* The AST declaration of a top-level Terra function, or NULL. */
static tess_stmt *find_fn_decl(c99_codegen *gen, const char *name) {
    if (gen == NULL || gen->program == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st != NULL && st->kind == TESS_STMT_FN && st->as.fn.name != NULL &&
            strcmp(st->as.fn.name, name) == 0)
            return st;
    }
    return NULL;
}

/* Declared return type (Tesseract-level) of the top-level fn `name`, or NULL
 * when no such fn exists or it returns nothing. */
static const char *fn_ret_type_name(c99_codegen *gen, const char *name) {
    if (gen == NULL || gen->program == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st && st->kind == TESS_STMT_FN &&
            strcmp(st->as.fn.name, name) == 0) {
            return st->as.fn.ret_type;
        }
    }
    /* Functions auto-imported from C headers have no AST declaration; the
     * checker publishes their signatures on the program. */
    for (size_t i = 0; i < gen->program->c_fn_count; i++) {
        if (strcmp(gen->program->c_fns[i].name, name) == 0)
            return gen->program->c_fns[i].ret_type;
    }
    return NULL;
}

static bool fn_returns_opaque_pointer(c99_codegen *gen, const char *name) {
    if (gen == NULL || gen->program == NULL || name == NULL) return false;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st == NULL || st->kind != TESS_STMT_FN ||
            !st->as.fn.external || st->as.fn.ret_type == NULL ||
            strcmp(st->as.fn.name, name) != 0) continue;
        return !is_builtin_type_name(st->as.fn.ret_type) &&
               !is_class_name(gen, st->as.fn.ret_type) &&
               !is_record_name(gen, st->as.fn.ret_type);
    }
    return false;
}

static void append_fn_return_type(c99_codegen *gen, tess_stmt *stmt) {
    const char *ret = stmt->as.fn.ret_type;
    if (ret == NULL || strcmp(ret, "null") == 0) {
        append_str(gen, "void ");
    } else if (stmt->as.fn.external && !is_builtin_type_name(ret) &&
               !is_class_name(gen, ret) && !is_record_name(gen, ret)) {
        append_fprintf(gen, "%s* ", ret);
    } else {
        append_return_type(gen, ret);
        append_str(gen, " ");
    }
}

/* Declared return type of the method `method_name` called on `obj_expr`, or
 * NULL when the receiver or method is unknown / returns nothing. */
static const char *method_ret_type_name(c99_codegen *gen, tess_expr *obj_expr,
                                        const char *method_name) {
    if (obj_expr == NULL || method_name == NULL) return NULL;
    const char *cls = expr_class(gen, obj_expr);
    if (cls == NULL) return NULL;
    tess_class *c = find_class(gen, cls);
    if (c == NULL) return NULL;
    for (size_t i = 0; i < c->method_count; i++) {
        if (strcmp(c->methods[i].name, method_name) == 0) {
            return c->methods[i].ret_type;
        }
    }
    return NULL;
}

static const char *fn_param_type_name(c99_codegen *gen, const char *name,
                                      size_t index) {
    if (gen == NULL || gen->program == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st != NULL && st->kind == TESS_STMT_FN &&
            strcmp(st->as.fn.name, name) == 0 &&
            index < st->as.fn.param_count)
            return st->as.fn.params[index].type;
    }
    return NULL;
}

static const char *method_param_type_name(c99_codegen *gen, const char *cls,
                                          const char *method, size_t index) {
    tess_class *decl = find_class(gen, cls);
    if (decl == NULL || method == NULL) return NULL;
    for (size_t i = 0; i < decl->method_count; i++)
        if (strcmp(decl->methods[i].name, method) == 0 &&
            index < decl->methods[i].param_count)
            return decl->methods[i].params[index].type;
    return NULL;
}

static const char *call_arg_type_name(c99_codegen *gen, tess_expr *callee,
                                      size_t index) {
    if (callee == NULL) return NULL;
    if (callee->kind == TESS_EXPR_IDENT)
        return fn_param_type_name(gen, callee->as.ident, index);
    if (callee->kind == TESS_EXPR_MEMBER) {
        const char *cls = expr_class(gen, callee->as.member.object);
        return method_param_type_name(gen, cls, callee->as.member.name, index);
    }
    return NULL;
}

/* Static class of an object expression, or NULL when it is not a known class
 * instance. Handles `self`, tracked variables (including `__auto_type`
 * temporaries holding a member of a class-typed field) and `A.new` values. */
static const char *expr_class(c99_codegen *gen, tess_expr *e) {
    if (e == NULL) return NULL;
    if (e->kind == TESS_EXPR_IDENT) {
        if (strcmp(e->as.ident, "self") == 0) return gen->current_class;
        const char *cls = get_var_class(gen, e->as.ident);
        if (cls != NULL && is_class_name(gen, cls)) return cls;
        if (is_class_name(gen, e->as.ident)) return e->as.ident;
        /* Bare field of the current class (`other.setx(...)` in a method). */
        if (gen->current_class != NULL) {
            tess_field *field = find_field(find_class(gen, gen->current_class),
                                           e->as.ident);
            if (field != NULL && is_class_name(gen, field->type))
                return field->type;
        }
        return NULL;
    }
    if (e->kind == TESS_EXPR_MEMBER) {
        const char *owner = expr_class(gen, e->as.member.object);
        if (owner != NULL) {
            tess_field *field = find_field(find_class(gen, owner), e->as.member.name);
            return field != NULL && is_class_name(gen, field->type)
                ? field->type : NULL;
        }
        tess_record *record = find_record(
            gen, expr_record_type(gen, e->as.member.object));
        if (record != NULL) for (size_t i = 0; i < record->field_count; i++)
            if (strcmp(record->fields[i].name, e->as.member.name) == 0)
                return is_class_name(gen, record->fields[i].type)
                    ? record->fields[i].type : NULL;
        return NULL;
    }
    if (e->kind == TESS_EXPR_CALL && e->as.call.callee != NULL) {
        const char *ret = NULL;
        if (e->as.call.callee->kind == TESS_EXPR_IDENT) {
            /* weak(x) and strong(x) keep the class of their argument. */
            const char *bname = e->as.call.callee->as.ident;
            if ((strcmp(bname, "weak") == 0 || strcmp(bname, "strong") == 0) &&
                e->as.call.arg_count == 1)
                return expr_class(gen, e->as.call.args[0]);
            ret = fn_ret_type_name(gen, bname);
        }
        else if (e->as.call.callee->kind == TESS_EXPR_MEMBER)
            ret = method_ret_type_name(gen, e->as.call.callee->as.member.object,
                                       e->as.call.callee->as.member.name);
        if (is_class_name(gen, ret)) return ret;
    }
    return construction_class(gen, e);
}

/* Declared Tesseract type of a class or record field access, or NULL. */
static const char *member_field_type(c99_codegen *gen, tess_expr *e) {
    if (gen == NULL || e == NULL || e->kind != TESS_EXPR_MEMBER ||
        e->as.member.object == NULL || e->as.member.name == NULL) return NULL;
    const char *cls = expr_class(gen, e->as.member.object);
    if (cls != NULL) {
        tess_field *field = find_field(find_class(gen, cls), e->as.member.name);
        if (field != NULL) return field->type;
    }
    tess_record *record = find_record(gen,
        expr_record_type(gen, e->as.member.object));
    if (record != NULL) {
        for (size_t i = 0; i < record->field_count; i++) {
            if (strcmp(record->fields[i].name, e->as.member.name) == 0)
                return record->fields[i].type;
        }
    }
    return NULL;
}

/* Element type when `object` evaluates to a slice (variable, class/record
 * field, or a slice literal), or NULL when it is not a slice. */
static const char *slice_object_element_type(c99_codegen *gen,
                                             tess_expr *object) {
    if (object == NULL) return NULL;
    if (object->kind == TESS_EXPR_SLICE)
        return expr_element_type(gen, object);
    if (object->kind == TESS_EXPR_IDENT) {
        const char *cls = get_var_class(gen, object->as.ident);
        if (cls != NULL && strcmp(cls, "terra_slice") == 0) {
            const char *element = get_var_element(gen, object->as.ident);
            return element != NULL ? element : "i64";
        }
        return NULL;
    }
    if (object->kind == TESS_EXPR_CALL && object->as.call.callee != NULL) {
        const char *ret = NULL;
        if (object->as.call.callee->kind == TESS_EXPR_IDENT) {
            ret = fn_ret_type_name(gen, object->as.call.callee->as.ident);
        } else if (object->as.call.callee->kind == TESS_EXPR_MEMBER) {
            tess_expr *callee = object->as.call.callee;
            const c99_str_method *sm = c99_str_method_lookup(callee->as.member.name);
            if (sm != NULL && sm->flag == RT_STR_SPLIT) return "str";
            ret = method_ret_type_name(gen, callee->as.member.object,
                                       callee->as.member.name);
        }
        if (ret != NULL && strncmp(ret, "slice[", 6) == 0)
            return slice_element_decl_type(ret);
        if (ret != NULL && (strcmp(ret, "slice") == 0 ||
                            strcmp(ret, "terra_slice") == 0))
            return "i64";
    }
    const char *field_type = member_field_type(gen, object);
    if (field_type != NULL && strncmp(field_type, "slice[", 6) == 0)
        return slice_element_decl_type(field_type);
    return NULL;
}

/* True for a fixed-size array value whose `sizeof` gives its element count:
 * an array literal, an untyped/typed local, or a class/record field. */
static bool object_is_fixed_array(c99_codegen *gen, tess_expr *e) {
    if (e == NULL) return false;
    if (e->kind == TESS_EXPR_ARRAY) return true;
    if (e->kind == TESS_EXPR_IDENT) {
        const char *cls = get_var_class(gen, e->as.ident);
        return cls != NULL && strcmp(cls, "fixedarray") == 0;
    }
    const char *field_type = member_field_type(gen, e);
    return field_type != NULL && strchr(field_type, '[') != NULL &&
           strncmp(field_type, "slice[", 6) != 0;
}

static bool sequence_length_known(c99_codegen *gen, tess_expr *object) {
    if (object == NULL) return false;
    if (object->kind == TESS_EXPR_ARRAY || object->kind == TESS_EXPR_SLICE)
        return true;
    if (object->kind == TESS_EXPR_IDENT) {
        const char *cls = get_var_class(gen, object->as.ident);
        return cls != NULL &&
               (strcmp(cls, "fixedarray") == 0 ||
                strcmp(cls, "terra_slice") == 0);
    }
    const char *field_type = member_field_type(gen, object);
    return field_type != NULL && strchr(field_type, '[') != NULL;
}

static void append_sequence_length(c99_codegen *gen, tess_expr *object) {
    if (object == NULL) { gen->failed = true; return; }
    if (object->kind == TESS_EXPR_ARRAY) {
        append_fprintf(gen, "%zu", object->as.array.count);
        return;
    }
    if (object->kind == TESS_EXPR_SLICE) {
        append_str(gen, "("); c99_codegen_expr(gen, object);
        append_str(gen, ").len");
        return;
    }
    if (object->kind == TESS_EXPR_IDENT) {
        const char *cls = get_var_class(gen, object->as.ident);
        if (cls != NULL && strcmp(cls, "terra_slice") == 0) {
            append_str(gen, "("); c99_codegen_expr(gen, object);
            append_str(gen, ").len");
            return;
        }
        if (cls != NULL && strcmp(cls, "fixedarray") == 0) {
            append_str(gen, "(sizeof("); c99_codegen_expr(gen, object);
            append_str(gen, ") / sizeof(("); c99_codegen_expr(gen, object);
            append_str(gen, ")[0]))");
            return;
        }
    }
    const char *field_type = member_field_type(gen, object);
    if (field_type != NULL && strncmp(field_type, "slice[", 6) == 0) {
        append_str(gen, "("); c99_codegen_expr(gen, object);
        append_str(gen, ").len");
        return;
    }
    if (field_type != NULL && strchr(field_type, '[') != NULL) {
        append_str(gen, "(sizeof("); c99_codegen_expr(gen, object);
        append_str(gen, ") / sizeof(("); c99_codegen_expr(gen, object);
        append_str(gen, ")[0]))");
        return;
    }
    gen->failed = true;
}

/* Which statically-known bound guards indexing into `object`:
 * 1 = literal count / string byte length, 2 = sizeof array, 3 = strlen. */
static int safe_index_bound_kind(c99_codegen *gen, tess_expr *object) {
    if (object == NULL) return 0;
    if (object->kind == TESS_EXPR_ARRAY || object->kind == TESS_EXPR_STRING)
        return 1;
    if (object_is_fixed_array(gen, object)) return 2;
    if (expr_is_string_like(gen, object)) return 3;
    return 0;
}

static void append_safe_index_bound(c99_codegen *gen, tess_expr *object,
                                    int kind) {
    if (kind == 1) {
        if (object->kind == TESS_EXPR_ARRAY) {
            append_fprintf(gen, "%zu", object->as.array.count);
        } else {
            append_fprintf(gen, "%zu", object->as.string.len);
        }
    } else if (kind == 2) {
        append_str(gen, "(sizeof("); c99_codegen_expr(gen, object);
        append_str(gen, ") / sizeof(("); c99_codegen_expr(gen, object);
        append_str(gen, ")[0]))");
    } else {
        append_str(gen, "strlen("); c99_codegen_expr(gen, object);
        append_str(gen, ")");
    }
}

static void append_safe_index_value(c99_codegen *gen, tess_expr *index) {
    if (expr_is_unsigned_integer(gen, index))
        append_str(gen, "terra_checked_index_unsigned((unsigned long long)(");
    else
        append_str(gen, "terra_checked_index_signed((long long)(");
    if (index != NULL) c99_codegen_expr(gen, index);
    else append_str(gen, "0");
    append_str(gen, "))");
}

static bool is_field_of_current_class(c99_codegen *gen, const char *name) {
    if (!gen || !gen->current_class || !name || !gen->program) return false;
    for (size_t i = 0; i < gen->program->count; i++) {
        tess_stmt *st = gen->program->items[i];
        if (st && st->kind == TESS_STMT_CLASS && st->as.class_decl &&
            strcmp(st->as.class_decl->name, gen->current_class) == 0) {
            tess_class *cls = st->as.class_decl;
            for (size_t j = 0; j < cls->field_count; j++) {
                if (strcmp(cls->fields[j].name, name) == 0) return true;
            }
            return false;
        }
    }
    return false;
}

/* Imported module alias -> module key resolution. */
static bool module_add(c99_codegen *gen, const char *alias, const char *target) {
    if (!gen || !alias || !target) return true;
    for (size_t i = 0; i < gen->module_alias_count; i++) {
        if (strcmp(gen->module_aliases[i], alias) == 0) {
            char *replacement = strdup(target);
            if (!replacement) { gen->failed = true; return false; }
            free(gen->module_targets[i]);
            gen->module_targets[i] = replacement;
            return true;
        }
    }
    if (gen->module_alias_count == gen->module_alias_cap) {
        size_t cap = gen->module_alias_cap == 0 ? 8 : gen->module_alias_cap * 2;
        char **names = realloc(gen->module_aliases, cap * sizeof(char*));
        if (!names) { gen->failed = true; return false; }
        gen->module_aliases = names;
        char **tgts = realloc(gen->module_targets, cap * sizeof(char*));
        if (!tgts) { gen->failed = true; return false; }
        gen->module_targets = tgts;
        gen->module_alias_cap = cap;
    }
    char *al = strdup(alias);
    char *tg = strdup(target);
    if (!al || !tg) { free(al); free(tg); gen->failed = true; return false; }
    gen->module_aliases[gen->module_alias_count] = al;
    gen->module_targets[gen->module_alias_count] = tg;
    gen->module_alias_count++;
    return true;
}

static const char *module_resolve(c99_codegen *gen, const char *alias) {
    if (!gen || !gen->module_aliases || !gen->module_targets || !alias) {
        return NULL;
    }
    for (size_t i = 0; i < gen->module_alias_count; i++) {
        if (strcmp(gen->module_aliases[i], alias) == 0) {
            return gen->module_targets[i];
        }
    }
    return NULL;
}

/**
 * @brief Generate C99 code for an expression
 */
/* C spelling of a binary operator, including its surrounding spaces. */
static void append_binary_op(c99_codegen *gen, tess_binary_op op) {
    switch (op) {
        case TESS_BIN_OR: append_str(gen, " || "); break;
        case TESS_BIN_AND: append_str(gen, " && "); break;
        case TESS_BIN_BIT_OR: append_str(gen, " | "); break;
        case TESS_BIN_BIT_XOR: append_str(gen, " ^ "); break;
        case TESS_BIN_BIT_AND: append_str(gen, " & "); break;
        case TESS_BIN_EQ: append_str(gen, " == "); break;
        case TESS_BIN_NE: append_str(gen, " != "); break;
        case TESS_BIN_LT: append_str(gen, " < "); break;
        case TESS_BIN_LE: append_str(gen, " <= "); break;
        case TESS_BIN_GT: append_str(gen, " > "); break;
        case TESS_BIN_GE: append_str(gen, " >= "); break;
        case TESS_BIN_ADD: append_str(gen, " + "); break;
        case TESS_BIN_SUB: append_str(gen, " - "); break;
        case TESS_BIN_MUL: append_str(gen, " * "); break;
        case TESS_BIN_DIV: append_str(gen, " / "); break;
        case TESS_BIN_MOD: append_str(gen, " % "); break;
        case TESS_BIN_SHL: append_str(gen, " << "); break;
        case TESS_BIN_SHR: append_str(gen, " >> "); break;
        default: append_str(gen, " /* unknown operator */ "); break;
    }
}

/* If `e` is a call to an async function, return its declaration. */
static tess_stmt *async_fn_of_call(c99_codegen *gen, tess_expr *e) {
    if (gen == NULL || e == NULL || e->kind != TESS_EXPR_CALL ||
        e->as.call.callee == NULL ||
        e->as.call.callee->kind != TESS_EXPR_IDENT)
        return NULL;
    tess_stmt *fn = find_fn_decl(gen, e->as.call.callee->as.ident);
    return fn != NULL && fn->as.fn.is_async ? fn : NULL;
}

/* Element type T of a `task[T]` expression; "null" means the task has no
 * result. Returns NULL when the expression is not a task. */
static const char *await_element_type(c99_codegen *gen, tess_expr *e) {
    if (gen == NULL || e == NULL) return NULL;
    if (e->kind == TESS_EXPR_IDENT) {
        const char *type = get_var_class(gen, e->as.ident);
        if (type == NULL || strncmp(type, "task[", 5) != 0) return NULL;
        static char element[128];
        const char *begin = type + 5;
        size_t n = strcspn(begin, "]");
        if (n >= sizeof element) return NULL;
        memcpy(element, begin, n);
        element[n] = '\0';
        return element;
    }
    tess_stmt *fn = async_fn_of_call(gen, e);
    if (fn != NULL) return fn->as.fn.ret_type != NULL ? fn->as.fn.ret_type
                                                     : "null";
    return NULL;
}

/* Poll the stop-the-world request from a thread that participates in it. */
static void append_safepoint(c99_codegen *gen) {
    if (!gen->uses_spawn) return;
    append_indent(gen);
    append_str(gen, "terra_safepoint();\n");
}

/* `#pragma omp parallel for` with optional reduction clauses, guarded so the
 * program also builds without -fopenmp. */
static void append_openmp_pragma(c99_codegen *gen, tess_stmt *stmt) {
    /* Threads exist from this point on: reference counts become atomic. */
    gen->threaded = true;
    append_indent(gen);
    append_str(gen, "#ifdef _OPENMP\n");
    append_indent(gen);
    append_str(gen, "#pragma omp parallel for");
    for (size_t i = 0; i < stmt->as.for_stmt.reduction_count; i++) {
        const char *op;
        switch ((tess_binary_op)stmt->as.for_stmt.reduction_ops[i]) {
            case TESS_BIN_SUB: op = "-"; break;
            case TESS_BIN_MUL: op = "*"; break;
            case TESS_BIN_BIT_AND: op = "&"; break;
            case TESS_BIN_BIT_OR: op = "|"; break;
            case TESS_BIN_BIT_XOR: op = "^"; break;
            default: op = "+"; break;
        }
        append_fprintf(gen, " reduction(%s:%s)", op,
                       stmt->as.for_stmt.reduction_vars[i]);
    }
    append_str(gen, "\n");
    append_indent(gen);
    append_str(gen, "#endif\n");
}

static void c99_codegen_expr(c99_codegen *gen, tess_expr *expr) {
    if (!gen || !expr) return;
    
    switch (expr->kind) {
        case TESS_EXPR_INT: {
            append_fprintf(gen, "%" PRId64, expr->as.int_value);
            break;
        }
        case TESS_EXPR_INDEX: {
            tess_expr *object = expr->as.index.object;
            const char *slice_element = slice_object_element_type(gen, object);
            /* Bounds checks are emitted as a checked subscript rather than a
             * comma expression so the result stays an lvalue (`&a[i]`,
             * assignments) even in --safe mode. */
            if (slice_element != NULL) {
                if (gen->safe) {
                    append_str(gen, "(*(");
                    append_str(gen, tess_type_to_c(slice_element));
                    append_str(gen, "*)terra_safe_slice_index((terra_slice)(");
                    c99_codegen_expr(gen, object);
                    append_str(gen, "), ");
                    append_safe_index_value(gen, expr->as.index.index);
                    append_str(gen, ", sizeof(");
                    append_str(gen, tess_type_to_c(slice_element));
                    append_str(gen, ")))");
                    break;
                }
                append_str(gen, "((");
                append_str(gen, tess_type_to_c(slice_element));
                append_str(gen, "*)(("); c99_codegen_expr(gen, object);
                append_str(gen, ").data))[");
                if (gen->safe) {
                    append_str(gen, "terra_check_index(");
                    append_safe_index_value(gen, expr->as.index.index);
                    append_str(gen, ", ");
                    c99_codegen_expr(gen, object);
                    append_str(gen, ").len)");
                } else {
                    c99_codegen_expr(gen, expr->as.index.index);
                }
                append_str(gen, "]");
                break;
            }
            int bound_kind = gen->safe ? safe_index_bound_kind(gen, object) : 0;
            if (bound_kind == 3) {
                gen->runtime_used |= RT_STR_AT;
                append_str(gen, "terra_str_at(");
                c99_codegen_expr(gen, object);
                append_str(gen, ", ");
                append_safe_index_value(gen, expr->as.index.index);
                append_str(gen, ")");
                break;
            }
            append_str(gen, "("); c99_codegen_expr(gen, object);
            append_str(gen, ")[");
            if (bound_kind != 0) {
                append_str(gen, "terra_check_index(");
                append_safe_index_value(gen, expr->as.index.index);
                append_str(gen, ", ");
                append_safe_index_bound(gen, object, bound_kind);
                append_str(gen, ")");
            } else {
                c99_codegen_expr(gen, expr->as.index.index);
            }
            append_str(gen, "]");
            break;
        }
        case TESS_EXPR_ARRAY: {
            append_str(gen, "((");
            append_str(gen, array_is_float(gen, expr)
                               ? "double"
                               : array_is_string(gen, expr)
                                     ? "const char*"
                                     : "int64_t");
            append_str(gen, "[]){");
            for (size_t i = 0; i < expr->as.array.count; i++) {
                if (i) append_str(gen, ", ");
                c99_codegen_expr(gen, expr->as.array.items[i]);
            }
            append_str(gen, "})");
            break;
        }
        case TESS_EXPR_SLICE: {
            tess_expr *sequence = expr->as.slice.object;
            if (gen->safe) {
                const char *element = slice_object_element_type(gen, sequence);
                if (element != NULL) {
                    append_str(gen, "terra_safe_slice_range((terra_slice)(");
                    c99_codegen_expr(gen, sequence);
                    append_str(gen, "), ");
                    append_safe_index_value(gen, expr->as.slice.start);
                    append_str(gen, ", ");
                    append_safe_index_value(gen, expr->as.slice.end);
                    append_fprintf(gen, ", %s, sizeof(%s))",
                                   expr->as.slice.end ? "true" : "false",
                                   tess_type_to_c(element));
                    break;
                }
                if (expr_is_string_like(gen, sequence)) {
                    append_str(gen, "terra_safe_string_range(");
                    c99_codegen_expr(gen, sequence);
                    append_str(gen, ", ");
                    append_safe_index_value(gen, expr->as.slice.start);
                    append_str(gen, ", ");
                    append_safe_index_value(gen, expr->as.slice.end);
                    append_fprintf(gen, "), %s)",
                                   expr->as.slice.end ? "true" : "false");
                    break;
                }
                if (sequence_length_known(gen, sequence)) {
                    const char *fixed_element = expr_element_type(gen, sequence);
                    append_str(gen, "terra_safe_slice_range((terra_slice){ .data = (void*)(");
                    c99_codegen_expr(gen, sequence);
                    append_str(gen, "), .len = (size_t)(");
                    append_sequence_length(gen, sequence);
                    append_fprintf(gen, ") }, ");
                    append_safe_index_value(gen, expr->as.slice.start);
                    append_str(gen, ", ");
                    append_safe_index_value(gen, expr->as.slice.end);
                    append_fprintf(gen, ", %s, sizeof(%s))",
                                   expr->as.slice.end ? "true" : "false",
                                   tess_type_to_c(fixed_element));
                    break;
                }
            }
            bool check_bounds = gen->safe && sequence_length_known(gen, sequence);
            if (check_bounds) {
                append_str(gen, "(terra_check_slice(");
                append_safe_index_value(gen, expr->as.slice.start);
                append_str(gen, ", ");
                if (expr->as.slice.end)
                    append_safe_index_value(gen, expr->as.slice.end);
                else {
                    append_str(gen,
                        "terra_checked_index_unsigned((unsigned long long)(");
                    append_sequence_length(gen, sequence);
                    append_str(gen, "))");
                }
                append_str(gen, ", ");
                append_sequence_length(gen, sequence);
                append_str(gen, ")), ");
            }
            append_str(gen, "((terra_slice){ .data = (void*)&(");
            c99_codegen_expr(gen, sequence);
            append_str(gen, "[");
            if (expr->as.slice.start) c99_codegen_expr(gen, expr->as.slice.start);
            else append_str(gen, "0");
            append_str(gen, "]), .len = (size_t)(");
            if (expr->as.slice.end) c99_codegen_expr(gen, expr->as.slice.end);
            else append_sequence_length(gen, sequence);
            append_str(gen, " - ");
            if (expr->as.slice.start) c99_codegen_expr(gen, expr->as.slice.start);
            else append_str(gen, "0");
            append_str(gen, ") })");
            if (check_bounds) append_str(gen, ")");
            break;
        }
        case TESS_EXPR_RECORD_INIT: {
            append_str(gen, "("); append_str(gen, expr->as.record_init.type_name);
            append_str(gen, "){ ");
            tess_record *record = find_record(
                gen, expr->as.record_init.type_name);
            for (size_t i = 0; i < expr->as.record_init.count; i++) {
                if (i) append_str(gen, ", ");
                append_str(gen, "."); append_ident(gen, expr->as.record_init.names[i]);
                append_str(gen, " = ");
                const char *field_type = NULL;
                if (record != NULL) {
                    for (size_t j = 0; j < record->field_count; j++) {
                        if (strcmp(record->fields[j].name,
                                   expr->as.record_init.names[i]) == 0) {
                            field_type = record->fields[j].type;
                            break;
                        }
                    }
                }
                tess_expr *value = expr->as.record_init.values[i];
                if (field_type != NULL && value != NULL &&
                    value->kind == TESS_EXPR_ARRAY &&
                    strchr(field_type, '[') != NULL)
                    c99_codegen_typed_array_initializer(gen, value, field_type);
                else if (field_type != NULL)
                    c99_codegen_assignment_value(gen, field_type, value);
                else if (value != NULL && value->kind == TESS_EXPR_ARRAY)
                    c99_codegen_array_initializer(gen, value);
                else
                    c99_codegen_expr(gen, value);
            }
            append_str(gen, " }");
            break;
        }
        case TESS_EXPR_FLOAT: {
            char tmp[64];
            snprintf(tmp, sizeof tmp, "%.17g", expr->as.float_value);
            append_str(gen, tmp);
            if (!strchr(tmp, '.') && !strchr(tmp, 'e') && !strchr(tmp, 'E'))
                append_str(gen, ".0");
            break;
        }
        case TESS_EXPR_STRING: {
            append_c_string_literal(gen, expr->as.string.data,
                                    expr->as.string.len);
            break;
        }
        case TESS_EXPR_BOOL: {
            append_str(gen, expr->as.bool_value ? "true" : "false");
            break;
        }
        case TESS_EXPR_NULL: {
            append_str(gen, "NULL");
            break;
        }
        case TESS_EXPR_IDENT: {
            /* Parameters and locals shadow fields of the same name. */
            if (gen->current_class && !is_declared_var(gen, expr->as.ident) &&
                is_field_of_current_class(gen, expr->as.ident)) {
                append_str(gen, "self->");
            }
            append_function_ident(gen, expr->as.ident);
            break;
        }
        case TESS_EXPR_ASSIGN: {
            /* Assignment expressions are parenthesized by their surrounding
             * C context when required by the AST's precedence. */
            const char *target_type = NULL;
            tess_expr *target = expr->as.assign.target;
            if (target != NULL && target->kind == TESS_EXPR_IDENT) {
                target_type = get_var_class(gen, target->as.ident);
                if (target_type == NULL && gen->current_class != NULL) {
                    tess_field *field = find_field(
                        find_class(gen, gen->current_class),
                        target->as.ident);
                    if (field != NULL) target_type = field->type;
                }
            } else if (target != NULL && target->kind == TESS_EXPR_MEMBER) {
                target_type = member_field_type(gen, target);
            } else if (target != NULL && target->kind == TESS_EXPR_INDEX) {
                target_type = expr_element_type(gen,
                                                target->as.index.object);
            }
            c99_codegen_expr(gen, expr->as.assign.target);
            append_str(gen, " = ");
            c99_codegen_assignment_value(gen, target_type,
                                         expr->as.assign.value);
            break;
        }
        case TESS_EXPR_MEMBER: {
            if (!gen || !expr) return;
            const char *member = expr->as.member.name ? expr->as.member.name : "INVALID";
            tess_expr *obj_expr = expr->as.member.object;
            if (obj_expr && obj_expr->kind == TESS_EXPR_MODULE) {
                const char *mod = obj_expr->as.module;
                const char *mem = expr->as.member.name ? expr->as.member.name : "INVALID";
                /* An alias may hide a native module: resolve it before the
                 * whitelist check so `import c as libc` keeps working. */
                const char *resolved = module_resolve(gen, mod);
                if (resolved != NULL) mod = resolved;
                if (mod && (strcmp(mod, "c") == 0 || strcmp(mod, "libc") == 0 ||
                            strcmp(mod, "std") == 0 || strcmp(mod, "math") == 0)) {
                    append_str(gen, mem);
                } else {
                    append_fprintf(gen, "%s_%s", mod ? mod : "", mem);
                }
                break;
            }

            if (obj_expr && obj_expr->kind == TESS_EXPR_IDENT &&
                module_resolve(gen, obj_expr->as.ident) != NULL) {
                append_ident(gen, module_resolve(gen, obj_expr->as.ident));
                append_str(gen, "_");
                append_ident(gen, member);
                break;
            }

            if (is_record_name(gen, expr_record_type(gen, obj_expr))) {
                append_str(gen, "("); c99_codegen_expr(gen, obj_expr);
                append_str(gen, ")."); append_ident(gen, member);
                break;
            }

            /* `Class.new` / static member of a known class. */
            if (obj_expr && obj_expr->kind == TESS_EXPR_IDENT &&
                is_class_name(gen, obj_expr->as.ident)) {
                const char *cls = obj_expr->as.ident;
                if (strcmp(member, "new") == 0) {
                    append_fprintf(gen,
                        "(%s*)%s(1, sizeof(%s), %s_rc_deinit, %s_rc_children)",
                        cls, gen->safe ? "terra_safe_rc_calloc" : "terra_rc_calloc",
                        cls, cls, cls);
                } else {
                    append_ident(gen, cls);
                    append_str(gen, "_");
                    append_ident(gen, member);
                }
                break;
            }

            /* Method referenced without parentheses (`t.run;`) is a call. */
            const char *cls = expr_class(gen, obj_expr);
            if (cls != NULL && class_has_method(gen, cls, member)) {
                bool static_call = obj_expr != NULL &&
                    obj_expr->kind == TESS_EXPR_IDENT &&
                    is_class_name(gen, obj_expr->as.ident);
                append_ident(gen, cls);
                append_str(gen, "_");
                append_ident(gen, member);
                append_str(gen, "(");
                if (obj_expr != NULL) {
                    if (static_call) append_str(gen, "NULL");
                    else append_class_receiver(gen, cls, obj_expr);
                } else {
                    append_class_receiver(gen, cls, NULL);
                }
                append_str(gen, ")");
                break;
            }

            if (obj_expr) {
                append_str(gen, "(");
                if (cls != NULL)
                    append_class_receiver(gen, cls, obj_expr);
                else
                    c99_codegen_expr(gen, obj_expr);
                append_str(gen, ")->");
                append_ident(gen, member);
            } else {
                if (gen->current_class != NULL)
                    append_class_receiver(gen, gen->current_class, NULL);
                else
                    append_str(gen, "self");
                append_str(gen, "->");
                append_ident(gen, member);
            }
            break;
        }
        case TESS_EXPR_CALL: {
            /* Handle member calls (methods) with dispatch. */
            if (expr->as.call.callee && expr->as.call.callee->kind == TESS_EXPR_MEMBER) {
                tess_expr *obj_expr = expr->as.call.callee->as.member.object;
                const char *method = expr->as.call.callee->as.member.name ? expr->as.call.callee->as.member.name : "INVALID";
                const char *chan_type = channel_receiver_type(gen, obj_expr);
                if (chan_type != NULL) {
                    const char *elem = channel_element_type(chan_type);
                    const char *elem_c = elem != NULL ? tess_type_to_c(elem)
                                                      : "int64_t";
                    if (strcmp(method, "send") == 0 &&
                        expr->as.call.arg_count == 1) {
                        append_str(gen, "terra_channel_send(");
                        c99_codegen_expr(gen, obj_expr);
                        append_fprintf(gen, ", &(%s){ ", elem_c);
                        c99_codegen_expr(gen, expr->as.call.args[0]);
                        append_fprintf(gen, " }, sizeof(%s))", elem_c);
                    } else if (strcmp(method, "recv") == 0 &&
                               expr->as.call.arg_count == 0) {
                        append_str(gen, "TERRA_CHANNEL_RECV(");
                        c99_codegen_expr(gen, obj_expr);
                        append_fprintf(gen, ", %s)", elem_c);
                    } else if (strcmp(method, "close") == 0 &&
                               expr->as.call.arg_count == 0) {
                        append_str(gen, "terra_channel_close(");
                        c99_codegen_expr(gen, obj_expr);
                        append_str(gen, ")");
                    } else {
                        gen->failed = true;
                    }
                    break;
                }
                const char *recv_type = atomic_receiver_type(gen, obj_expr);
                if (recv_type != NULL) {
                    /* Atomic operations lower to GCC/Clang __atomic builtins
                     * with sequential consistency. The receiver is evaluated
                     * once, for its address. */
                    const char *op = NULL;
                    if (strcmp(method, "load") == 0) op = "__atomic_load_n";
                    else if (strcmp(method, "store") == 0) op = "__atomic_store_n";
                    else if (strcmp(method, "exchange") == 0) op = "__atomic_exchange_n";
                    else if (strcmp(method, "fetch_add") == 0) op = "__atomic_fetch_add";
                    else if (strcmp(method, "fetch_sub") == 0) op = "__atomic_fetch_sub";
                    if (op == NULL && strcmp(method, "compare_exchange") == 0) {
                        /* Expected is an lvalue: C updates it on failure. */
                        append_str(gen, "__atomic_compare_exchange_n(&(");
                        c99_codegen_expr(gen, obj_expr);
                        append_str(gen, "), &(");
                        c99_codegen_expr(gen, expr->as.call.args[0]);
                        append_str(gen, "), ");
                        c99_codegen_expr(gen, expr->as.call.args[1]);
                        append_str(gen, ", 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)");
                        break;
                    }
                    if (op == NULL) {
                        gen->failed = true;
                        break;
                    }
                    append_str(gen, op);
                    append_str(gen, "(&(");
                    c99_codegen_expr(gen, obj_expr);
                    append_str(gen, ")");
                    for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                        append_str(gen, ", ");
                        c99_codegen_expr(gen, expr->as.call.args[i]);
                    }
                    append_str(gen, ", __ATOMIC_SEQ_CST)");
                    break;
                }
                
                /* Special: ClassName.new / ClassName.init */
                if (obj_expr && obj_expr->kind == TESS_EXPR_IDENT && is_class_name(gen, obj_expr->as.ident)) {
                    const char *cls = obj_expr->as.ident;
                    if (strcmp(method, "new") == 0) {
                        append_fprintf(gen,
                            "(%s*)%s(1, sizeof(%s), %s_rc_deinit, %s_rc_children)",
                            cls, gen->safe ? "terra_safe_rc_calloc" : "terra_rc_calloc",
                            cls, cls, cls);
                        break;
                    }
                    if (strcmp(method, "init") == 0) {
                        if (!class_has_method(gen, cls, "init")) {
                            /* Sema rejects this first; stay defensive here. */
                            gen->failed = true;
                            break;
                        }
                        append_ident(gen, cls);
                        append_str(gen, "_init_new(");
                        for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                            if (i != 0) append_str(gen, ", ");
                            if (expr->as.call.args[i])
                                c99_codegen_assignment_value(gen,
                                    method_param_type_name(gen, cls, "init", i),
                                    expr->as.call.args[i]);
                            else append_str(gen, "NULL");
                        }
                        append_str(gen, ")");
                        break;
                    }
                }
                
                /* Native C interop: @c.printf(...) -> printf(...) */
                if (obj_expr && obj_expr->kind == TESS_EXPR_MODULE) {
                    const char *mod = obj_expr->as.module;
                    const char *mem = method;
                    /* Resolve the alias before the native whitelist check. */
                    const char *resolved = module_resolve(gen, mod);
                    if (resolved != NULL) mod = resolved;
                    char fn[128];
                    if (mod && (strcmp(mod, "c") == 0 || strcmp(mod, "libc") == 0 ||
                                strcmp(mod, "std") == 0 || strcmp(mod, "math") == 0)) {
                        if (mem == NULL || strlen(mem) >= sizeof fn) {
                            gen->failed = true;
                            break;
                        }
                        if (strcmp(mod, "math") == 0) {
                            if (!c99_is_math_function(mem)) {
                                gen->failed = true;
                                break;
                            }
                            snprintf(fn, sizeof fn, "%s", c99_math_c_name(mem));
                        } else {
                            snprintf(fn, sizeof fn, "%s", mem);
                        }
                    } else {
                        const char *target = module_resolve(gen, mod);
                        if (!target) { gen->failed = true; break; }
                        if (snprintf(fn, sizeof fn, "%s_%s", target, mem) >=
                            (int)sizeof fn) { gen->failed = true; break; }
                    }
                    append_str(gen, fn);
                    append_str(gen, "(");
                    for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                        if (i > 0) append_str(gen, ", ");
                        if (expr->as.call.args[i]) c99_codegen_expr(gen, expr->as.call.args[i]);
                        else append_str(gen, "NULL");
                    }
                    append_str(gen, ")");
                    break;
                }
                if (obj_expr && obj_expr->kind == TESS_EXPR_IDENT) {
                    const char *target = module_resolve(gen, obj_expr->as.ident);
                    if (target != NULL) {
                        if (strcmp(target, "c") == 0 || strcmp(target, "libc") == 0 ||
                            strcmp(target, "std") == 0 || strcmp(target, "math") == 0) {
                            if (strcmp(target, "math") == 0) {
                                if (!c99_is_math_function(method)) {
                                    gen->failed = true;
                                    append_str(gen, "/* UNKNOWN_MATH_FN */");
                                    break;
                                }
                                append_str(gen, c99_math_c_name(method));
                            } else {
                                append_str(gen, method);
                            }
                        } else {
                            append_ident(gen, target);
                            append_str(gen, "_");
                            append_ident(gen, method);
                        }
                        append_str(gen, "(");
                        for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                            if (i) append_str(gen, ", ");
                            c99_codegen_expr(gen, expr->as.call.args[i]);
                        }
                        append_str(gen, ")");
                        break;
                    }
                }
                /* Builtin string methods: s.method(args) -> terra_str_*. */
                if (obj_expr && method != NULL &&
                    expr_is_string_like(gen, obj_expr)) {
                    const c99_str_method *sm = c99_str_method_lookup(method);
                    if (sm != NULL) {
                        if (gen->freestanding) {
                            /* The string helpers need malloc/str*; the
                             * freestanding object mode has no hosted runtime. */
                            gen->failed = true;
                            append_str(gen, "/* FREESTANDING_UNSUPPORTED */");
                            break;
                        }
                        gen->runtime_used |= sm->flag;
                        if (sm->flag == RT_STR_AT) gen->runtime_used |= RT_PANIC;
                        append_str(gen, sm->helper);
                        append_str(gen, "(");
                        c99_codegen_expr(gen, obj_expr);
                        for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                            append_str(gen, ", ");
                            if (expr->as.call.args[i]) {
                                c99_codegen_expr(gen, expr->as.call.args[i]);
                            } else {
                                append_str(gen, "NULL");
                            }
                        }
                        append_str(gen, ")");
                        break;
                    }
                }
                const char *cls = expr_class(gen, obj_expr);
                if (!cls) {
                    gen->failed = true;
                    append_str(gen, "/* UNSUPPORTED_CALL */");
                    break;
                }
                if (cls) {
                    bool static_call = obj_expr != NULL &&
                                       obj_expr->kind == TESS_EXPR_IDENT &&
                                       is_class_name(gen, obj_expr->as.ident);
                    append_ident(gen, cls);
                    append_str(gen, "_");
                    append_ident(gen, method);
                    append_str(gen, "(");
                    if (static_call) {
                        /* No instance was created; pass a NULL receiver. */
                        append_str(gen, "NULL");
                    } else if (obj_expr) {
                        append_class_receiver(gen, cls, obj_expr);
                    }
                    for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                        append_str(gen, ", ");
                        if (expr->as.call.args[i])
                            c99_codegen_assignment_value(gen,
                                method_param_type_name(gen, cls, method, i),
                                expr->as.call.args[i]);
                        else append_str(gen, "NULL");
                    }
                    append_str(gen, ")");
                    break;
                }
            }
            
            const char *call_name = NULL;
            if (expr->as.call.callee && expr->as.call.callee->kind == TESS_EXPR_IDENT) {
                call_name = expr->as.call.callee->as.ident;
            }
            tess_expr *arg0 = expr->as.call.arg_count == 1
                                  ? expr->as.call.args[0]
                                  : NULL;

            if (!expr->as.call.callee) {
                gen->failed = true;
                append_str(gen, "/* UNSUPPORTED_CALL */");
            } else if (call_name != NULL && strcmp(call_name, "spawn") == 0) {
                /* spawn(worker, args...): start `worker(args...)` on a new
                 * thread. Class arguments are retained for the thread and
                 * released by the generated drop function after the call. */
                int id = expr->as.call.spawn_id;
                tess_stmt *worker = expr->as.call.arg_count > 0 &&
                                    expr->as.call.args[0] != NULL &&
                                    expr->as.call.args[0]->kind == TESS_EXPR_IDENT
                    ? find_fn_decl(gen, expr->as.call.args[0]->as.ident) : NULL;
                if (id <= 0 || worker == NULL) {
                    gen->failed = true;
                    break;
                }
                gen->uses_spawn = true;
                gen->threaded = true;
                append_fprintf(gen,
                    "terra_spawn(__terra_spawn_wrap_%d, __terra_spawn_drop_%d, &(__terra_spawn_args_%d){",
                    id, id, id);
                if (expr->as.call.arg_count <= 1) {
                    append_str(gen, "0");
                }
                for (size_t i = 1; i < expr->as.call.arg_count; i++) {
                    if (i > 1) append_str(gen, ", ");
                    append_fprintf(gen, ".a%zu = ", i - 1);
                    const char *ptype =
                        i - 1 < worker->as.fn.param_count
                            ? worker->as.fn.params[i - 1].type : NULL;
                    bool owns_class = ptype != NULL &&
                        is_class_name(gen, ptype);
                    if (owns_class) append_str(gen, "terra_rc_retain(");
                    c99_codegen_assignment_value(gen, ptype,
                                                 expr->as.call.args[i]);
                    if (owns_class) append_str(gen, ")");
                }
                append_fprintf(gen, "}, sizeof(__terra_spawn_args_%d))", id);
                break;
            } else if (async_fn_of_call(gen, expr) != NULL) {
                /* Calling an async function starts a task on a thread. */
                int id = expr->as.call.spawn_id;
                if (id <= 0) {
                    gen->failed = true;
                    break;
                }
                gen->uses_spawn = true;
                gen->threaded = true;
                append_fprintf(gen,
                    "terra_task_start(__terra_spawn_wrap_%d, __terra_spawn_drop_%d, &(__terra_spawn_args_%d){",
                    id, id, id);
                if (expr->as.call.arg_count == 0) append_str(gen, "0");
                for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                    if (i > 0) append_str(gen, ", ");
                    append_fprintf(gen, ".a%zu = ", i);
                    const char *ptype =
                        i < async_fn_of_call(gen, expr)->as.fn.param_count
                            ? async_fn_of_call(gen, expr)->as.fn.params[i].type
                            : NULL;
                    bool owns_class = ptype != NULL &&
                        is_class_name(gen, ptype);
                    if (owns_class) append_str(gen, "terra_rc_retain(");
                    c99_codegen_assignment_value(gen, ptype,
                                                 expr->as.call.args[i]);
                    if (owns_class) append_str(gen, ")");
                }
                append_fprintf(gen, "}, sizeof(__terra_spawn_args_%d))", id);
                break;
            } else if (call_name != NULL && strcmp(call_name, "wait") == 0 &&
                       expr->as.call.arg_count == 1) {
                append_str(gen, "terra_join(");
                c99_codegen_expr(gen, expr->as.call.args[0]);
                append_str(gen, ")");
                break;
            } else if (call_name != NULL &&
                       (strcmp(call_name, "put") == 0 ||
                        strcmp(call_name, "print") == 0 ||
                        strcmp(call_name, "putln") == 0)) {
                /* `put` is variadic: print every argument in order. Each
                 * argument dispatches by type to put_int / put_float /
                 * put_str; string literals keep their byte length so
                 * embedded NULs survive. Several arguments become one
                 * comma expression. */
                if (expr->as.call.arg_count == 0) {
                    append_str(gen, "((void)0)");
                    break;
                }
                if (expr->as.call.arg_count > 1) append_str(gen, "(");
                for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                    tess_expr *arg = expr->as.call.args[i];
                    if (i > 0) append_str(gen, ", ");
                    if (arg == NULL) { append_str(gen, "0"); continue; }
                    if (arg->kind == TESS_EXPR_STRING) {
                        gen->runtime_used |= RT_PUT_LEN;
                        append_str(gen, "put_len(");
                        append_c_string_literal(gen, arg->as.string.data,
                                                arg->as.string.len);
                        char lenbuf[32];
                        snprintf(lenbuf, sizeof lenbuf, "%zu",
                                 arg->as.string.len);
                        append_str(gen, ", ");
                        append_str(gen, lenbuf);
                        append_str(gen, ")");
                        continue;
                    }
                    if (expr_is_string_like(gen, arg) || expr_is_null(gen, arg)) {
                        gen->runtime_used |= RT_PUT_STR;
                        append_str(gen, "put_str(");
                    } else if (expr_is_float_like(gen, arg)) {
                        gen->runtime_used |= RT_PUT_FLOAT;
                        append_str(gen, "put_float(");
                    } else {
                        gen->runtime_used |= RT_PUT_INT;
                        append_str(gen, "put_int(");
                    }
                    c99_codegen_expr(gen, arg);
                    append_str(gen, ")");
                }
                if (expr->as.call.arg_count > 1) append_str(gen, ")");
                break;
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "str") == 0) {
                if (expr_is_string_like(gen, arg0)) {
                    c99_codegen_expr(gen, arg0);
                    break;
                }
                if (expr_is_float_like(gen, arg0)) {
                    gen->runtime_used |= RT_STR_FLOAT;
                    append_str(gen, "terra_str_float");
                } else {
                    gen->runtime_used |= RT_STR_INT;
                    append_str(gen, "terra_str_int");
                }
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "int") == 0) {
                if (expr_is_string_like(gen, arg0)) {
                    gen->runtime_used |= RT_INT_STR;
                    append_str(gen, "terra_int_from_str");
                } else if (expr_is_float_like(gen, arg0)) {
                    if (gen->safe) {
                        append_str(gen, "terra_checked_float_narrow((double)(");
                        c99_codegen_expr(gen, arg0);
                        append_str(gen, "), LLONG_MIN, LLONG_MAX)");
                        break;
                    }
                    gen->runtime_used |= RT_INT_FLOAT;
                    append_str(gen, "terra_int_from_float");
                } else {
                    c99_codegen_expr(gen, arg0);
                    break;
                }
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "float") == 0) {
                if (expr_is_string_like(gen, arg0)) {
                    gen->runtime_used |= RT_FLOAT_STR;
                    append_str(gen, "terra_float_from_str");
                } else if (expr_is_float_like(gen, arg0)) {
                    c99_codegen_expr(gen, arg0);
                    break;
                } else {
                    gen->runtime_used |= RT_FLOAT_INT;
                    append_str(gen, "terra_float_from_int");
                }
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "len") == 0 &&
                       slice_object_element_type(gen, arg0) != NULL) {
                append_str(gen, "("); c99_codegen_expr(gen, arg0);
                append_str(gen, ").len");
                break;
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "len") == 0 &&
                       object_is_fixed_array(gen, arg0)) {
                append_array_length(gen, arg0);
                break;
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "len") == 0) {
                gen->runtime_used |= RT_LEN;
                append_str(gen, "terra_len");
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "assert") == 0) {
                gen->runtime_used |= RT_ASSERT;
                append_str(gen, "terra_assert");
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "secure_zero") == 0) {
                gen->runtime_used |= RT_SECURE_ZERO;
                append_str(gen, "terra_secure_zero");
            } else if (call_name != NULL && expr->as.call.arg_count == 0 &&
                       strcmp(call_name, "input") == 0) {
                gen->runtime_used |= RT_INPUT;
                append_str(gen, "terra_input()");
                break;
            } else if (call_name != NULL &&
                       strcmp(call_name, "join") == 0 &&
                       expr->as.call.arg_count == 2) {
                if (gen->freestanding) {
                    gen->failed = true;
                    append_str(gen, "/* FREESTANDING_UNSUPPORTED */");
                    break;
                }
                gen->runtime_used |= RT_STR_JOIN;
                tess_expr *join_arg = expr->as.call.args[0];
                const char *join_arg_type =
                    join_arg != NULL ? expr_type_name(gen, join_arg) : NULL;
                if (join_arg_type != NULL &&
                    strcmp(join_arg_type, "terra_slice") == 0) {
                    append_str(gen, "terra_str_join(");
                    c99_codegen_expr(gen, join_arg);
                    append_str(gen, ", ");
                    c99_codegen_expr(gen, expr->as.call.args[1]);
                    append_str(gen, ")");
                    break;
                }
                /* A plain string array decays to a bare pointer at the call
                 * boundary; wrap it with its compile-time length so the
                 * helper receives a fully formed terra_slice. */
                append_str(gen,
                           "terra_str_join((terra_slice){ .data = (void*)(");
                c99_codegen_expr(gen, join_arg);
                append_str(gen, "), .len = (size_t)(");
                append_sequence_length(gen, join_arg);
                append_str(gen, ") }, ");
                c99_codegen_expr(gen, expr->as.call.args[1]);
                append_str(gen, ")");
                break;
            } else if (call_name != NULL &&
                       (strcmp(call_name, "int_from_str") == 0 ||
                        strcmp(call_name, "float_from_str") == 0) &&
                       expr->as.call.arg_count == 2) {
                if (gen->freestanding) {
                    gen->failed = true;
                    append_str(gen, "/* FREESTANDING_UNSUPPORTED */");
                    break;
                }
                if (strcmp(call_name, "int_from_str") == 0) {
                    gen->runtime_used |= RT_INT_TRY_STR;
                    append_str(gen, "terra_int_try_from_str");
                } else {
                    gen->runtime_used |= RT_FLOAT_TRY_STR;
                    append_str(gen, "terra_float_try_from_str");
                }
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "weak") == 0) {
                /* A weak reference is a plain pointer that owns nothing. */
                c99_codegen_expr(gen, arg0);
                break;
            } else if (call_name != NULL && arg0 != NULL &&
                       strcmp(call_name, "strong") == 0) {
                /* Borrow through a weak reference: NULL once it is gone. The
                 * destination retains it if it takes ownership. */
                append_str(gen, "terra_weak_borrow");
            } else if (call_name != NULL && strcmp(call_name, "channel") == 0 &&
                       expr->as.call.arg_count == 1) {
                append_str(gen, "terra_channel_new((size_t)(");
                c99_codegen_expr(gen, expr->as.call.args[0]);
                append_str(gen, "))");
                break;
            } else if (call_name != NULL && expr->as.call.arg_count == 0 &&
                       strcmp(call_name, "collect") == 0) {
                append_str(gen, "terra_collect_cycles()");
                break;
            } else {
                c99_codegen_expr(gen, expr->as.call.callee);
            }
            append_str(gen, "(");
            for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                if (i > 0) append_str(gen, ", ");
                if (expr->as.call.args[i]) {
                    c99_codegen_assignment_value(gen,
                        call_arg_type_name(gen, expr->as.call.callee, i),
                        expr->as.call.args[i]);
                } else {
                    append_str(gen, "NULL");
                }
            }
            append_str(gen, ")");
            break;
        }
        case TESS_EXPR_BINARY: {
            bool lhs_str = expr_is_string_like(gen, expr->as.binary.lhs);
            bool rhs_str = expr_is_string_like(gen, expr->as.binary.rhs);
            if (expr->as.binary.op == TESS_BIN_ADD && lhs_str && rhs_str) {
                gen->runtime_used |= RT_CONCAT;
                append_str(gen, "concat(");
                c99_codegen_expr(gen, expr->as.binary.lhs);
                append_str(gen, ", ");
                c99_codegen_expr(gen, expr->as.binary.rhs);
                append_str(gen, ")");
                break;
            }
            /* String-typed operands compare by content, not by address. */
            if (expr->as.binary.op >= TESS_BIN_EQ &&
                expr->as.binary.op <= TESS_BIN_GE && lhs_str && rhs_str) {
                const char *tail =
                    expr->as.binary.op == TESS_BIN_EQ ? "== 0)" :
                    expr->as.binary.op == TESS_BIN_NE ? "!= 0)" :
                    expr->as.binary.op == TESS_BIN_LT ? "< 0)" :
                    expr->as.binary.op == TESS_BIN_LE ? "<= 0)" :
                    expr->as.binary.op == TESS_BIN_GT ? "> 0)" : ">= 0)";
                append_str(gen, "(strcmp(");
                c99_codegen_expr(gen, expr->as.binary.lhs);
                append_str(gen, ", ");
                c99_codegen_expr(gen, expr->as.binary.rhs);
                append_fprintf(gen, ") %s", tail);
                break;
            }
            /* Safe mode: plain integer arithmetic goes through checked
             * helpers that panic on overflow and division by zero. Pointer
             * arithmetic and float math stay on raw C operators. */
            bool checked_arith = false;
            const char *signed_min = NULL, *signed_max = NULL;
            bool bounded_signed = false;
            if (gen->safe &&
                expr->as.binary.op >= TESS_BIN_ADD &&
                expr->as.binary.op <= TESS_BIN_SHR &&
                !lhs_str && !rhs_str) {
                const char *tn = expr_type_name(gen, expr);
                const char *ln = expr_type_name(gen, expr->as.binary.lhs);
                const char *rn = expr_type_name(gen, expr->as.binary.rhs);
                bounded_signed = narrow_signed_bounds(
                    tn, &signed_min, &signed_max);
                checked_arith = tn != NULL &&
                    (bounded_signed || strcmp(tn, "long long") == 0 ||
                     strcmp(tn, "int64_t") == 0 ||
                     strcmp(tn, "unsigned long long") == 0 ||
                     strcmp(tn, "uint64_t") == 0) &&
                    ln != NULL && rn != NULL &&
                    strchr(ln, '*') == NULL && strchr(rn, '*') == NULL;
            }
            if (checked_arith) {
                static const char *const signed_checked_ops[] = {
                    "terra_checked_add", "terra_checked_sub",
                    "terra_checked_mul", "terra_checked_div",
                    "terra_checked_mod", "terra_checked_shl",
                    "terra_checked_shr"
                };
                static const char *const unsigned_checked_ops[] = {
                    "terra_checked_uadd", "terra_checked_usub",
                    "terra_checked_umul", "terra_checked_udiv",
                    "terra_checked_umod", "terra_checked_ushl",
                    "terra_checked_ushr"
                };
                bool unsigned_op = expr_is_unsigned_integer(gen, expr);
                if (!unsigned_op && bounded_signed)
                    append_str(gen, "terra_checked_narrow(");
                if (!unsigned_op && bounded_signed &&
                    expr->as.binary.op == TESS_BIN_DIV)
                    append_str(gen, "terra_checked_div_narrow");
                else if (!unsigned_op && bounded_signed &&
                         expr->as.binary.op == TESS_BIN_MOD)
                    append_str(gen, "terra_checked_mod_narrow");
                else
                    append_str(gen, unsigned_op
                        ? unsigned_checked_ops[expr->as.binary.op - TESS_BIN_ADD]
                        : signed_checked_ops[expr->as.binary.op - TESS_BIN_ADD]);
                append_str(gen, "(");
                c99_codegen_expr(gen, expr->as.binary.lhs);
                append_str(gen, ", ");
                bool shift_op = expr->as.binary.op == TESS_BIN_SHL ||
                                expr->as.binary.op == TESS_BIN_SHR;
                if (shift_op) {
                    const char *lhs_type = expr_unsigned_type_name(
                        gen, expr->as.binary.lhs);
                    if (lhs_type == NULL)
                        lhs_type = expr_type_name(gen, expr->as.binary.lhs);
                    bool unsigned_shift_count = expr_is_unsigned_integer(
                        gen, expr->as.binary.rhs);
                    append_str(gen, unsigned_shift_count
                        ? "terra_checked_ushift_count((unsigned long long)("
                        : "terra_checked_shift_count((long long)(");
                    c99_codegen_expr(gen, expr->as.binary.rhs);
                    append_fprintf(gen, "), (unsigned)(sizeof(%s) * CHAR_BIT))",
                                   tess_type_to_c(lhs_type));
                } else {
                    c99_codegen_expr(gen, expr->as.binary.rhs);
                }
                if (unsigned_op) {
                    append_str(gen, ", ");
                    append_str(gen, expr_unsigned_max(gen, expr));
                } else if (bounded_signed &&
                           (expr->as.binary.op == TESS_BIN_DIV ||
                            expr->as.binary.op == TESS_BIN_MOD)) {
                    append_fprintf(gen, ", %s", signed_min);
                }
                append_str(gen, ")");
                if (!unsigned_op && bounded_signed)
                    append_fprintf(gen, ", %s, %s)", signed_min, signed_max);
                break;
            }
            /* Parenthesize the whole binary expression: the AST groups by
             * Terra precedence, which is not always C precedence once a
             * lower-precedence child sits under a higher-precedence parent
             * (e.g. `a / (b + c)`). */
            append_str(gen, "(");
            c99_codegen_expr(gen, expr->as.binary.lhs);
            append_binary_op(gen, expr->as.binary.op);
            c99_codegen_expr(gen, expr->as.binary.rhs);
            append_str(gen, ")");
            break;
        }
        case TESS_EXPR_UNARY: {
            if (expr->as.unary.op == TESS_UN_AWAIT) {
                const char *element = await_element_type(
                    gen, expr->as.unary.operand);
                if (element == NULL) {
                    gen->failed = true;
                    break;
                }
                if (strcmp(element, "null") == 0) {
                    append_str(gen, "terra_task_wait(");
                    c99_codegen_expr(gen, expr->as.unary.operand);
                    append_str(gen, ")");
                } else {
                    append_str(gen, "TERRA_AWAIT(");
                    c99_codegen_expr(gen, expr->as.unary.operand);
                    append_str(gen, ", ");
                    append_return_type(gen, element);
                    append_str(gen, ")");
                }
                break;
            }
            if (gen->safe && expr->as.unary.op == TESS_UN_NEG &&
                expr_is_unsigned_integer(gen, expr->as.unary.operand)) {
                append_str(gen, "terra_checked_uneg((unsigned long long)(");
                c99_codegen_expr(gen, expr->as.unary.operand);
                append_str(gen, "), ");
                append_str(gen, expr_unsigned_max(
                    gen, expr->as.unary.operand));
                append_str(gen, ")");
                break;
            }
            if (gen->safe && expr->as.unary.op == TESS_UN_NEG) {
                const char *operand_type =
                    expr_type_name(gen, expr->as.unary.operand);
                const char *min_value = NULL, *max_value = NULL;
                if (narrow_signed_bounds(operand_type, &min_value, &max_value)) {
                    append_str(gen, "terra_checked_narrow(terra_checked_neg((long long)(");
                    c99_codegen_expr(gen, expr->as.unary.operand);
                    append_fprintf(gen, ")), %s, %s)", min_value, max_value);
                    break;
                }
                if (operand_type != NULL &&
                    (strcmp(operand_type, "long long") == 0 ||
                     strcmp(operand_type, "unsigned long long") == 0)) {
                    append_str(gen, "terra_checked_neg((long long)(");
                    c99_codegen_expr(gen, expr->as.unary.operand);
                    append_str(gen, "))");
                    break;
                }
            }
            switch (expr->as.unary.op) {
                case TESS_UN_NEG: append_str(gen, "-("); break;
                case TESS_UN_POS: append_str(gen, "+("); break;
                case TESS_UN_NOT: append_str(gen, "!("); break;
                case TESS_UN_BIT_NOT: append_str(gen, "~("); break;
                case TESS_UN_ADDRESS: append_str(gen, "(&("); break;
                case TESS_UN_DEREFERENCE: append_str(gen, "(*("); break;
                case TESS_UN_AWAIT: break; /* handled above */
            }
            c99_codegen_expr(gen, expr->as.unary.operand);
            append_str(gen, (expr->as.unary.op == TESS_UN_ADDRESS || expr->as.unary.op == TESS_UN_DEREFERENCE) ? "))" : ")");
            break;
        }
        case TESS_EXPR_MODULE: {
            gen->failed = true;
            break;
        }
        case TESS_EXPR_TERNARY: {
            append_str(gen, "(");
            c99_codegen_expr(gen, expr->as.ternary.cond);
            append_str(gen, " ? ");
            if (expr->as.ternary.then_expr) c99_codegen_expr(gen, expr->as.ternary.then_expr);
            else append_str(gen, "0");
            append_str(gen, " : ");
            c99_codegen_expr(gen, expr->as.ternary.else_expr);
            append_str(gen, ")");
            break;
        }
        default: {
            gen->failed = true;
            append_str(gen, "/* UNSUPPORTED_EXPR */");
            break;
        }
    }
}

static void c99_codegen_stmt(c99_codegen *gen, tess_stmt *stmt);

/* Condition of `if`/`while`: binary and ternary expressions already carry
 * their own parentheses, so wrapping them again would produce `if ((a == b))`
 * and trip -Wparentheses-equality. */
static void append_condition(c99_codegen *gen, tess_expr *cond) {
    bool wrapped = cond != NULL &&
        (cond->kind == TESS_EXPR_BINARY || cond->kind == TESS_EXPR_TERNARY);
    if (!wrapped) append_str(gen, "(");
    c99_codegen_expr(gen, cond);
    if (!wrapped) append_str(gen, ")");
}

/* Emit a statement used as a loop/branch body. A block body is emitted inline
 * because the surrounding `if`/`while` already printed the braces. */
static void c99_codegen_body(c99_codegen *gen, tess_stmt *body) {
    if (body == NULL) return;
    tess_stmt *saved_scope = gen->current_scope_body;
    if (body->kind == TESS_STMT_BLOCK) {
        gen->current_scope_body = body;
        for (size_t i = 0; i < body->as.block.count; i++) {
            c99_codegen_stmt(gen, body->as.block.items[i]);
        }
    } else {
        c99_codegen_stmt(gen, body);
    }
    gen->current_scope_body = saved_scope;
}

static void c99_codegen_array_initializer(c99_codegen *gen, tess_expr *expr) {
    if (expr == NULL || expr->kind != TESS_EXPR_ARRAY) {
        c99_codegen_expr(gen, expr);
        return;
    }
    append_str(gen, "{");
    for (size_t i = 0; i < expr->as.array.count; i++) {
        if (i) append_str(gen, ", ");
        c99_codegen_array_initializer(gen, expr->as.array.items[i]);
    }
    append_str(gen, "}");
}

static void c99_codegen_typed_array_initializer(c99_codegen *gen,
                                                tess_expr *expr,
                                                const char *array_type) {
    if (expr == NULL || expr->kind != TESS_EXPR_ARRAY) {
        c99_codegen_assignment_value(gen, array_type, expr);
        return;
    }
    const char *open = array_type != NULL ? strchr(array_type, '[') : NULL;
    const char *close = open != NULL ? strchr(open, ']') : NULL;
    if (open == NULL || close == NULL) {
        c99_codegen_array_initializer(gen, expr);
        return;
    }
    size_t prefix_len = (size_t)(open - array_type);
    size_t suffix_len = strlen(close + 1);
    char element_type[256];
    if (prefix_len + suffix_len >= sizeof element_type) {
        gen->failed = true;
        append_str(gen, "{0}");
        return;
    }
    memcpy(element_type, array_type, prefix_len);
    memcpy(element_type + prefix_len, close + 1, suffix_len + 1);

    append_str(gen, "{");
    for (size_t i = 0; i < expr->as.array.count; i++) {
        if (i) append_str(gen, ", ");
        tess_expr *item = expr->as.array.items[i];
        if (item != NULL && item->kind == TESS_EXPR_ARRAY &&
            strchr(element_type, '[') != NULL)
            c99_codegen_typed_array_initializer(gen, item, element_type);
        else
            c99_codegen_assignment_value(gen, element_type, item);
    }
    append_str(gen, "}");
}

static bool array_is_integer_convertible(c99_codegen *gen, tess_expr *expr) {
    if (expr == NULL || expr->kind != TESS_EXPR_ARRAY) return false;
    for (size_t i = 0; i < expr->as.array.count; i++) {
        tess_expr *item = expr->as.array.items[i];
        if (item == NULL || expr_is_float_like(gen, item) ||
            expr_is_string_like(gen, item)) return false;
        const char *type = expr_type_name(gen, item);
        if (type != NULL && strcmp(type, "bool") == 0) continue;
        if (expr_is_unsigned_integer(gen, item) ||
            signed_integer_rank(type) != 0) continue;
        return false;
    }
    return true;
}

/**
 * @brief Generate C99 code for a statement
 */
static void c99_codegen_stmt(c99_codegen *gen, tess_stmt *stmt) {
    if (!gen || !stmt) return;
    
    switch (stmt->kind) {
        case TESS_STMT_EMPTY:
            break;
            
        case TESS_STMT_CLASS:
            // Already handled in generate_classes
            break;
        case TESS_STMT_RECORD:
            /* Emitted in the type prelude. */
            break;
            
        case TESS_STMT_EXPR: {
            append_indent(gen);
            c99_codegen_expr(gen, stmt->as.expr);
            append_str(gen, ";\n");
            break;
        }
        
        case TESS_STMT_ASSIGN: {
            append_indent(gen);
            if (stmt->as.assign.value == NULL &&
                stmt->as.assign.target != NULL &&
                stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                stmt->as.assign.declared_type != NULL) {
                const char *name = stmt->as.assign.target->as.ident;
                const char *dtype = stmt->as.assign.declared_type;
                if (strncmp(dtype, "channel[", 8) == 0) {
                    /* A channel is a runtime object, not a zeroed scalar. */
                    gen->uses_spawn = true; /* pthread runtime */
                    gen->threaded = true;
                    append_str(gen, "void* ");
                    append_ident(gen, name);
                    append_str(gen, " = terra_channel_new(0);\n");
                    mark_declared_var(gen, name);
                    record_var_class(gen, name, dtype);
                    break;
                }
                append_declarator(gen, dtype, name);
                append_str(gen, " = {0};\n");
                mark_declared_var(gen, name);
                if (is_record_name(gen, dtype) || is_class_name(gen, dtype))
                    record_var_class(gen, name, dtype);
                if (strncmp(dtype, "atomic[", 7) == 0)
                    record_var_class(gen, name, dtype);
                else if (strncmp(dtype, "slice[", 6) == 0)
                    record_var_element(gen, name, "terra_slice",
                                       slice_element_decl_type(dtype));
                else if (strchr(dtype, '[') != NULL)
                    record_var_element(gen, name, "fixedarray", dtype);
                else if (strchr(dtype, '*') != NULL)
                    record_var_element(gen, name, "ptr", dtype);
                break;
            }
            if (stmt->as.assign.compound &&
                stmt->as.assign.target != NULL &&
                stmt->as.assign.value != NULL) {
                if (gen->safe ||
                    (stmt->as.assign.compound_op == TESS_BIN_ADD &&
                     (expr_is_string_like(gen, stmt->as.assign.target) ||
                      expr_is_string_like(gen, stmt->as.assign.value)))) {
                    /* Lower to `target = op(target, value)`: safe mode needs
                     * the checked helpers, and strings cannot use C `+=`. */
                    tess_expr *target = stmt->as.assign.target;
                    const char *target_type = NULL;
                    if (target->kind == TESS_EXPR_IDENT) {
                        target_type = get_var_class(gen, target->as.ident);
                        if (target_type == NULL && gen->current_class != NULL) {
                            tess_field *field = find_field(
                                find_class(gen, gen->current_class),
                                target->as.ident);
                            if (field != NULL) target_type = field->type;
                        }
                    } else if (target->kind == TESS_EXPR_MEMBER) {
                        target_type = member_field_type(gen, target);
                    } else if (target->kind == TESS_EXPR_INDEX) {
                        target_type = expr_element_type(gen,
                                                        target->as.index.object);
                    }
                    /* `a[i()] += v` must evaluate the target once. Take its
                     * address into a temporary, read the old value through
                     * it, and store the checked result back through it. */
                    if (target->kind == TESS_EXPR_MEMBER ||
                        target->kind == TESS_EXPR_INDEX) {
                        unsigned long id = gen->temp_counter++;
                        const char *slot_type = target_type != NULL
                            ? tess_type_to_c(target_type)
                            : expr_type_name(gen, target);
                        if (slot_type == NULL || strcmp(slot_type, "void") == 0)
                            slot_type = "int64_t";
                        char old_name[64];
                        snprintf(old_name, sizeof old_name,
                                 "__terra_old_%lu", id);
                        append_str(gen, "{\n");
                        gen->indent_level++;
                        append_indent(gen);
                        append_fprintf(gen, "%s* __terra_slot_%lu = &(",
                                       slot_type, id);
                        c99_codegen_expr(gen, target);
                        append_str(gen, ");\n");
                        append_indent(gen);
                        append_fprintf(gen,
                                       "%s %s = *__terra_slot_%lu;\n",
                                       slot_type, old_name, id);
                        record_var_class(gen, old_name,
                                         target_type != NULL ? target_type
                                                             : slot_type);
                        append_indent(gen);
                        append_fprintf(gen, "*__terra_slot_%lu = ", id);
                        tess_expr bin = {0};
                        tess_expr old_ref = {0};
                        old_ref.kind = TESS_EXPR_IDENT;
                        old_ref.as.ident = old_name;
                        bin.kind = TESS_EXPR_BINARY;
                        bin.start = target->start;
                        bin.end = stmt->as.assign.value->end;
                        bin.as.binary.op =
                            (tess_binary_op)stmt->as.assign.compound_op;
                        bin.as.binary.lhs = &old_ref;
                        bin.as.binary.rhs = stmt->as.assign.value;
                        c99_codegen_assignment_value(gen, target_type, &bin);
                        append_str(gen, ";\n");
                        forget_var_class(gen, old_name);
                        gen->indent_level--;
                        append_indent(gen);
                        append_str(gen, "}\n");
                        break;
                    }
                    c99_codegen_expr(gen, target);
                    append_str(gen, " = ");
                    tess_expr bin = {0};
                    bin.kind = TESS_EXPR_BINARY;
                    bin.start = target->start;
                    bin.end = stmt->as.assign.value->end;
                    bin.as.binary.op = (tess_binary_op)stmt->as.assign.compound_op;
                    bin.as.binary.lhs = target;
                    bin.as.binary.rhs = stmt->as.assign.value;
                    c99_codegen_assignment_value(gen, target_type, &bin);
                } else {
                    c99_codegen_expr(gen, stmt->as.assign.target);
                    switch (stmt->as.assign.compound_op) {
                        case TESS_BIN_ADD: append_str(gen, " += "); break;
                        case TESS_BIN_SUB: append_str(gen, " -= "); break;
                        case TESS_BIN_MUL: append_str(gen, " *= "); break;
                        case TESS_BIN_DIV: append_str(gen, " /= "); break;
                        case TESS_BIN_MOD: append_str(gen, " %= "); break;
                        default: append_str(gen, " = "); break;
                    }
                    c99_codegen_expr(gen, stmt->as.assign.value);
                }
                append_str(gen, ";\n");
                break;
            }
            if (stmt->as.assign.target && stmt->as.assign.value) {
                const char *target_type = stmt->as.assign.declared_type;
                if (target_type == NULL &&
                    stmt->as.assign.target->kind == TESS_EXPR_IDENT)
                    target_type = get_var_class(
                        gen, stmt->as.assign.target->as.ident);
                if (target_type == NULL &&
                    stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    gen->current_class != NULL) {
                    tess_field *field = find_field(
                        find_class(gen, gen->current_class),
                        stmt->as.assign.target->as.ident);
                    if (field != NULL) target_type = field->type;
                }
                if (target_type == NULL &&
                    stmt->as.assign.target->kind == TESS_EXPR_MEMBER)
                    target_type = member_field_type(gen,
                                                    stmt->as.assign.target);
                if (target_type == NULL &&
                    stmt->as.assign.target->kind == TESS_EXPR_INDEX)
                    target_type = expr_element_type(
                        gen, stmt->as.assign.target->as.index.object);
                bool target_emitted = false;
                bool array_initializer = false;
                bool new_local = false;
                const char *declared_class_type = NULL;
                /* Declare new bare variables on first assignment. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT) {
                    const char *name = stmt->as.assign.target->as.ident;
                    /* A first assignment is a declaration; resetting this
                     * set at branch boundaries preserves C block scope. */
                    if (!is_declared_var(gen, name) &&
                        !(gen->current_class && is_field_of_current_class(gen, name))) {
                        new_local = true;
                        const char *class_type = stmt->as.assign.declared_type == NULL
                            ? construction_class(gen, stmt->as.assign.value) : NULL;
                        /* Aliasing a class value (`let b = a;`, `let f = self.box;`)
                         * must declare a pointer, not a struct copy. */
                        if (class_type == NULL &&
                            stmt->as.assign.declared_type == NULL) {
                            const char *value_class = expr_class(
                                gen, stmt->as.assign.value);
                            if (value_class == NULL) {
                                const char *value_c = expr_type_name(
                                    gen, stmt->as.assign.value);
                                if (value_c != NULL &&
                                    is_class_name(gen, value_c))
                                    value_class = value_c;
                            }
                            if (value_class != NULL &&
                                is_class_name(gen, value_class))
                                class_type = value_class;
                        }
                        bool init_call = stmt->as.assign.value != NULL &&
                            stmt->as.assign.value->kind == TESS_EXPR_CALL &&
                            stmt->as.assign.value->as.call.callee != NULL &&
                            stmt->as.assign.value->as.call.callee->kind == TESS_EXPR_MEMBER &&
                            stmt->as.assign.value->as.call.callee->as.member.name != NULL &&
                            strcmp(stmt->as.assign.value->as.call.callee->as.member.name,
                                   "init") == 0;
                        const char *constructed = class_type != NULL
                            ? construction_class(gen, stmt->as.assign.value)
                            : NULL;
                        /* No escape: the object is only read or written
                         * through itself, so its storage can live on the
                         * stack. A runtime check at scope exit aborts if the
                         * analysis was ever wrong. */
                        if (class_type != NULL &&
                            stmt->as.assign.declared_type == NULL &&
                            gen->current_scope_body != NULL &&
                            !gen->freestanding &&
                            constructed != NULL &&
                            strcmp(constructed, class_type) == 0 &&
                            (!init_call ||
                             class_has_method(gen, class_type, "init")) &&
                            !stmt_escapes(gen->current_scope_body, name, stmt)) {
                            unsigned long id = gen->temp_counter++;
                            /* The header and the payload share one aggregate so
                             * the payload keeps its own effective type. */
                            append_fprintf(gen,
                                "struct { TerraAlign __terra_hdr_%lu[(TERRA_RC_OFFSET + sizeof(TerraAlign) - 1) / sizeof(TerraAlign)]; %s value; } __terra_stack_%lu = {0};\n",
                                id, class_type, id);
                            append_indent(gen);
                            append_fprintf(gen, "%s* ", class_type);
                            append_ident(gen, name);
                            append_fprintf(gen,
                                " = &__terra_stack_%lu.value;\n", id);
                            append_indent(gen);
                            append_fprintf(gen,
                                "terra_rc_init_stack((void*)&__terra_stack_%lu, %s_rc_deinit, %s_rc_children);\n",
                                id, class_type, class_type);
                            if (init_call) {
                                append_indent(gen);
                                append_fprintf(gen, "%s_init(", class_type);
                                append_ident(gen, name);
                                for (size_t ai = 0;
                                     ai < stmt->as.assign.value->as.call.arg_count;
                                     ai++) {
                                    append_str(gen, ", ");
                                    c99_codegen_assignment_value(gen,
                                        method_param_type_name(gen, class_type,
                                                               "init", ai),
                                        stmt->as.assign.value->as.call.args[ai]);
                                }
                                append_str(gen, ");\n");
                            }
                            mark_declared_var(gen, name);
                            record_var_class(gen, name, class_type);
                            mark_owned_var(gen, name, class_type);
                            long stack_idx = owned_index(gen, name);
                            if (stack_idx >= 0)
                                gen->owned_stack[stack_idx] = 1;
                            break;
                        }
                        if (class_type != NULL) {
                            append_fprintf(gen, "%s* ", class_type);
                            append_ident(gen, name);
                            target_emitted = true;
                            declared_class_type = class_type;
                            record_var_class(gen, name, class_type);
                        } else {
                            if (stmt->as.assign.value->kind == TESS_EXPR_ARRAY &&
                                stmt->as.assign.declared_type == NULL) {
                                const char *element_c =
                                    array_is_float(gen, stmt->as.assign.value)
                                        ? "double"
                                        : array_is_string(gen, stmt->as.assign.value)
                                              ? "const char*"
                                              : "int64_t";
                                append_fprintf(gen, "%s %s[%zu] ", element_c, name,
                                    stmt->as.assign.value->as.array.count);
                                target_emitted = true;
                                array_initializer = true;
                            }
                            if (stmt->as.assign.value->kind == TESS_EXPR_CALL &&
                                stmt->as.assign.value->as.call.callee) {
                                tess_expr *callee =
                                    stmt->as.assign.value->as.call.callee;
                                const char *ret = NULL;
                                if (callee->kind == TESS_EXPR_IDENT) {
                                    ret = fn_ret_type_name(gen, callee->as.ident);
                                } else if (callee->kind == TESS_EXPR_MEMBER) {
                                    ret = method_ret_type_name(
                                        gen, callee->as.member.object,
                                        callee->as.member.name);
                                }
                                if (is_record_name(gen, ret))
                                    record_var_class(gen, name, ret);
                                if (is_class_name(gen, ret)) {
                                    append_fprintf(gen, "%s* ", ret);
                                    append_ident(gen, name);
                                    target_emitted = true;
                                    record_var_class(gen, name, ret);
                                }
                            }
                            if (target_emitted) {
                                /* Fixed local array declarator emitted above. */
                            } else if (stmt->as.assign.declared_type != NULL) {
                                append_declarator(gen, stmt->as.assign.declared_type, name);
                                target_emitted = true;
                                array_initializer = strchr(stmt->as.assign.declared_type, '[') != NULL &&
                                    stmt->as.assign.value->kind == TESS_EXPR_ARRAY;
                                if (is_record_name(gen, stmt->as.assign.declared_type))
                                    record_var_class(gen, name, stmt->as.assign.declared_type);
                                else if (stmt->as.assign.declared_type != NULL)
                                    record_var_class(gen, name, stmt->as.assign.declared_type);
                            } else {
                                append_fprintf(gen, "%s ", expr_type_name(gen, stmt->as.assign.value));
                                append_ident(gen, name);
                                target_emitted = true;
                            }
                        }
                        mark_declared_var(gen, name);
                    }
                }
                if (target_type == NULL && declared_class_type != NULL)
                    target_type = declared_class_type;
                const char *assigned_record = expr_record_type(
                    gen, stmt->as.assign.value);
                if (assigned_record == NULL && target_type != NULL &&
                    is_record_name(gen, target_type))
                    assigned_record = target_type;
                if (assigned_record != NULL &&
                    !record_needs_rc(gen, assigned_record))
                    assigned_record = NULL;
                /* Overwriting an owned local: keep the old reference until
                 * the new value is stored (so `x = x;` cannot deinit x), then
                 * release it. */
                bool had_owned = false;
                unsigned long prev_id = 0;
                const char *prev_type = NULL;
                bool prev_is_record = false;
                bool target_is_field =
                    stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    gen->current_class != NULL &&
                    is_field_of_current_class(gen,
                        stmt->as.assign.target->as.ident);
                if (!new_local && !target_is_field &&
                    stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    owns_live_reference(gen,
                                        stmt->as.assign.target->as.ident)) {
                    long idx = owned_index(gen,
                                           stmt->as.assign.target->as.ident);
                    if (idx >= 0 && gen->owned_classes[idx] != NULL) {
                        prev_id = gen->temp_counter++;
                        prev_type = gen->owned_classes[idx];
                        prev_is_record = is_record_name(gen, prev_type);
                        append_fprintf(gen,
                                       prev_is_record
                                           ? "%s __terra_prev_%lu = %s;\n"
                                           : "%s* __terra_prev_%lu = %s;\n",
                                       prev_type, prev_id,
                                       stmt->as.assign.target->as.ident);
                        append_indent(gen);
                        had_owned = true;
                    }
                }
                /* Class-typed field or element store: retain the new value,
                 * release the old one, and evaluate the target only once. */
                bool target_is_class = target_type != NULL &&
                    is_class_name(gen, target_type);
                if (!new_local && target_is_class &&
                    (stmt->as.assign.target->kind == TESS_EXPR_MEMBER ||
                     stmt->as.assign.target->kind == TESS_EXPR_INDEX)) {
                    unsigned long id = gen->temp_counter++;
                    bool retain_value = !expr_produces_owned(
                        gen, stmt->as.assign.value);
                    append_str(gen, "{\n");
                    gen->indent_level++;
                    append_indent(gen);
                    append_fprintf(gen, "%s** __terra_slot_%lu = &(",
                                   target_type, id);
                    c99_codegen_expr(gen, stmt->as.assign.target);
                    append_str(gen, ");\n");
                    append_indent(gen);
                    append_fprintf(gen,
                                   "%s* __terra_old_%lu = *__terra_slot_%lu;\n",
                                   target_type, id, id);
                    append_indent(gen);
                    append_fprintf(gen, "*__terra_slot_%lu = ", id);
                    if (retain_value) append_str(gen, "terra_rc_retain(");
                    c99_codegen_assignment_value(gen, target_type,
                                                 stmt->as.assign.value);
                    if (retain_value) append_str(gen, ")");
                    append_str(gen, ";\n");
                    append_indent(gen);
                    append_fprintf(gen, "terra_rc_release(__terra_old_%lu);\n",
                                   id);
                    gen->indent_level--;
                    append_indent(gen);
                    append_str(gen, "}\n");
                    break;
                }
                /* Record field or element store holding class references:
                 * retain the stored copy and release the previous one. */
                if (!new_local && assigned_record != NULL &&
                    (stmt->as.assign.target->kind == TESS_EXPR_MEMBER ||
                     stmt->as.assign.target->kind == TESS_EXPR_INDEX)) {
                    unsigned long id = gen->temp_counter++;
                    bool retain_value = !expr_produces_owned(
                        gen, stmt->as.assign.value);
                    append_str(gen, "{\n");
                    gen->indent_level++;
                    append_indent(gen);
                    append_fprintf(gen, "%s* __terra_slot_%lu = &(",
                                   assigned_record, id);
                    c99_codegen_expr(gen, stmt->as.assign.target);
                    append_str(gen, ");\n");
                    append_indent(gen);
                    append_fprintf(gen,
                                   "%s __terra_old_%lu = *__terra_slot_%lu;\n",
                                   assigned_record, id, id);
                    append_indent(gen);
                    append_fprintf(gen, "*__terra_slot_%lu = ", id);
                    c99_codegen_assignment_value(gen, assigned_record,
                                                 stmt->as.assign.value);
                    append_str(gen, ";\n");
                    if (retain_value) {
                        append_indent(gen);
                        append_fprintf(gen, "%s_rc_retain(__terra_slot_%lu);\n",
                                       assigned_record, id);
                    }
                    append_indent(gen);
                    append_fprintf(gen, "%s_rc_release(&__terra_old_%lu);\n",
                                   assigned_record, id);
                    gen->indent_level--;
                    append_indent(gen);
                    append_str(gen, "}\n");
                    break;
                }
                if (!target_emitted) c99_codegen_expr(gen, stmt->as.assign.target);
                /* Refresh tracked type: a variable can be reassigned with a
                 * different type, so stale entries must not survive. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT) {
                    forget_var_class(gen, stmt->as.assign.target->as.ident);
                    const char *old_min, *old_max;
                    if (narrow_signed_bounds(target_type, &old_min, &old_max) ||
                        is_unsigned_integer_type_name(target_type))
                        record_var_class(gen,
                            stmt->as.assign.target->as.ident, target_type);
                    const char *assigned_c_type = expr_type_name(gen, stmt->as.assign.value);
                    if (!expr_is_string_like(gen, stmt->as.assign.value) &&
                        assigned_c_type != NULL && strchr(assigned_c_type, '*') != NULL)
                        record_var_element(gen, stmt->as.assign.target->as.ident,
                                           "ptr", assigned_c_type);
                    if (stmt->as.assign.value->kind == TESS_EXPR_RECORD_INIT)
                        record_var_class(gen, stmt->as.assign.target->as.ident,
                                         stmt->as.assign.value->as.record_init.type_name);
                    if (is_record_name(gen, stmt->as.assign.declared_type))
                        record_var_class(gen, stmt->as.assign.target->as.ident,
                                         stmt->as.assign.declared_type);
                    else if (stmt->as.assign.declared_type != NULL)
                        record_var_class(gen, stmt->as.assign.target->as.ident,
                                         stmt->as.assign.declared_type);
                    if (stmt->as.assign.declared_type != NULL &&
                        (strncmp(stmt->as.assign.declared_type, "atomic[", 7) == 0 ||
                         strncmp(stmt->as.assign.declared_type, "channel[", 8) == 0))
                        record_var_class(gen, stmt->as.assign.target->as.ident,
                                         stmt->as.assign.declared_type);
                    else if (stmt->as.assign.declared_type != NULL &&
                        strchr(stmt->as.assign.declared_type, '[') != NULL)
                        record_var_element(gen, stmt->as.assign.target->as.ident,
                                           "fixedarray", stmt->as.assign.declared_type);
                    else if (array_initializer)
                        record_var_element(gen, stmt->as.assign.target->as.ident,
                                           "fixedarray",
                                           array_is_float(gen, stmt->as.assign.value)
                                               ? "f64"
                                               : array_is_string(gen, stmt->as.assign.value)
                                                     ? "str"
                                                     : "i64");
                    if (stmt->as.assign.value->kind == TESS_EXPR_SLICE)
                        record_var_element(gen, stmt->as.assign.target->as.ident,
                                           "terra_slice",
                                           expr_element_type(gen, stmt->as.assign.value));
                    if (stmt->as.assign.value->kind == TESS_EXPR_UNARY &&
                        stmt->as.assign.value->as.unary.op == TESS_UN_ADDRESS)
                        record_var_element(gen, stmt->as.assign.target->as.ident,
                                           "ptr",
                                           expr_type_name(gen,
                                               stmt->as.assign.value->as.unary.operand));
                    if (stmt->as.assign.declared_type != NULL &&
                        strchr(stmt->as.assign.declared_type, '*') != NULL)
                        record_var_element(gen, stmt->as.assign.target->as.ident,
                                           "ptr", stmt->as.assign.declared_type);
                }
                /* Track string variables for concat handling. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_STRING) {
                    record_var_class(gen, stmt->as.assign.target->as.ident, "str");
                }
                /* String-producing method chains keep the receiver tracked as
                 * a string (let t = s.trim(); t.upper()). */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_CALL &&
                    stmt->as.assign.value->as.call.callee != NULL &&
                    stmt->as.assign.value->as.call.callee->kind == TESS_EXPR_MEMBER &&
                    expr_is_string_like(gen, stmt->as.assign.value)) {
                    record_var_class(gen, stmt->as.assign.target->as.ident, "str");
                }
                /* `split` yields a slice of strings: track the variable as a
                 * string slice so indexing and len() dispatch correctly. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_CALL &&
                    stmt->as.assign.value->as.call.callee != NULL &&
                    stmt->as.assign.value->as.call.callee->kind == TESS_EXPR_MEMBER &&
                    stmt->as.assign.value->as.call.callee->as.member.name != NULL &&
                    strcmp(stmt->as.assign.value->as.call.callee->as.member.name,
                           "split") == 0) {
                    record_var_element(gen, stmt->as.assign.target->as.ident,
                                       "terra_slice", "str");
                }
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_SLICE) {
                    record_var_class(gen, stmt->as.assign.target->as.ident, "terra_slice");
                }
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_BINARY &&
                    stmt->as.assign.value->as.binary.op == TESS_BIN_ADD &&
                    expr_is_string_like(gen, stmt->as.assign.value->as.binary.lhs) &&
                    expr_is_string_like(gen, stmt->as.assign.value->as.binary.rhs)) {
                    record_var_class(gen, stmt->as.assign.target->as.ident, "str");
                }
                /* Record float variables */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_FLOAT) {
                    record_var_class(gen, stmt->as.assign.target->as.ident, "float");
                }
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_BINARY &&
                    expr_is_float_like(gen, stmt->as.assign.value)) {
                    record_var_class(gen, stmt->as.assign.target->as.ident, "float");
                }
                /* Builtins that return a non-int type. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_CALL &&
                    stmt->as.assign.value->as.call.callee &&
                    stmt->as.assign.value->as.call.callee->kind == TESS_EXPR_IDENT) {
                    const char *fn = stmt->as.assign.value->as.call.callee->as.ident;
                    if (strcmp(fn, "str") == 0 || strcmp(fn, "input") == 0 ||
                        strcmp(fn, "join") == 0) {
                        record_var_class(gen, stmt->as.assign.target->as.ident, "str");
                    } else if (strcmp(fn, "float") == 0) {
                        record_var_class(gen, stmt->as.assign.target->as.ident, "float");
                    }
                }
                /* Ternaries and calls typed through declared return types:
                 * `s = f();`, `s = obj.m();`, `s = flag ? "a" : "b";` must
                 * not fall back to `long long`. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_CALL &&
                    stmt->as.assign.value->as.call.callee) {
                    const char *ret = NULL;
                    if (stmt->as.assign.value->as.call.callee->kind == TESS_EXPR_IDENT) {
                        ret = fn_ret_type_name(
                            gen, stmt->as.assign.value->as.call.callee->as.ident);
                    } else if (stmt->as.assign.value->as.call.callee->kind == TESS_EXPR_MEMBER) {
                        ret = method_ret_type_name(
                            gen,
                            stmt->as.assign.value->as.call.callee->as.member.object,
                            stmt->as.assign.value->as.call.callee->as.member.name);
                    }
                    if (ret != NULL) {
                        if (strcmp(ret, "str") == 0 || strcmp(ret, "string") == 0) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, "str");
                        } else if (is_float_type_name(ret)) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, "float");
                        } else if (is_pointer_type_name(ret)) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, "ptr");
                        } else if (is_class_name(gen, ret)) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, ret);
                        } else if (is_record_name(gen, ret)) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, ret);
                        } else if (strcmp(ret, "slice") == 0 ||
                                   strcmp(ret, "terra_slice") == 0 ||
                                   strncmp(ret, "slice[", 6) == 0) {
                            record_var_element(gen,
                                stmt->as.assign.target->as.ident,
                                "terra_slice", slice_element_decl_type(ret));
                        }
                    }
                    if (stmt->as.assign.value->as.call.callee->kind ==
                            TESS_EXPR_IDENT &&
                        fn_returns_opaque_pointer(
                            gen, stmt->as.assign.value->as.call.callee->as.ident)) {
                        record_var_class(gen, stmt->as.assign.target->as.ident,
                                         "ptr");
                    }
                }
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_TERNARY &&
                    expr_is_string_like(gen, stmt->as.assign.value)) {
                    record_var_class(gen, stmt->as.assign.target->as.ident, "str");
                }
                /* A bare method reference (`n = a.get;`) yields the method's
                 * declared return type. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_MEMBER &&
                    stmt->as.assign.value->as.member.object != NULL &&
                    stmt->as.assign.value->as.member.name != NULL) {
                    const char *ret = method_ret_type_name(
                        gen, stmt->as.assign.value->as.member.object,
                        stmt->as.assign.value->as.member.name);
                    if (ret != NULL) {
                        if (strcmp(ret, "str") == 0 || strcmp(ret, "string") == 0) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, "str");
                        } else if (is_float_type_name(ret)) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, "float");
                        } else if (is_pointer_type_name(ret)) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, "ptr");
                        } else if (is_class_name(gen, ret)) {
                            record_var_class(gen, stmt->as.assign.target->as.ident, ret);
                        }
                    }
                }
                /* `weak(x)` / `strong(x)` keep the class of their argument
                 * for member access and method dispatch. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    (expr_is_builtin_call(stmt->as.assign.value, "weak") ||
                     expr_is_builtin_call(stmt->as.assign.value, "strong"))) {
                    const char *kept = expr_type_name(gen,
                                                      stmt->as.assign.value);
                    if (kept != NULL && is_class_name(gen, kept))
                        record_var_class(gen,
                            stmt->as.assign.target->as.ident, kept);
                }
                /* Task handles remember their result type for `await`. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT) {
                    tess_stmt *async_fn = async_fn_of_call(
                        gen, stmt->as.assign.value);
                    if (async_fn != NULL) {
                        char task_type[192];
                        snprintf(task_type, sizeof task_type, "task[%s]",
                                 async_fn->as.fn.ret_type != NULL
                                     ? async_fn->as.fn.ret_type : "null");
                        const char *stable = tess_arena_strndup(
                            &gen->program->arena, task_type,
                            strlen(task_type));
                        if (stable != NULL)
                            record_var_class(gen,
                                stmt->as.assign.target->as.ident, stable);
                    }
                }
                /* Record variable -> class for method dispatch, for both
                 * `Class.new` and `Class.init(...)`. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT) {
                    const char *built = construction_class(gen, stmt->as.assign.value);
                    if (built != NULL) {
                        record_var_class(gen, stmt->as.assign.target->as.ident, built);
                    }
                }
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.value->kind == TESS_EXPR_IDENT) {
                    const char *cls = get_var_class(gen, stmt->as.assign.value->as.ident);
                    if (cls) record_var_class(gen, stmt->as.assign.target->as.ident, cls);
                    const char *element = get_var_element(gen, stmt->as.assign.value->as.ident);
                    if (element != NULL && cls != NULL)
                        record_var_element(gen, stmt->as.assign.target->as.ident, cls, element);
                }
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    stmt->as.assign.declared_type == NULL &&
                    expr_is_unsigned_integer(gen, stmt->as.assign.value)) {
                    const char *unsigned_type = expr_unsigned_type_name(
                        gen, stmt->as.assign.value);
                    record_var_class(gen, stmt->as.assign.target->as.ident,
                                     unsigned_type != NULL
                                         ? unsigned_type : "u64");
                }
                if (gen->safe && new_local && !array_initializer) {
                    append_str(gen, " = {0};\n");
                    append_indent(gen);
                    append_ident(gen, stmt->as.assign.target->as.ident);
                }
                append_str(gen, " = ");
                if (array_initializer || (stmt->as.assign.declared_type != NULL &&
                    stmt->as.assign.value->kind == TESS_EXPR_ARRAY &&
                    strchr(stmt->as.assign.declared_type, '[') != NULL)) {
                    if (stmt->as.assign.declared_type != NULL &&
                        stmt->as.assign.value->kind == TESS_EXPR_ARRAY &&
                        strchr(stmt->as.assign.declared_type, '[') != NULL)
                        c99_codegen_typed_array_initializer(
                            gen, stmt->as.assign.value,
                            stmt->as.assign.declared_type);
                    else if (gen->safe && array_is_integer_convertible(
                                 gen, stmt->as.assign.value)) {
                        char inferred_array_type[64];
                        snprintf(inferred_array_type, sizeof inferred_array_type,
                                 "i64[%zu]",
                                 stmt->as.assign.value->as.array.count);
                        c99_codegen_typed_array_initializer(
                            gen, stmt->as.assign.value, inferred_array_type);
                    }
                    else
                        c99_codegen_array_initializer(gen,
                                                      stmt->as.assign.value);
                } else {
                    bool retain_value = target_is_class &&
                        !expr_produces_owned(gen, stmt->as.assign.value) &&
                        !expr_is_builtin_call(stmt->as.assign.value, "weak");
                    if (retain_value) append_str(gen, "terra_rc_retain(");
                    c99_codegen_assignment_value(gen, target_type,
                                                 stmt->as.assign.value);
                    if (retain_value) append_str(gen, ")");
                }
                append_str(gen, ";\n");
                if (had_owned) {
                    append_indent(gen);
                    if (prev_is_record)
                        append_fprintf(gen, "%s_rc_release(&__terra_prev_%lu);\n",
                                       prev_type, prev_id);
                    else
                        append_fprintf(gen, "terra_rc_release(__terra_prev_%lu);\n",
                                       prev_id);
                }
                /* The receiving variable now owns the reference produced by
                 * this assignment (a fresh object, a call result or an
                 * alias). It is released on overwrite or at scope exit. */
                if (stmt->as.assign.target->kind == TESS_EXPR_IDENT &&
                    !target_is_field) {
                    long owned = owned_index(gen,
                                             stmt->as.assign.target->as.ident);
                    const char *assigned_class = construction_class(
                        gen, stmt->as.assign.value);
                    if (assigned_class == NULL && target_type != NULL &&
                        is_class_name(gen, target_type))
                        assigned_class = target_type;
                    bool weak_value = expr_is_builtin_call(
                        stmt->as.assign.value, "weak");
                    if (weak_value) {
                        /* A weak reference owns nothing: never release it. */
                        if (owned >= 0) {
                            mark_owned_var(gen,
                                           stmt->as.assign.target->as.ident,
                                           NULL);
                            gen->owned_released[owned] = 1;
                        }
                    } else if (assigned_class != NULL &&
                        is_class_name(gen, assigned_class)) {
                        mark_owned_var(gen,
                                       stmt->as.assign.target->as.ident,
                                       assigned_class);
                    } else if (assigned_record != NULL) {
                        if (!expr_produces_owned(gen,
                                                 stmt->as.assign.value)) {
                            append_indent(gen);
                            append_fprintf(gen, "%s_rc_retain(&%s);\n",
                                           assigned_record,
                                           stmt->as.assign.target->as.ident);
                        }
                        mark_owned_var(gen,
                                       stmt->as.assign.target->as.ident,
                                       assigned_record);
                    } else if (owned >= 0) {
                        mark_owned_var(gen,
                                       stmt->as.assign.target->as.ident,
                                       NULL);
                        gen->owned_released[owned] = 1;
                    }
                }
            } else {
                append_str(gen, "// NULL assignment\n");
            }
            break;
        }
        
        case TESS_STMT_IF: {
            size_t saved_declared = gen->declared_count;
            size_t saved_vars = gen->var_count;
            size_t saved_owned = gen->owned_count;
            append_indent(gen);
            append_str(gen, "if ");
            append_condition(gen, stmt->as.if_stmt.cond);
            append_str(gen, " {\n");
            gen->indent_level++;
            c99_codegen_body(gen, stmt->as.if_stmt.then_branch);
            release_owned_since(gen, saved_owned);
            gen->owned_count = saved_owned;
            gen->declared_count = saved_declared;
            gen->var_count = saved_vars;
            gen->indent_level--;
            
            if (stmt->as.if_stmt.else_branch && 
                stmt->as.if_stmt.else_branch->kind != TESS_STMT_EMPTY) {
                append_indent(gen);
                append_str(gen, "} else {\n");
                gen->indent_level++;
                c99_codegen_body(gen, stmt->as.if_stmt.else_branch);
                release_owned_since(gen, saved_owned);
                gen->owned_count = saved_owned;
                gen->declared_count = saved_declared;
                gen->var_count = saved_vars;
                gen->indent_level--;
            }
            
            append_indent(gen);
            append_str(gen, "}\n");
            break;
        }
        
        case TESS_STMT_WHILE: {
            size_t saved_declared = gen->declared_count;
            size_t saved_owned = gen->owned_count;
            var_snapshot saved = snapshot_vars(gen);
            append_indent(gen);
            append_str(gen, "while ");
            append_condition(gen, stmt->as.while_stmt.cond);
            append_str(gen, " {\n");
            gen->indent_level++;
            append_safepoint(gen);
            c99_codegen_body(gen, stmt->as.while_stmt.body);
            release_owned_since(gen, saved_owned);
            gen->owned_count = saved_owned;
            gen->declared_count = saved_declared;
            restore_vars(gen, saved);
            free_var_snapshot(saved);
            gen->indent_level--;
            append_indent(gen);
            append_str(gen, "}\n");
            break;
        }

        case TESS_STMT_FOR: {
            if (stmt->as.for_stmt.foreach) {
                tess_expr *iterable = stmt->as.for_stmt.iterable;
                const char *element = expr_element_type(gen, iterable);
                const char *element_c =
                    element != NULL ? tess_type_to_c(element) : "int64_t";
                bool elem_class = element != NULL &&
                                  is_class_name(gen, element);
                bool fixed = object_is_fixed_array(gen, iterable);
                size_t saved_declared = gen->declared_count;
                size_t saved_owned = gen->owned_count;
                var_snapshot saved = snapshot_vars(gen);
                char value_type[160];
                if (expr_is_string_like(gen, iterable)) {
                    if (stmt->as.for_stmt.parallel) {
                        /* The byte loop is pointer-based, not canonical. */
                        free_var_snapshot(saved);
                        gen->failed = true;
                        break;
                    }
                    /* Strings iterate by byte: each element is a one-character
                     * string backed by a per-iteration stack buffer. */
                    append_indent(gen);
                    append_str(gen, "{\n");
                    gen->indent_level++;
                    append_indent(gen);
                    append_str(gen, "const char *__for_p = ");
                    c99_codegen_expr(gen, iterable);
                    append_str(gen, ";\n");
                    append_indent(gen);
                    append_str(gen, "for (; __for_p != NULL && *__for_p != '\\0'; __for_p++) {\n");
                    gen->indent_level++;
                    append_safepoint(gen);
                    append_indent(gen);
                    append_str(gen, "char __for_ch[2] = { *__for_p, '\\0' };\n");
                    append_indent(gen);
                    append_fprintf(gen, "const char *%s = __for_ch;\n",
                                   stmt->as.for_stmt.foreach_var);
                    record_var_class(gen, stmt->as.for_stmt.foreach_var, "str");
                    mark_declared_var(gen, stmt->as.for_stmt.foreach_var);
                    c99_codegen_body(gen, stmt->as.for_stmt.body);
                    release_owned_since(gen, saved_owned);
                    gen->owned_count = saved_owned;
                    gen->declared_count = saved_declared;
                    restore_vars(gen, saved);
                    free_var_snapshot(saved);
                    gen->indent_level--;
                    append_indent(gen);
                    append_str(gen, "}\n");
                    gen->indent_level--;
                    append_indent(gen);
                    append_str(gen, "}\n");
                    break;
                }
                snprintf(value_type, sizeof value_type, "%s%s", element_c,
                         elem_class ? "*" : "");
                if (fixed) {
                    if (stmt->as.for_stmt.parallel)
                        append_openmp_pragma(gen, stmt);
                    append_indent(gen);
                    append_str(gen, "for (size_t __for_i = 0; __for_i < ");
                    append_sequence_length(gen, iterable);
                    append_str(gen, "; __for_i++) {\n");
                    gen->indent_level++;
                    append_safepoint(gen);
                    append_indent(gen);
                    append_declarator(gen, element, stmt->as.for_stmt.foreach_var);
                    append_str(gen, " = ");
                    c99_codegen_expr(gen, iterable);
                    append_str(gen, "[__for_i];\n");
                } else {
                    append_indent(gen);
                    append_str(gen, "{\n");
                    gen->indent_level++;
                    append_indent(gen);
                    append_str(gen, "terra_slice __for_seq = ");
                    c99_codegen_expr(gen, iterable);
                    append_str(gen, ";\n");
                    append_indent(gen);
                    if (stmt->as.for_stmt.parallel)
                        append_openmp_pragma(gen, stmt);
                    append_str(gen, "for (size_t __for_i = 0; __for_i < __for_seq.len; __for_i++) {\n");
                    gen->indent_level++;
                    append_safepoint(gen);
                    append_indent(gen);
                    append_declarator(gen, element, stmt->as.for_stmt.foreach_var);
                    append_fprintf(gen, " = ((%s*)__for_seq.data)[__for_i];\n",
                                   value_type);
                }
                if (element != NULL)
                    record_var_class(gen, stmt->as.for_stmt.foreach_var,
                                     element);
                else
                    record_var_class(gen, stmt->as.for_stmt.foreach_var, "i64");
                mark_declared_var(gen, stmt->as.for_stmt.foreach_var);
                c99_codegen_body(gen, stmt->as.for_stmt.body);
                release_owned_since(gen, saved_owned);
                gen->owned_count = saved_owned;
                gen->declared_count = saved_declared;
                restore_vars(gen, saved);
            free_var_snapshot(saved);
                gen->indent_level--;
                append_indent(gen);
                append_str(gen, "}\n");
                if (!fixed) {
                    gen->indent_level--;
                    append_indent(gen);
                    append_str(gen, "}\n");
                }
                break;
            }
            size_t saved_declared = gen->declared_count;
            size_t saved_owned = gen->owned_count;
            var_snapshot saved = snapshot_vars(gen);
            append_indent(gen);
            append_str(gen, "{\n");
            gen->indent_level++;
            if (stmt->as.for_stmt.parallel) {
                /* OpenMP needs the canonical `for (init; cond; incr)` form, so
                 * the initializer is emitted inside the loop header. */
                tess_stmt *init = stmt->as.for_stmt.init;
                if (gen->freestanding || init == NULL ||
                    init->kind != TESS_STMT_ASSIGN ||
                    init->as.assign.compound ||
                    init->as.assign.target == NULL ||
                    init->as.assign.target->kind != TESS_EXPR_IDENT ||
                    init->as.assign.value == NULL) {
                    free_var_snapshot(saved);
                    gen->failed = true;
                    break;
                }
                const char *name = init->as.assign.target->as.ident;
                append_openmp_pragma(gen, stmt);
                append_indent(gen);
                append_str(gen, "for (");
                if (init->as.assign.declared_type != NULL) {
                    append_declarator(gen, init->as.assign.declared_type, name);
                } else if (!is_declared_var(gen, name)) {
                    append_fprintf(gen, "%s ",
                                   expr_type_name(gen, init->as.assign.value));
                    append_ident(gen, name);
                } else {
                    append_ident(gen, name);
                }
                append_str(gen, " = ");
                c99_codegen_expr(gen, init->as.assign.value);
                append_str(gen, "; ");
                if (stmt->as.for_stmt.condition == NULL) {
                    append_str(gen, "true");
                } else if (stmt->as.for_stmt.condition->kind == TESS_EXPR_BINARY) {
                    /* GCC's OpenMP canonical form rejects `(i < n)`. */
                    tess_expr *cond = stmt->as.for_stmt.condition;
                    c99_codegen_expr(gen, cond->as.binary.lhs);
                    append_binary_op(gen, cond->as.binary.op);
                    c99_codegen_expr(gen, cond->as.binary.rhs);
                } else {
                    c99_codegen_expr(gen, stmt->as.for_stmt.condition);
                }
                append_str(gen, "; ");
                tess_expr *step = stmt->as.for_stmt.step;
                bool canonical_step = false;
                if (step != NULL && step->kind == TESS_EXPR_ASSIGN &&
                    step->as.assign.target != NULL &&
                    step->as.assign.target->kind == TESS_EXPR_IDENT &&
                    step->as.assign.value != NULL &&
                    step->as.assign.value->kind == TESS_EXPR_BINARY) {
                    tess_expr *bin = step->as.assign.value;
                    canonical_step = bin->as.binary.lhs != NULL &&
                        bin->as.binary.lhs->kind == TESS_EXPR_IDENT &&
                        strcmp(bin->as.binary.lhs->as.ident, name) == 0 &&
                        (bin->as.binary.op == TESS_BIN_ADD ||
                         bin->as.binary.op == TESS_BIN_SUB);
                    if (canonical_step) {
                        append_ident(gen, name);
                        append_str(gen, bin->as.binary.op == TESS_BIN_ADD
                                            ? " += " : " -= ");
                        c99_codegen_expr(gen, bin->as.binary.rhs);
                    }
                }
                if (!canonical_step) {
                    if (step != NULL) c99_codegen_expr(gen, step);
                }
                append_str(gen, ") {\n");
                gen->indent_level++;
                mark_declared_var(gen, name);
                c99_codegen_body(gen, stmt->as.for_stmt.body);
                release_owned_since(gen, saved_owned);
                gen->owned_count = saved_owned;
                gen->declared_count = saved_declared;
                restore_vars(gen, saved);
                free_var_snapshot(saved);
                gen->indent_level--;
                append_indent(gen);
                append_str(gen, "}\n");
                gen->indent_level--;
                append_indent(gen);
                append_str(gen, "}\n");
                break;
            }
            if (stmt->as.for_stmt.init != NULL &&
                stmt->as.for_stmt.init->kind != TESS_STMT_EMPTY) {
                c99_codegen_stmt(gen, stmt->as.for_stmt.init);
            }
            append_indent(gen);
            append_str(gen, "for (; ");
            if (stmt->as.for_stmt.condition != NULL)
                c99_codegen_expr(gen, stmt->as.for_stmt.condition);
            else
                append_str(gen, "true");
            append_str(gen, "; ");
            if (stmt->as.for_stmt.step != NULL)
                c99_codegen_expr(gen, stmt->as.for_stmt.step);
            append_str(gen, ") {\n");
            gen->indent_level++;
            append_safepoint(gen);
            c99_codegen_body(gen, stmt->as.for_stmt.body);
            gen->declared_count = saved_declared;
            restore_vars(gen, saved);
            free_var_snapshot(saved);
            gen->indent_level--;
            append_indent(gen);
            append_str(gen, "}\n");
            release_owned_since(gen, saved_owned);
            gen->owned_count = saved_owned;
            gen->indent_level--;
            append_indent(gen);
            append_str(gen, "}\n");
            break;
        }
        
        case TESS_STMT_RETURN: {
            /* `main` returns int; a top-level bare `return;` is not valid C. */
            if (!gen->in_function) {
                append_indent(gen);
                if (stmt->as.ret == NULL) {
                    append_str(gen, "return 0;\n");
                    break;
                }
                append_str(gen, "return ");
                c99_codegen_expr(gen, stmt->as.ret);
                append_str(gen, ";\n");
                break;
            }
            /* Inside a fn/method body the return form follows its return
             * type; sema has already validated the value presence. */
            bool guarded = !gen->freestanding;
            if (gen->fn_returns_void) {
                if (guarded) {
                    append_indent(gen);
                    append_str(gen, "terra_leave();\n");
                }
                append_indent(gen);
                append_str(gen, "return;\n");
            } else if (guarded) {
                /* The recursive call inside the returned expression must
                 * happen while this frame is still counted, so evaluate the
                 * value first, then leave, then return it. */
                unsigned long id = gen->temp_counter++;
                append_indent(gen);
                append_str(gen, "{\n");
                gen->indent_level++;
                append_indent(gen);
                append_return_type(gen, gen->fn_return_type);
                append_fprintf(gen, " __terra_ret_%lu = ", id);
                if (stmt->as.ret) {
                    /* A returned local owner transfers its reference.
                     * A borrowed value (parameter, field, element) must
                     * be retained because the caller becomes an owner. */
                    bool ret_class = gen->fn_return_type != NULL &&
                        is_class_name(gen, gen->fn_return_type);
                    bool owned_local =
                        stmt->as.ret->kind == TESS_EXPR_IDENT &&
                        owns_live_reference(gen, stmt->as.ret->as.ident);
                    bool retain_value = ret_class &&
                        !expr_produces_owned(gen, stmt->as.ret) &&
                        !owned_local;
                    if (retain_value) append_str(gen, "terra_rc_retain(");
                    c99_codegen_assignment_value(gen, gen->fn_return_type,
                                                 stmt->as.ret);
                    if (retain_value) append_str(gen, ")");
                } else {
                    append_str(gen, "0");
                }
                append_str(gen, ";\n");
                append_indent(gen);
                append_str(gen, "terra_leave();\n");
                append_indent(gen);
                append_fprintf(gen, "return __terra_ret_%lu;\n", id);
                gen->indent_level--;
                append_indent(gen);
                append_str(gen, "}\n");
            } else {
                append_indent(gen);
                append_str(gen, "return ");
                if (stmt->as.ret)
                    c99_codegen_assignment_value(gen, gen->fn_return_type,
                                                 stmt->as.ret);
                else append_str(gen, "0");
                append_str(gen, ";\n");
            }
            /* The caller owns the returned reference. */
            return_transfer(gen, stmt->as.ret);
            break;
        }
        
        case TESS_STMT_BLOCK: {
            /* Branch/loop bodies are emitted inline by their parent
             * statement, which already printed the opening `{`. */
            append_indent(gen);
            append_str(gen, "{\n");
            size_t saved_declared = gen->declared_count;
            size_t saved_vars = gen->var_count;
            size_t saved_owned = gen->owned_count;
            tess_stmt *saved_scope = gen->current_scope_body;
            gen->current_scope_body = stmt;
            gen->indent_level++;
            for (size_t i = 0; i < stmt->as.block.count; i++) {
                c99_codegen_stmt(gen, stmt->as.block.items[i]);
            }
            gen->current_scope_body = saved_scope;
            release_owned_since(gen, saved_owned);
            gen->owned_count = saved_owned;
            gen->declared_count = saved_declared;
            gen->var_count = saved_vars;
            gen->indent_level--;
            append_indent(gen);
            append_str(gen, "}\n");
            break;
        }
        case TESS_STMT_UNSAFE:
            /* The semantic pass restricts unchecked operations to this
             * explicitly marked region when `--safe` is enabled. */
            c99_codegen_stmt(gen, stmt->as.unsafe_body);
            break;
        case TESS_STMT_PARALLEL: {
            /* Each direct statement of the body is an OpenMP section. */
            if (gen->freestanding || stmt->as.parallel_body == NULL) {
                gen->failed = true;
                break;
            }
            gen->threaded = true;
            tess_stmt *body = stmt->as.parallel_body;
            bool is_block = body->kind == TESS_STMT_BLOCK;
            size_t sections = is_block ? body->as.block.count : 1;
            append_indent(gen);
            append_str(gen, "#ifdef _OPENMP\n");
            append_indent(gen);
            append_str(gen, "#pragma omp parallel sections\n");
            append_indent(gen);
            append_str(gen, "#endif\n");
            append_indent(gen);
            append_str(gen, "{\n");
            gen->indent_level++;
            for (size_t i = 0; i < sections; i++) {
                append_indent(gen);
                append_str(gen, "#ifdef _OPENMP\n");
                append_indent(gen);
                append_str(gen, "#pragma omp section\n");
                append_indent(gen);
                append_str(gen, "#endif\n");
                append_indent(gen);
                append_str(gen, "{\n");
                gen->indent_level++;
                size_t saved_declared = gen->declared_count;
                size_t saved_vars = gen->var_count;
                size_t saved_owned = gen->owned_count;
                c99_codegen_stmt(gen, is_block ? body->as.block.items[i] : body);
                release_owned_since(gen, saved_owned);
                gen->owned_count = saved_owned;
                gen->declared_count = saved_declared;
                gen->var_count = saved_vars;
                gen->indent_level--;
                append_indent(gen);
                append_str(gen, "}\n");
            }
            gen->indent_level--;
            append_indent(gen);
            append_str(gen, "}\n");
            break;
        }
        case TESS_STMT_IMPORT:
            /* Imports are compile-time declarations. */
            break;
        case TESS_STMT_LINK:
            /* Link directives are consumed by the executable build driver. */
            break;
        case TESS_STMT_BREAK:
            append_indent(gen);
            append_str(gen, "break;\n");
            break;
        case TESS_STMT_CONTINUE:
            append_indent(gen);
            append_str(gen, "continue;\n");
            break;
        case TESS_STMT_ASM:
            append_indent(gen);
            append_str(gen, stmt->as.assembly.is_volatile ? "__asm__ volatile (" : "__asm__ (");
            append_c_string_literal(gen, stmt->as.assembly.text,
                                    strlen(stmt->as.assembly.text));
            append_str(gen, " : : : \"memory\");\n");
            break;
        case TESS_STMT_FN:
            /* Emitted by the top-level function pass. */
            break;
    }
}
/**
 * @brief Generate method for a class
 */
static void c99_codegen_generate_method(c99_codegen *gen, tess_class *cls, tess_method *method) {
    if (!gen || !cls || !method) return;
    
    const char *saved_class = gen->current_class;
    gen->current_class = cls->name;
    reset_function_state(gen);
    
    /* Parameters typed `str` or `float` are tracked so put() picks the right function */
    for (size_t pi = 0; pi < method->param_count; pi++) {
        tess_param *param = &method->params[pi];
        if (param->type && (strcmp(param->type, "str") == 0 || strcmp(param->type, "string") == 0)) {
            record_var_class(gen, param->name, "str");
        } else if (is_float_type_name(param->type)) {
            record_var_class(gen, param->name, "float");
        } else if (param->type) {
            const char *min_value, *max_value;
            if (narrow_signed_bounds(param->type, &min_value, &max_value))
                record_var_class(gen, param->name, param->type);
            else if (is_unsigned_integer_type_name(param->type))
                record_var_class(gen, param->name, param->type);
            else if (is_record_name(gen, param->type))
                record_var_class(gen, param->name, param->type);
        }
        /* Mark all parameters as declared so they don't get __auto_type */
        mark_declared_var(gen, param->name);
    }
    
    append_str(gen, "\n");
    append_indent(gen);
    
    // Method signature: return_type class_MethodName(class_name* self, ...)
    bool method_void = method->ret_type == NULL ||
                       strcmp(method->ret_type, "null") == 0;
    gen->in_function = true;
    gen->fn_returns_void = method_void;
    gen->fn_return_type = method->ret_type;
    if (method_void) append_str(gen, "void ");
    else { append_return_type(gen, method->ret_type); append_str(gen, " "); }
    append_ident(gen, cls->name);
    append_str(gen, "_");
    append_ident(gen, method->name);
    
    append_str(gen, "(");
    
    bool first = true;
    
    // First parameter is always 'self'
    append_fprintf(gen, "%s* self", cls->name);
    first = false;
    
    // Other parameters
    for (size_t i = 0; i < method->param_count; i++) {
        if (!first) append_str(gen, ", ");
        tess_param *param = &method->params[i];
        append_declarator(gen, param->type, param->name);
        first = false;
    }
    
    append_str(gen, ") {\n");
    gen->indent_level++;
    append_indent(gen);
    append_str(gen, "terra_enter();\n");
    append_indent(gen);
    append_str(gen, "(void)self;\n");

    /* Track parameter types exactly like free-function parameters: method
     * arguments are ordinary locals once inside the body, and slice indexing
     * needs to know the parameter is a terra_slice. */
    for (size_t i = 0; i < method->param_count; i++) {
        tess_param *param = &method->params[i];
        if (param->name == NULL) continue;
        mark_declared_var(gen, param->name);
        if (param->type == NULL) continue;
        if (strcmp(param->type, "str") == 0 ||
            strcmp(param->type, "string") == 0)
            record_var_class(gen, param->name, "str");
        if (is_float_type_name(param->type)) {
            record_var_class(gen, param->name, "float");
        } else if (param->type != NULL) {
            const char *min_value, *max_value;
            if (narrow_signed_bounds(param->type, &min_value, &max_value))
                record_var_class(gen, param->name, param->type);
            else if (is_unsigned_integer_type_name(param->type))
                record_var_class(gen, param->name, param->type);
        }
        if (is_record_name(gen, param->type) ||
            is_class_name(gen, param->type) ||
            strncmp(param->type, "atomic[", 7) == 0 ||
            strncmp(param->type, "channel[", 8) == 0)
            record_var_class(gen, param->name, param->type);
        if (strcmp(param->type, "slice") == 0 ||
            strcmp(param->type, "terra_slice") == 0 ||
            strncmp(param->type, "slice[", 6) == 0)
            record_var_element(gen, param->name, "terra_slice",
                               slice_element_decl_type(param->type));
        else if (strchr(param->type, '*') != NULL)
            record_var_element(gen, param->name, "ptr", param->type);
        else if (strchr(param->type, '[') != NULL &&
                 strncmp(param->type, "atomic[", 7) != 0 &&
                 strncmp(param->type, "channel[", 8) != 0)
            record_var_element(gen, param->name, "ptr", param->type);
    }
    
    // Generate method body
    tess_stmt *saved_scope = gen->current_scope_body;
    if (method->body && method->body->kind != TESS_STMT_EMPTY) {
        if (method->body->kind == TESS_STMT_BLOCK) {
            // Method has a block body
            gen->current_scope_body = method->body;
            for (size_t i = 0; i < method->body->as.block.count; i++) {
                c99_codegen_stmt(gen, method->body->as.block.items[i]);
            }
        } else {
            // Single statement body
            c99_codegen_stmt(gen, method->body);
        }
    }
    gen->current_scope_body = saved_scope;
    
    bool ends_with_return = false;
    if (method->body) {
        if (method->body->kind == TESS_STMT_BLOCK) {
            ends_with_return = method->body->as.block.count > 0 &&
                method->body->as.block.items[method->body->as.block.count - 1]->kind == TESS_STMT_RETURN;
        } else {
            ends_with_return = method->body->kind == TESS_STMT_RETURN;
        }
    }

    release_all_owned(gen);
    append_indent(gen);
    append_str(gen, "terra_leave();\n");
    if (!ends_with_return) {
        append_indent(gen);
        append_str(gen, method_void ? "return;\n" : "return 0;\n");
    }
    gen->indent_level--;
    append_indent(gen);
    append_str(gen, "}\n\n");
    
    gen->current_class = saved_class;
    reset_function_state(gen);
}

static void c99_codegen_generate_function(c99_codegen *gen, tess_stmt *stmt) {
    if (!gen || !stmt || stmt->kind != TESS_STMT_FN) return;
    if (stmt->as.fn.external) return;
    reset_function_state(gen);
    gen->current_class = NULL;
    tess_stmt *fn = stmt;
    const char *name = fn->as.fn.name;
    if (!name) { gen->failed = true; return; }
    bool returns_void = fn->as.fn.ret_type == NULL ||
                        strcmp(fn->as.fn.ret_type, "null") == 0;
    gen->in_function = true;
    gen->fn_returns_void = returns_void;
    gen->fn_return_type = fn->as.fn.ret_type;
    if (!gen->freestanding) append_str(gen, "static ");
    if (returns_void) append_str(gen, "void ");
    else { append_return_type(gen, fn->as.fn.ret_type); append_str(gen, " "); }
    append_function_ident(gen, name);
    append_str(gen, "(");
    if (fn->as.fn.param_count == 0) append_str(gen, "void");
    for (size_t i = 0; i < fn->as.fn.param_count; i++) {
        if (i) append_str(gen, ", ");
        append_declarator(gen, fn->as.fn.params[i].type,
                          fn->as.fn.params[i].name);
        mark_declared_var(gen, fn->as.fn.params[i].name);
        if (fn->as.fn.params[i].type &&
            (strcmp(fn->as.fn.params[i].type, "str") == 0 ||
             strcmp(fn->as.fn.params[i].type, "string") == 0))
            record_var_class(gen, fn->as.fn.params[i].name, "str");
        if (is_float_type_name(fn->as.fn.params[i].type))
            record_var_class(gen, fn->as.fn.params[i].name, "float");
        else if (fn->as.fn.params[i].type) {
            const char *min_value, *max_value;
            if (narrow_signed_bounds(fn->as.fn.params[i].type,
                                     &min_value, &max_value))
                record_var_class(gen, fn->as.fn.params[i].name,
                                 fn->as.fn.params[i].type);
            else if (is_unsigned_integer_type_name(
                         fn->as.fn.params[i].type))
                record_var_class(gen, fn->as.fn.params[i].name,
                                 fn->as.fn.params[i].type);
        }
        if (is_record_name(gen, fn->as.fn.params[i].type) ||
            is_class_name(gen, fn->as.fn.params[i].type) ||
            (fn->as.fn.params[i].type != NULL &&
             (strncmp(fn->as.fn.params[i].type, "atomic[", 7) == 0 ||
              strncmp(fn->as.fn.params[i].type, "channel[", 8) == 0)))
            record_var_class(gen, fn->as.fn.params[i].name,
                             fn->as.fn.params[i].type);
        if (fn->as.fn.params[i].type &&
            (strcmp(fn->as.fn.params[i].type, "slice") == 0 ||
             strcmp(fn->as.fn.params[i].type, "terra_slice") == 0 ||
             strncmp(fn->as.fn.params[i].type, "slice[", 6) == 0))
            record_var_element(gen, fn->as.fn.params[i].name, "terra_slice",
                               slice_element_decl_type(fn->as.fn.params[i].type));
        else if (fn->as.fn.params[i].type && strchr(fn->as.fn.params[i].type, '*'))
            record_var_element(gen, fn->as.fn.params[i].name, "ptr",
                               fn->as.fn.params[i].type);
        else if (fn->as.fn.params[i].type &&
                 strchr(fn->as.fn.params[i].type, '[') &&
                 strncmp(fn->as.fn.params[i].type, "atomic[", 7) != 0 &&
                 strncmp(fn->as.fn.params[i].type, "channel[", 8) != 0)
            record_var_element(gen, fn->as.fn.params[i].name, "ptr",
                               fn->as.fn.params[i].type);
    }
    append_str(gen, ") {\n");
    gen->indent_level++;
    if (!gen->freestanding) {
        append_indent(gen);
        append_str(gen, "terra_enter();\n");
    }
    c99_codegen_body(gen, fn->as.fn.fn_body);
    release_all_owned(gen);
    if (!gen->freestanding) {
        append_indent(gen);
        append_str(gen, "terra_leave();\n");
    }
    if (returns_void) {
        append_indent(gen);
        append_str(gen, "return;\n");
    }
    gen->indent_level--;
    append_str(gen, "}\n\n");
    reset_function_state(gen);
}

/* Collect every `spawn(...)` site first: the wrapper functions and argument
 * structs must be emitted before the bodies that call them, and each call
 * node remembers its wrapper id. */
static void spawn_walk_expr(c99_codegen *gen, tess_expr *e);
static void spawn_walk_stmt(c99_codegen *gen, tess_stmt *st);

static void spawn_emit_site(c99_codegen *gen, tess_expr *call,
                            tess_stmt *worker, tess_expr **args,
                            size_t arg_count) {
    if (worker == NULL) {
        gen->failed = true;
        return;
    }
    int id = ++gen->spawn_next_id;
    call->as.call.spawn_id = id;
    bool is_async = worker->as.fn.is_async;
    size_t count = worker->as.fn.param_count;
    append_fprintf(gen, "typedef struct __terra_spawn_args_%d {\n", id);
    if (count == 0) append_str(gen, "    char _terra_pad;\n");
    for (size_t i = 0; i < count; i++) {
        char field[32];
        snprintf(field, sizeof field, "a%zu", i);
        append_str(gen, "    ");
        append_declarator(gen, worker->as.fn.params[i].type, field);
        append_str(gen, ";\n");
    }
    append_fprintf(gen, "} __terra_spawn_args_%d;\n", id);

    append_fprintf(gen, "static void __terra_spawn_wrap_%d(void* raw) {\n", id);
    if (is_async) {
        append_str(gen, "    TerraTask* task = (TerraTask*)raw;\n");
        append_fprintf(gen,
                       "    __terra_spawn_args_%d* args = (__terra_spawn_args_%d*)task->args;\n",
                       id, id);
        append_str(gen, "    (void)args;\n");
        if (worker->as.fn.ret_type != NULL) {
            append_str(gen, "    task->result_size = sizeof(");
            append_return_type(gen, worker->as.fn.ret_type);
            append_str(gen, ");\n");
            append_str(gen, "    task->result = terra_alloc(task->result_size);\n");
            append_str(gen, "    if(task->result == NULL) return;\n");
            append_str(gen, "    *(");
            append_return_type(gen, worker->as.fn.ret_type);
            append_str(gen, "*)task->result = ");
        } else {
            append_str(gen, "    ");
        }
    } else {
        append_fprintf(gen,
                       "    __terra_spawn_args_%d* args = (__terra_spawn_args_%d*)raw;\n",
                       id, id);
        append_str(gen, "    ");
    }
    append_function_ident(gen, worker->as.fn.name);
    append_str(gen, "(");
    for (size_t i = 0; i < count; i++) {
        if (i > 0) append_str(gen, ", ");
        append_fprintf(gen, "args->a%zu", i);
    }
    append_str(gen, ");\n}\n");

    append_fprintf(gen, "static void __terra_spawn_drop_%d(void* raw) {\n", id);
    append_fprintf(gen,
                   "    __terra_spawn_args_%d* args = (__terra_spawn_args_%d*)raw;\n",
                   id, id);
    append_str(gen, "    (void)args;\n");
    for (size_t i = 0; i < count; i++) {
        const char *type = worker->as.fn.params[i].type;
        if (type == NULL) continue;
        if (is_class_name(gen, type))
            append_fprintf(gen, "    terra_rc_release(args->a%zu);\n", i);
        else if (is_record_name(gen, type) && record_needs_rc(gen, type))
            append_fprintf(gen, "    %s_rc_release(&args->a%zu);\n", type, i);
    }
    append_str(gen, "}\n");
    (void)args;
    (void)arg_count;
}

static void spawn_walk_expr(c99_codegen *gen, tess_expr *e) {
    if (gen->failed || e == NULL) return;
    switch (e->kind) {
        case TESS_EXPR_CALL:
            if (e->as.call.callee != NULL &&
                e->as.call.callee->kind == TESS_EXPR_IDENT &&
                e->as.call.callee->as.ident != NULL) {
                if (strcmp(e->as.call.callee->as.ident, "spawn") == 0 &&
                    e->as.call.arg_count > 0) {
                    spawn_emit_site(gen, e,
                        find_fn_decl(gen, e->as.call.args[0]->as.ident),
                        e->as.call.args + 1, e->as.call.arg_count - 1);
                } else {
                    tess_stmt *async_fn = async_fn_of_call(gen, e);
                    if (async_fn != NULL)
                        spawn_emit_site(gen, e, async_fn, e->as.call.args,
                                        e->as.call.arg_count);
                }
            }
            spawn_walk_expr(gen, e->as.call.callee);
            for (size_t i = 0; i < e->as.call.arg_count; i++)
                spawn_walk_expr(gen, e->as.call.args[i]);
            return;
        case TESS_EXPR_MEMBER:
            spawn_walk_expr(gen, e->as.member.object);
            return;
        case TESS_EXPR_INDEX:
            spawn_walk_expr(gen, e->as.index.object);
            spawn_walk_expr(gen, e->as.index.index);
            return;
        case TESS_EXPR_ASSIGN:
            spawn_walk_expr(gen, e->as.assign.target);
            spawn_walk_expr(gen, e->as.assign.value);
            return;
        case TESS_EXPR_BINARY:
            spawn_walk_expr(gen, e->as.binary.lhs);
            spawn_walk_expr(gen, e->as.binary.rhs);
            return;
        case TESS_EXPR_UNARY:
            spawn_walk_expr(gen, e->as.unary.operand);
            return;
        case TESS_EXPR_TERNARY:
            spawn_walk_expr(gen, e->as.ternary.cond);
            spawn_walk_expr(gen, e->as.ternary.then_expr);
            spawn_walk_expr(gen, e->as.ternary.else_expr);
            return;
        case TESS_EXPR_ARRAY:
            for (size_t i = 0; i < e->as.array.count; i++)
                spawn_walk_expr(gen, e->as.array.items[i]);
            return;
        case TESS_EXPR_SLICE:
            spawn_walk_expr(gen, e->as.slice.object);
            spawn_walk_expr(gen, e->as.slice.start);
            spawn_walk_expr(gen, e->as.slice.end);
            return;
        case TESS_EXPR_RECORD_INIT:
            for (size_t i = 0; i < e->as.record_init.count; i++)
                spawn_walk_expr(gen, e->as.record_init.values[i]);
            return;
        default:
            return;
    }
}

static void spawn_walk_stmt(c99_codegen *gen, tess_stmt *st) {
    if (gen->failed || st == NULL) return;
    switch (st->kind) {
        case TESS_STMT_ASSIGN:
            spawn_walk_expr(gen, st->as.assign.target);
            spawn_walk_expr(gen, st->as.assign.value);
            return;
        case TESS_STMT_EXPR:
            spawn_walk_expr(gen, st->as.expr);
            return;
        case TESS_STMT_IF:
            spawn_walk_expr(gen, st->as.if_stmt.cond);
            spawn_walk_stmt(gen, st->as.if_stmt.then_branch);
            spawn_walk_stmt(gen, st->as.if_stmt.else_branch);
            return;
        case TESS_STMT_WHILE:
            spawn_walk_expr(gen, st->as.while_stmt.cond);
            spawn_walk_stmt(gen, st->as.while_stmt.body);
            return;
        case TESS_STMT_RETURN:
            spawn_walk_expr(gen, st->as.ret);
            return;
        case TESS_STMT_BLOCK:
            for (size_t i = 0; i < st->as.block.count; i++)
                spawn_walk_stmt(gen, st->as.block.items[i]);
            return;
        case TESS_STMT_UNSAFE:
            spawn_walk_stmt(gen, st->as.unsafe_body);
            return;
        case TESS_STMT_PARALLEL:
            spawn_walk_stmt(gen, st->as.parallel_body);
            return;
        case TESS_STMT_FOR:
            spawn_walk_stmt(gen, st->as.for_stmt.init);
            spawn_walk_expr(gen, st->as.for_stmt.condition);
            spawn_walk_expr(gen, st->as.for_stmt.step);
            spawn_walk_expr(gen, st->as.for_stmt.iterable);
            spawn_walk_stmt(gen, st->as.for_stmt.body);
            return;
        case TESS_STMT_FN:
            spawn_walk_stmt(gen, st->as.fn.fn_body);
            return;
        case TESS_STMT_CLASS:
            if (st->as.class_decl != NULL)
                for (size_t i = 0; i < st->as.class_decl->method_count; i++)
                    spawn_walk_stmt(gen, st->as.class_decl->methods[i].body);
            return;
        default:
            return;
    }
}

static void c99_codegen_generate_functions(c99_codegen *gen,
                                            tess_program *program) {
    /* Emit every prototype before any body so declaration order in the source
     * does not constrain calls or recursion. */
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_FN) continue;
        if (!stmt->as.fn.external && !gen->freestanding) append_str(gen, "static ");
        append_fn_return_type(gen, stmt);
        append_function_ident(gen, stmt->as.fn.name);
        append_str(gen, "(");
        if (stmt->as.fn.param_count == 0) append_str(gen, "void");
        for (size_t j = 0; j < stmt->as.fn.param_count; j++) {
            if (j) append_str(gen, ", ");
            append_declarator(gen, stmt->as.fn.params[j].type,
                              stmt->as.fn.params[j].name);
        }
        if (stmt->as.fn.variadic) {
            if (stmt->as.fn.param_count != 0) append_str(gen, ", ");
            append_str(gen, "...");
        }
        append_str(gen, ");\n");
    }
    append_str(gen, "\n");
    gen->spawn_next_id = 0;
    for (size_t i = 0; i < program->count && !gen->failed; i++)
        spawn_walk_stmt(gen, program->items[i]);
    if (gen->spawn_next_id > 0) {
        gen->uses_spawn = true;
        append_str(gen, "\n");
    }
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (stmt && stmt->kind == TESS_STMT_FN && !stmt->as.fn.external)
            c99_codegen_generate_function(gen, stmt);
    }
}

/* Compile-time checks for the C ABI layout assumptions the compiler makes
 * about records: fields keep declaration order, each field is naturally
 * aligned, struct fields do not overlap, and every union member starts at
 * offset 0. Uses the C99 negative-array-size trick (no _Static_assert yet). */
/* Compile-time checks for the C layout assumptions the compiler makes about a
 * generated aggregate: fields keep declaration order, each field is naturally
 * aligned, struct fields do not overlap, and every union member starts at
 * offset 0. `group` only makes the generated names unique. */
static void emit_layout_asserts(c99_codegen *gen, const char *type_name,
                                const tess_field *fields, size_t count,
                                bool is_union, size_t group) {
    if (gen == NULL || type_name == NULL || fields == NULL || count == 0)
        return;
    for (size_t j = 0; j < count; j++) {
        const tess_field *field = &fields[j];
        char probe[96];
        snprintf(probe, sizeof probe, "_terra_probe_%zu_%zu", group, j);
        if (is_union) {
            append_fprintf(gen,
                "typedef char terra_union_layout_%zu_%zu[offsetof(%s, %s) == 0 ? 1 : -1];\n",
                group, j, type_name, field->name);
        }
        /* A named probe struct: GCC warns about a struct definition written
         * directly inside offsetof(). The pad member name is unique so it
         * cannot clash with the field being probed. */
        append_fprintf(gen,
                       "struct terra_layout_probe_%zu_%zu { char _terra_pad_%zu_%zu; ",
                       group, j, group, j);
        append_declarator(gen, field->type, probe);
        append_str(gen, "; };\n");
        append_str(gen, "typedef char terra_align_");
        append_fprintf(gen,
                       "%zu_%zu[offsetof(%s, %s) %% offsetof(struct terra_layout_probe_%zu_%zu, %s) == 0 ? 1 : -1];\n",
                       group, j, type_name, field->name, group, j, probe);
        if (!is_union && j > 0) {
            const tess_field *prev = &fields[j - 1];
            append_fprintf(gen,
                "typedef char terra_order_%zu_%zu[offsetof(%s, %s) >= offsetof(%s, %s) + sizeof(((%s*)0)->%s) ? 1 : -1];\n",
                group, j, type_name, field->name,
                type_name, prev->name, type_name, prev->name);
        }
    }
}

static void c99_codegen_generate_record_layout_asserts(c99_codegen *gen,
                                                       tess_program *program) {
    if (!gen || !program) return;
    bool any = false;
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_RECORD || !stmt->as.record_decl)
            continue;
        tess_record *record = stmt->as.record_decl;
        if (record->field_count == 0) continue;
        if (!any) append_str(gen, "/* C ABI layout assumptions */\n");
        any = true;
        emit_layout_asserts(gen, record->name, record->fields,
                            record->field_count, record->is_union, i);
    }
    if (any) append_str(gen, "\n");
}

/* Retain/release/traverse helpers for records that contain class references.
 * Records are values copied freely, so every owning copy retains and every
 * destruction releases; the collector traverses them through children. */
static void c99_codegen_generate_record_rc(c99_codegen *gen,
                                           tess_program *program) {
    if (!gen || !program) return;
    bool any = false;
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_RECORD || !stmt->as.record_decl)
            continue;
        tess_record *record = stmt->as.record_decl;
        if (!record_needs_rc(gen, record->name)) continue;
        append_fprintf(gen, "TERRA_MAYBE_UNUSED static void %s_rc_retain(%s* v);\n",
                       record->name, record->name);
        append_fprintf(gen, "TERRA_MAYBE_UNUSED static void %s_rc_release(%s* v);\n",
                       record->name, record->name);
        append_fprintf(gen,
                       "TERRA_MAYBE_UNUSED static void %s_rc_children(%s* v, void (*visit)(void*));\n",
                       record->name, record->name);
        any = true;
    }
    if (!any) return;
    append_str(gen, "\n");
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_RECORD || !stmt->as.record_decl)
            continue;
        tess_record *record = stmt->as.record_decl;
        if (!record_needs_rc(gen, record->name)) continue;
        append_fprintf(gen, "TERRA_MAYBE_UNUSED static void %s_rc_retain(%s* v) {\n",
                       record->name, record->name);
        append_str(gen, "    (void)v;\n");
        for (size_t j = 0; j < record->field_count; j++) {
            tess_field *field = &record->fields[j];
            if (is_class_name(gen, field->type))
                append_fprintf(gen, "    terra_rc_retain(v->%s);\n",
                               field->name);
            else if (is_record_name(gen, field->type) &&
                     record_needs_rc(gen, field->type))
                append_fprintf(gen, "    %s_rc_retain(&v->%s);\n",
                               field->type, field->name);
        }
        append_str(gen, "}\n");
        append_fprintf(gen, "TERRA_MAYBE_UNUSED static void %s_rc_release(%s* v) {\n",
                       record->name, record->name);
        append_str(gen, "    (void)v;\n");
        for (size_t j = 0; j < record->field_count; j++) {
            tess_field *field = &record->fields[j];
            if (is_class_name(gen, field->type))
                append_fprintf(gen, "    terra_rc_release(v->%s);\n",
                               field->name);
            else if (is_record_name(gen, field->type) &&
                     record_needs_rc(gen, field->type))
                append_fprintf(gen, "    %s_rc_release(&v->%s);\n",
                               field->type, field->name);
        }
        append_str(gen, "}\n");
        append_fprintf(gen,
                       "TERRA_MAYBE_UNUSED static void %s_rc_children(%s* v, void (*visit)(void*)) {\n",
                       record->name, record->name);
        append_str(gen, "    (void)v;\n    (void)visit;\n");
        for (size_t j = 0; j < record->field_count; j++) {
            tess_field *field = &record->fields[j];
            if (is_class_name(gen, field->type))
                append_fprintf(gen, "    visit(v->%s);\n", field->name);
            else if (is_record_name(gen, field->type) &&
                     record_needs_rc(gen, field->type))
                append_fprintf(gen, "    %s_rc_children(&v->%s, visit);\n",
                               field->type, field->name);
        }
        append_str(gen, "}\n\n");
    }
}

/* If `type` is a fixed array or slice of class references, emit a loop that
 * applies `action` (`terra_rc_release` or `visit`) to every element of the
 * lvalue `access`. Only direct class elements are handled; nested sequences
 * are left to later work. */
static void append_class_sequence_action(c99_codegen *gen, const char *type,
                                         const char *access,
                                         const char *action) {
    if (gen == NULL || type == NULL || access == NULL) return;
    char element[160];
    bool is_slice = false;
    long long length = -1;
    if (strncmp(type, "slice[", 6) == 0) {
        size_t n = strlen(type);
        if (n < 8 || type[n - 1] != ']') return;
        size_t elen = strcspn(type + 6, "]");
        if (elen >= sizeof element) return;
        memcpy(element, type + 6, elen);
        element[elen] = '\0';
        is_slice = true;
    } else {
        const char *open = strrchr(type, '[');
        if (open == NULL || type[strlen(type) - 1] != ']') return;
        char *len_end = NULL;
        length = strtoll(open + 1, &len_end, 10);
        if (len_end == open + 1 || *len_end != ']' || length <= 0) return;
        size_t elen;
        if (strncmp(type, "array[", 6) == 0) {
            const char *comma = NULL;
            for (const char *q = type + 6; q < open; q++)
                if (*q == ',') comma = q;
            if (comma == NULL) return;
            elen = (size_t)(comma - (type + 6));
            if (elen >= sizeof element) return;
            memcpy(element, type + 6, elen);
        } else {
            elen = (size_t)(open - type);
            if (elen == 0 || elen >= sizeof element) return;
            memcpy(element, type, elen);
        }
        element[elen] = '\0';
    }
    if (!is_class_name(gen, element)) return;
    if (is_slice)
        append_fprintf(gen,
            "    for (size_t __terra_i = 0; __terra_i < %s.len; __terra_i++) %s(((%s*)%s.data)[__terra_i]);\n",
            access, action, element, access);
    else
        append_fprintf(gen,
            "    for (size_t __terra_i = 0; __terra_i < %lld; __terra_i++) %s(%s[__terra_i]);\n",
            length, action, access);
}

/* Per-class finalizer run when the last owned reference is released. It
 * releases the references held by class-typed fields; the memory itself stays
 * in the region arena until program exit, so a stale uncounted pointer can
 * never dangle. */
static void c99_codegen_generate_class_deinits(c99_codegen *gen,
                                               tess_program *program) {
    if (!gen || !program) return;
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_CLASS || !stmt->as.class_decl)
            continue;
        tess_class *cls = stmt->as.class_decl;
        append_fprintf(gen, "static void %s_rc_deinit(void* obj);\n", cls->name);
        append_fprintf(gen, "static void %s_rc_children(void* obj, void (*visit)(void*));\n",
                       cls->name);
    }
    append_str(gen, "\n");
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_CLASS || !stmt->as.class_decl)
            continue;
        tess_class *cls = stmt->as.class_decl;
        append_fprintf(gen, "static void %s_rc_deinit(void* obj) {\n", cls->name);
        append_fprintf(gen, "    %s* self = (%s*)obj;\n", cls->name, cls->name);
        append_str(gen, "    (void)self;\n");
        for (size_t j = 0; j < cls->field_count; j++) {
            tess_field *field = &cls->fields[j];
            if (is_class_name(gen, field->type))
                append_fprintf(gen, "    terra_rc_release(self->%s);\n",
                               field->name);
            else if (is_record_name(gen, field->type) &&
                     record_needs_rc(gen, field->type))
                append_fprintf(gen, "    %s_rc_release(&self->%s);\n",
                               field->type, field->name);
            else {
                char access[256];
                snprintf(access, sizeof access, "self->%s", field->name);
                append_class_sequence_action(gen, field->type, access,
                                             "terra_rc_release");
            }
        }
        append_str(gen, "}\n");
        append_fprintf(gen, "static void %s_rc_children(void* obj, void (*visit)(void*)) {\n",
                       cls->name);
        append_fprintf(gen, "    %s* self = (%s*)obj;\n", cls->name, cls->name);
        append_str(gen, "    (void)self;\n    (void)visit;\n");
        for (size_t j = 0; j < cls->field_count; j++) {
            tess_field *field = &cls->fields[j];
            if (is_class_name(gen, field->type))
                append_fprintf(gen, "    visit(self->%s);\n", field->name);
            else if (is_record_name(gen, field->type) &&
                     record_needs_rc(gen, field->type))
                append_fprintf(gen, "    %s_rc_children(&self->%s, visit);\n",
                               field->type, field->name);
            else {
                char access[256];
                snprintf(access, sizeof access, "self->%s", field->name);
                append_class_sequence_action(gen, field->type, access, "visit");
            }
        }
        append_str(gen, "}\n\n");
    }
}

static void c99_codegen_generate_class_init_helpers(c99_codegen *gen,
                                                     tess_program *program) {
    /* Method prototypes are already published by c99_codegen_generate_classes
     * before this point. */
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_CLASS || !stmt->as.class_decl)
            continue;
        tess_class *cls = stmt->as.class_decl;
        tess_method *init = NULL;
        for (size_t j = 0; j < cls->method_count; j++)
            if (strcmp(cls->methods[j].name, "init") == 0) init = &cls->methods[j];
        if (!init) continue;
        append_fprintf(gen, "static TERRA_MAYBE_UNUSED %s* ", cls->name);
        append_ident(gen, cls->name);
        append_str(gen, "_init_new(");
        if (init->param_count == 0) append_str(gen, "void");
        for (size_t j = 0; j < init->param_count; j++) {
            if (j) append_str(gen, ", ");
            append_declarator(gen, init->params[j].type, init->params[j].name);
        }
        append_str(gen, ") {\n");
        for (size_t j = 0; j < init->param_count; j++)
            append_fprintf(gen, "    (void)%s;\n", init->params[j].name);
        append_fprintf(gen,
                       "    %s* instance = (%s*)%s(1, sizeof(%s), %s_rc_deinit, %s_rc_children);\n",
                       cls->name, cls->name,
                       gen->safe ? "terra_safe_rc_calloc" : "terra_rc_calloc",
                       cls->name, cls->name, cls->name);
        append_str(gen, "    if (instance == NULL) return NULL;\n");
        append_ident(gen, cls->name);
        append_str(gen, "_init(instance");
        for (size_t j = 0; j < init->param_count; j++)
            append_fprintf(gen, ", %s", init->params[j].name);
        append_str(gen, ");\n    return instance;\n}\n\n");
    }
}

/**
 * @brief Generate all class definitions and methods
 */
static void c99_codegen_generate_classes(c99_codegen *gen, tess_program *program) {
    if (!gen || !program) return;

    /* Forward typedefs first: records may hold class references and methods
     * refer to classes declared later. */
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (stmt && stmt->kind == TESS_STMT_CLASS && stmt->as.class_decl) {
            append_str(gen, "typedef struct ");
            append_ident(gen, stmt->as.class_decl->name);
            append_str(gen, " ");
            append_ident(gen, stmt->as.class_decl->name);
            append_str(gen, ";\n");
        }
    }

    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_RECORD || !stmt->as.record_decl) continue;
        tess_record *record = stmt->as.record_decl;
        append_fprintf(gen, "typedef %s %s %s;\n",
                       record->is_union ? "union" : "struct",
                       record->name, record->name);
    }
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (!stmt || stmt->kind != TESS_STMT_RECORD || !stmt->as.record_decl) continue;
        tess_record *record = stmt->as.record_decl;
        append_fprintf(gen, "%s %s {\n", record->is_union ? "union" : "struct", record->name);
        for (size_t j = 0; j < record->field_count; j++) {
            append_str(gen, "    ");
            append_declarator(gen, record->fields[j].type, record->fields[j].name);
            append_str(gen, ";\n");
        }
        append_str(gen, "};\n\n");
    }

    c99_codegen_generate_record_layout_asserts(gen, program);
    c99_codegen_generate_record_rc(gen, program);

    /* Method prototypes are needed before init helpers and method bodies. */
    append_str(gen, "\n");

    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (stmt == NULL || stmt->kind != TESS_STMT_CLASS) continue;
        tess_class *cls = stmt->as.class_decl;
        for (size_t j = 0; j < cls->method_count; j++) {
            tess_method *method = &cls->methods[j];
            bool m_void = method->ret_type == NULL ||
                          strcmp(method->ret_type, "null") == 0;
            if (m_void) append_str(gen, "void ");
            else { append_return_type(gen, method->ret_type); append_str(gen, " "); }
            append_ident(gen, cls->name);
            append_str(gen, "_");
            append_ident(gen, method->name);
            append_fprintf(gen, "(%s* self", cls->name);
            for (size_t k = 0; k < method->param_count; k++) {
                append_str(gen, ", ");
                append_declarator(gen, method->params[k].type,
                                  method->params[k].name);
            }
            append_str(gen, ");\n");
        }
    }

    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (stmt == NULL || stmt->kind != TESS_STMT_CLASS) continue;

        tess_class *cls = stmt->as.class_decl;

        /* Generate struct body. The forward typedef (emitted above) already
         * introduced 'typedef struct Foo Foo;'. C11 forbids re-declaring the
         * same typedef tag, so emit just the struct definition without a
         * second typedef keyword. */
        append_str(gen, "\nstruct ");
        append_ident(gen, cls->name);
        append_str(gen, " {\n");

        gen->indent_level++;

        bool any_field = false;
        for (size_t j = 0; j < cls->field_count; j++) {
            append_indent(gen);
            tess_field *field = &cls->fields[j];
            append_declarator(gen, field->type, field->name);
            append_str(gen, ";\n");
            any_field = true;
        }
        if (!any_field) {
            /* C99 forbids empty structs */
            append_indent(gen);
            append_str(gen, "char _terra_pad;\n");
        }

        gen->indent_level--;
        append_indent(gen);
        append_str(gen, "};\n");
    }

    /* The same layout assumptions apply to class structs. */
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (stmt == NULL || stmt->kind != TESS_STMT_CLASS ||
            stmt->as.class_decl == NULL) continue;
        tess_class *cls = stmt->as.class_decl;
        emit_layout_asserts(gen, cls->name, cls->fields, cls->field_count,
                            false, program->count + i);
    }

    c99_codegen_generate_class_deinits(gen, program);

    c99_codegen_generate_class_init_helpers(gen, program);

    c99_codegen_generate_functions(gen, program);

    /* Bodies come last: a method may touch fields of any class. */
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *stmt = program->items[i];
        if (stmt == NULL || stmt->kind != TESS_STMT_CLASS) continue;
        tess_class *cls = stmt->as.class_decl;
        for (size_t j = 0; j < cls->method_count; j++) {
            c99_codegen_generate_method(gen, cls, &cls->methods[j]);
        }
    }
}

/**
 * @brief Generate main function with program execution logic
 */
static void c99_codegen_generate_main(c99_codegen *gen, tess_program *program) {
    if (!gen || !program) return;

    if (gen->freestanding) {
        for (size_t i = 0; i < program->count; i++) {
            tess_stmt *st = program->items[i];
            if (st && st->kind != TESS_STMT_FN && st->kind != TESS_STMT_CLASS &&
                st->kind != TESS_STMT_RECORD && st->kind != TESS_STMT_IMPORT &&
                st->kind != TESS_STMT_LINK) {
                gen->failed = true;
                return;
            }
        }
        return;
    }

    reset_function_state(gen);
    gen->current_class = NULL;

    append_str(gen, "\nint main(int argc, char** argv) {\n");
    gen->indent_level++;

    append_indent(gen);
    append_str(gen, "(void)argc;\n");
    append_indent(gen);
    append_str(gen, "(void)argv;\n\n");
    append_indent(gen);
    append_str(gen, "atexit(terra_arena_release);\n\n");

    if (has_language_main(gen)) {
        tess_stmt *entry = NULL;
        for (size_t i = 0; i < program->count; i++) {
            tess_stmt *stmt = program->items[i];
            if (stmt != NULL && stmt->kind == TESS_STMT_FN &&
                stmt->as.fn.name != NULL &&
                strcmp(stmt->as.fn.name, "main") == 0) {
                entry = stmt;
                break;
            }
        }
        append_indent(gen);
        if (entry != NULL && entry->as.fn.ret_type != NULL &&
            strcmp(entry->as.fn.ret_type, "null") != 0) {
            append_str(gen, "int __terra_status = terra_user_main();\n");
            append_indent(gen);
            append_str(gen, "terra_collect_cycles();\n");
            append_indent(gen);
            append_str(gen, "return __terra_status;\n");
        } else {
            append_str(gen, "terra_user_main();\n");
            append_indent(gen);
            append_str(gen, "terra_collect_cycles();\n");
            append_indent(gen);
            append_str(gen, "return 0;\n");
        }
    } else {
        for (size_t i = 0; i < program->count; i++) {
            tess_stmt *stmt = program->items[i];
            if (stmt && stmt->kind != TESS_STMT_CLASS &&
                !(stmt->kind == TESS_STMT_ASSIGN &&
                  stmt->as.assign.is_const)) {
                c99_codegen_stmt(gen, stmt);
            }
        }
        release_all_owned(gen);
        append_indent(gen);
        append_str(gen, "terra_collect_cycles();\n");
        append_str(gen, "\n");
        append_indent(gen);
        append_str(gen, "return 0;\n");
    }
    gen->indent_level--;
    append_indent(gen);
    append_str(gen, "}\n");
}


bool c99_codegen_init(c99_codegen *gen, size_t initial_capacity) {
    if (!gen) return false;
    
    gen->buffer = malloc(initial_capacity);
    if (!gen->buffer) return false;
    
    gen->capacity = initial_capacity;
    gen->size = 0;
    gen->indent_level = 0;
    gen->failed = false;
    gen->program = NULL;
    gen->current_class = NULL;
    gen->declared = NULL;
    gen->declared_count = 0;
    gen->declared_cap = 0;
    gen->var_names = NULL;
    gen->var_classes = NULL;
    gen->var_element_types = NULL;
    gen->var_count = 0;
    gen->var_cap = 0;
    gen->module_aliases = NULL;
    gen->module_targets = NULL;
    gen->module_alias_count = 0;
    gen->module_alias_cap = 0;
    gen->module = NULL;
    gen->runtime_used = 0;
    gen->in_function = false;
    gen->fn_returns_void = false;
    gen->owned_names = NULL;
    gen->owned_classes = NULL;
    gen->owned_released = NULL;
    gen->owned_stack = NULL;
    gen->owned_count = 0;
    gen->owned_cap = 0;
    gen->temp_counter = 0;
    gen->current_scope_body = NULL;
    gen->threaded = false;
    gen->uses_spawn = false;
    gen->spawn_next_id = 0;

    return true;
}

void c99_codegen_destroy(c99_codegen *gen) {
    if (!gen) return;
    if (gen->buffer) {
        free(gen->buffer);
        gen->buffer = NULL;
        gen->capacity = 0;
        gen->size = 0;
    }
    free(gen->declared);
    gen->declared = NULL;
    gen->declared_count = 0;
    gen->declared_cap = 0;
    /* Variable names and classes point into the AST arena; only the arrays
     * themselves are owned here. */
    free(gen->var_names);
    free(gen->var_classes);
    free(gen->var_element_types);
    gen->var_names = NULL;
    gen->var_classes = NULL;
    gen->var_element_types = NULL;
    gen->var_count = 0;
    gen->var_cap = 0;
    for (size_t i = 0; i < gen->module_alias_count; i++) {
        free(gen->module_aliases[i]);
        free(gen->module_targets[i]);
    }
    free(gen->module_aliases);
    free(gen->module_targets);
    gen->module_aliases = NULL;
    gen->module_targets = NULL;
    gen->module_alias_count = 0;
    gen->module_alias_cap = 0;
    free(gen->owned_names);
    free(gen->owned_classes);
    free(gen->owned_released);
    free(gen->owned_stack);
    gen->owned_names = NULL;
    gen->owned_classes = NULL;
    gen->owned_released = NULL;
    gen->owned_stack = NULL;
    gen->owned_count = 0;
    gen->owned_cap = 0;
}

/* Emit the runtime library block: shared includes always, each helper only
 * when the generated program references it. Call after the program body is
 * generated so that gen->runtime_used is complete. */
void c99_codegen_print_runtime_info(c99_codegen *gen) {
    if (!gen) return;

    append_str(gen, "/* Terra Runtime Library */\n");
    if (gen->freestanding) {
        append_str(gen, "#include <stdbool.h>\n#include <stdint.h>\n#include <stddef.h>\n\n");
        if (gen->runtime_used & RT_SECURE_ZERO)
            append_str(gen, "#if defined(_MSC_VER)\n#include <intrin.h>\n#endif\n");
        if (gen->program != NULL) {
            for (size_t i = 0; i < gen->program->count; i++) {
                tess_stmt *st = gen->program->items[i];
                if (st == NULL || st->kind != TESS_STMT_IMPORT ||
                    st->as.import.module == NULL ||
                    strcmp(st->as.import.module, "c") != 0 ||
                    !safe_header_name(st->as.import.path)) continue;
                append_str(gen, "#include <"); append_str(gen, st->as.import.path);
                append_str(gen, ">\n");
            }
            append_str(gen, "\n");
        }
        append_str(gen, "typedef struct { void *data; size_t len; } terra_slice;\n\n");
        if (gen->runtime_used & RT_SECURE_ZERO) {
            append_str(gen,
                "static inline void terra_secure_zero(terra_slice s){\n"
                "    volatile unsigned char *p=(volatile unsigned char*)s.data;\n"
                );
            if (gen->safe) {
                append_str(gen,
                    "    if(s.len != 0 && p == NULL){\n"
                    "#if defined(__GNUC__) || defined(__clang__)\n"
                    "        __builtin_trap();\n"
                    "#else\n"
                    "        for(;;){}\n"
                    "#endif\n"
                    "    }\n");
            } else {
                append_str(gen, "    if(p == NULL) return;\n");
            }
            append_str(gen,
                "    for(size_t i=0;i<s.len;i++) p[i]=0;\n"
                "#if (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)\n"
                "    __asm__ __volatile__(\"\" : : \"r\"(p) : \"memory\");\n"
                "#elif defined(_MSC_VER)\n"
                "    _ReadWriteBarrier();\n"
                "#endif\n"
                "}\n\n");
        }
        return;
    }
    append_str(gen, "#include <stdio.h>\n");
    append_str(gen, "#include <stdlib.h>\n");
    append_str(gen, "#include <string.h>\n");
    append_str(gen, "#include <stdbool.h>\n");
    append_str(gen, "#include <stdint.h>\n#include <stddef.h>\n#include <math.h>\n#include <ctype.h>\n\n");
    if (gen->runtime_used & RT_SECURE_ZERO)
        append_str(gen, "#if defined(_MSC_VER)\n#include <intrin.h>\n#endif\n");
    /* Imports add only quoted, validated system header names. Include them in
     * the generated translation unit so the C compiler type-checks FFI calls. */
    if (gen->program != NULL) {
        for (size_t i = 0; i < gen->program->count; i++) {
            tess_stmt *st = gen->program->items[i];
            if (st == NULL || st->kind != TESS_STMT_IMPORT ||
                st->as.import.module == NULL ||
                strcmp(st->as.import.module, "c") != 0 ||
                !safe_header_name(st->as.import.path)) continue;
            append_str(gen, "#include <");
            append_str(gen, st->as.import.path);
            append_str(gen, ">\n");
        }
        append_str(gen, "\n");
    }
    append_str(gen, "#include <errno.h>\n#include <limits.h>\n\n");
    append_str(gen, "typedef struct { void *data; size_t len; } terra_slice;\n\n");
    /* ABI assumptions the generated code relies on, checked at compile time. */
    append_str(gen,
        "typedef char terra_abi_pointer_size[sizeof(uintptr_t) == sizeof(void*) ? 1 : -1];\n"
        "typedef char terra_abi_char_bit[CHAR_BIT == 8 ? 1 : -1];\n"
        "typedef char terra_abi_size[sizeof(size_t) >= sizeof(uint32_t) ? 1 : -1];\n\n");
    /* Class init helpers may legitimately end up unused in a given program;
     * keep them out of -Wunused-function's way without dropping `static`. */
    append_str(gen,
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "#define TERRA_MAYBE_UNUSED __attribute__((unused))\n"
        "#define TERRA_NORETURN __attribute__((noreturn))\n"
        "#define TERRA_THREAD_LOCAL __thread\n"
        "#else\n"
        "#define TERRA_MAYBE_UNUSED\n"
        "#define TERRA_NORETURN\n"
        "#if defined(_MSC_VER)\n"
        "#define TERRA_THREAD_LOCAL __declspec(thread)\n"
        "#else\n"
        "#define TERRA_THREAD_LOCAL\n"
        "#endif\n"
        "#endif\n\n");
    /* Terra region arena: every Terra-owned heap allocation (class instances
     * and runtime strings) is served from here and released in one pass at
     * program exit. Nothing is freed early, so no Terra reference can dangle.
     * Foreign memory returned by imported C functions stays outside.
     * Reference counting for owned objects (see MEMORY_MODEL.md) keeps a
     * count plus a sentinel in the alignment padding in front of each counted
     * allocation. */
    append_fprintf(gen, "#define TERRA_ATOMIC_RC %d\n",
                   gen->threaded ? 1 : 0);
    append_fprintf(gen, "#define TERRA_HAS_STW %d\n",
                   gen->uses_spawn ? 1 : 0);
    append_str(gen,
        "typedef union TerraAlign { long double ld; void *p; long long ll; } TerraAlign;\n"
        "typedef struct TerraRCHeader {\n"
        "    size_t count;\n"
        "    size_t state;\n"
        "    void (*deinit)(void*);\n"
        "    size_t magic;\n"
        "    void (*children)(void*, void (*)(void*));\n"
        "    size_t trial;\n"
        "    size_t mark;\n"
        "    struct TerraRCHeader *next;\n"
        "    struct TerraRCHeader *prev;\n"
        "} TerraRCHeader;\n"
        "#define TERRA_RC_ALIVE ((size_t)1)\n"
        "#define TERRA_RC_DEAD ((size_t)0)\n"
        "#define TERRA_RC_MAGIC ((size_t)0x7EA5A11A)\n"
        "#define TERRA_RC_OFFSET ((sizeof(TerraRCHeader) + sizeof(TerraAlign) - 1) / sizeof(TerraAlign) * sizeof(TerraAlign))\n"
        "typedef struct TerraArenaChunk {\n"
        "    struct TerraArenaChunk *next;\n"
        "    size_t used;\n"
        "    size_t cap;\n"
        "    TerraAlign payload_align;\n"
        "} TerraArenaChunk;\n"
        "static TerraArenaChunk *terra_arena_head = NULL;\n"
        "TERRA_MAYBE_UNUSED static void terra_arena_release(void){\n"
        "    TerraArenaChunk *chunk = terra_arena_head;\n"
        "    while(chunk != NULL){\n"
        "        TerraArenaChunk *next = chunk->next;\n"
        "        free(chunk);\n"
        "        chunk = next;\n"
        "    }\n"
        "    terra_arena_head = NULL;\n"
        "}\n"
        "#if TERRA_ATOMIC_RC\n"
        "static int terra_arena_lock_state = 0;\n"
        "static void terra_arena_lock(void){ while(__atomic_exchange_n(&terra_arena_lock_state, 1, __ATOMIC_ACQUIRE)){ } }\n"
        "static void terra_arena_unlock(void){ __atomic_store_n(&terra_arena_lock_state, 0, __ATOMIC_RELEASE); }\n"
        "#else\n"
        "#define terra_arena_lock() ((void)0)\n"
        "#define terra_arena_unlock() ((void)0)\n"
        "#endif\n"
        "TERRA_MAYBE_UNUSED static void* terra_alloc(size_t bytes){\n"
        "    const size_t alignment = sizeof(TerraAlign);\n"
        "    if(bytes == 0) bytes = 1;\n"
        "    if(bytes > SIZE_MAX - (alignment - 1)) return NULL;\n"
        "    size_t need = (bytes + alignment - 1) / alignment * alignment;\n"
        "    terra_arena_lock();\n"
        "    TerraArenaChunk *chunk = terra_arena_head;\n"
        "    if(chunk == NULL || chunk->cap - chunk->used < need){\n"
        "        size_t cap = 65536;\n"
        "        if(cap < need) cap = need;\n"
        "        chunk = (TerraArenaChunk*)malloc(sizeof(TerraArenaChunk) + cap);\n"
        "        if(chunk == NULL){ terra_arena_unlock(); return NULL; }\n"
        "        chunk->next = terra_arena_head;\n"
        "        chunk->used = 0;\n"
        "        chunk->cap = cap;\n"
        "        terra_arena_head = chunk;\n"
        "    }\n"
        "    void* result = (unsigned char*)(chunk + 1) + chunk->used;\n"
        "    chunk->used += need;\n"
        "    terra_arena_unlock();\n"
        "    memset(result, 0, bytes);\n"
        "    return result;\n"
        "}\n"
        "TERRA_MAYBE_UNUSED static void* terra_calloc(size_t count, size_t size){\n"
        "    if(size != 0 && count > SIZE_MAX / size) return NULL;\n"
        "    return terra_alloc(count * size);\n"
        "}\n\n");
    if (gen->uses_spawn) {
        append_str(gen,
            "#include <pthread.h>\n"
            "#include <time.h>\n"
            "#include <unistd.h>\n"
            "TERRA_NORETURN static void terra_panic(const char* msg);\n"
            "/* Stop-the-world handshake for the cycle collector: spawned threads\n"
            " * park at safepoints while a collection is in progress. */\n"
            "static int terra_stw_requested = 0;\n"
            "static size_t terra_thread_count = 0;\n"
            "static size_t terra_threads_parked = 0;\n"
            "static pthread_mutex_t terra_stw_mutex = PTHREAD_MUTEX_INITIALIZER;\n"
            "static pthread_cond_t terra_stw_cond = PTHREAD_COND_INITIALIZER;\n"
            "TERRA_THREAD_LOCAL static int terra_thread_participant = 0;\n"
            "static void terra_thread_register(void){\n"
            "    pthread_mutex_lock(&terra_stw_mutex);\n"
            "    terra_thread_count++;\n"
            "    terra_thread_participant = 1;\n"
            "    pthread_mutex_unlock(&terra_stw_mutex);\n"
            "}\n"
            "static void terra_thread_unregister(void){\n"
            "    pthread_mutex_lock(&terra_stw_mutex);\n"
            "    terra_thread_participant = 0;\n"
            "    if(terra_thread_count > 0) terra_thread_count--;\n"
            "    pthread_cond_broadcast(&terra_stw_cond);\n"
            "    pthread_mutex_unlock(&terra_stw_mutex);\n"
            "}\n"
            "TERRA_MAYBE_UNUSED static void terra_safepoint(void){\n"
            "    if(!terra_thread_participant) return;\n"
            "    if(__atomic_load_n(&terra_stw_requested, __ATOMIC_ACQUIRE) == 0) return;\n"
            "    pthread_mutex_lock(&terra_stw_mutex);\n"
            "    terra_threads_parked++;\n"
            "    pthread_cond_broadcast(&terra_stw_cond);\n"
            "    while(__atomic_load_n(&terra_stw_requested, __ATOMIC_ACQUIRE) != 0)\n"
            "        pthread_cond_wait(&terra_stw_cond, &terra_stw_mutex);\n"
            "    terra_threads_parked--;\n"
            "    pthread_mutex_unlock(&terra_stw_mutex);\n"
            "}\n"
            "/* Best effort: give up after a short deadline so a thread blocked in\n"
            " * I/O cannot deadlock the collector. */\n"
            "static bool terra_stw_begin(void){\n"
            "    __atomic_store_n(&terra_stw_requested, 1, __ATOMIC_RELEASE);\n"
            "    struct timespec deadline;\n"
            "    clock_gettime(CLOCK_REALTIME, &deadline);\n"
            "    deadline.tv_nsec += 100 * 1000 * 1000;\n"
            "    if(deadline.tv_nsec >= 1000000000){ deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }\n"
            "    pthread_mutex_lock(&terra_stw_mutex);\n"
            "    bool ok = false;\n"
            "    size_t expected = terra_thread_count - (terra_thread_participant ? 1 : 0);\n"
            "    while(terra_threads_parked < expected){\n"
            "        if(pthread_cond_timedwait(&terra_stw_cond, &terra_stw_mutex, &deadline) != 0) break;\n"
            "    }\n"
            "    ok = terra_threads_parked >= expected;\n"
            "    if(!ok){\n"
            "        __atomic_store_n(&terra_stw_requested, 0, __ATOMIC_RELEASE);\n"
            "        pthread_cond_broadcast(&terra_stw_cond);\n"
            "    }\n"
            "    pthread_mutex_unlock(&terra_stw_mutex);\n"
            "    return ok;\n"
            "}\n"
            "static void terra_stw_end(void){\n"
            "    pthread_mutex_lock(&terra_stw_mutex);\n"
            "    __atomic_store_n(&terra_stw_requested, 0, __ATOMIC_RELEASE);\n"
            "    pthread_cond_broadcast(&terra_stw_cond);\n"
            "    pthread_mutex_unlock(&terra_stw_mutex);\n"
            "}\n"
            );
        append_str(gen,
            "typedef struct TerraThread {\n"
            "    size_t magic;\n"
            "    pthread_t id;\n"
            "    void* args;\n"
            "    void (*run)(void*);\n"
            "    void (*drop)(void*);\n"
            "} TerraThread;\n"
            "#define TERRA_THREAD_MAGIC ((size_t)0x54485244)\n"
            "static void* terra_thread_main(void* raw){\n"
            "    TerraThread* t = (TerraThread*)raw;\n"
            "    terra_thread_register();\n"
            "    t->run(t->args);\n"
            "    if(t->drop != NULL) t->drop(t->args);\n"
            "    terra_thread_unregister();\n"
            "    return NULL;\n"
            "}\n"
            "TERRA_MAYBE_UNUSED static void* terra_spawn(void (*run)(void*), void (*drop)(void*), void* args, size_t size){\n"
            "    TerraThread* t = (TerraThread*)terra_alloc(sizeof *t);\n"
            "    if(t == NULL) return NULL;\n"
            "    t->magic = TERRA_THREAD_MAGIC;\n"
            "    t->run = run;\n"
            "    t->drop = drop;\n"
            "    t->args = terra_alloc(size == 0 ? 1 : size);\n"
            "    if(t->args == NULL) return NULL;\n"
            "    if(size != 0) memcpy(t->args, args, size);\n"
            "    if(pthread_create(&t->id, NULL, terra_thread_main, t) != 0) return NULL;\n"
            "    return t;\n"
            "}\n"
            "TERRA_MAYBE_UNUSED static void terra_join(void* handle){\n"
            "    if(handle == NULL) return;\n"
            "    if(((TerraThread*)handle)->magic != TERRA_THREAD_MAGIC) terra_panic(\"wait() on a non-thread handle\");\n"
            "    pthread_join(((TerraThread*)handle)->id, NULL);\n"
            "}\n"
            "typedef struct TerraTask {\n"
            "    size_t magic;\n"
            "    void (*run)(void*);\n"
            "    void (*drop)(void*);\n"
            "    void* args;\n"
            "    void* result;\n"
            "    size_t result_size;\n"
            "    int waited;\n"
            "    int done;\n"
            "    pthread_mutex_t lock;\n"
            "    pthread_cond_t cond;\n"
            "    struct TerraTask* next;\n"
            "} TerraTask;\n"
            "#define TERRA_TASK_MAGIC ((size_t)0x5441534B)\n"
            "#define TERRA_POOL_MAX 64\n"
            "static pthread_mutex_t terra_pool_lock = PTHREAD_MUTEX_INITIALIZER;\n"
            "static pthread_cond_t terra_pool_work = PTHREAD_COND_INITIALIZER;\n"
            "static TerraTask* terra_pool_head = NULL;\n"
            "static TerraTask* terra_pool_tail = NULL;\n"
            "static pthread_t terra_pool_ids[TERRA_POOL_MAX];\n"
            "static size_t terra_pool_workers = 0;\n"
            "static int terra_pool_stop = 0;\n"
            "static pthread_once_t terra_pool_once = PTHREAD_ONCE_INIT;\n"
            "TERRA_THREAD_LOCAL static int terra_is_worker = 0;\n"
            "static void terra_task_execute(TerraTask* t){\n"
            "    terra_thread_register();\n"
            "    t->run(t);\n"
            "    if(t->drop != NULL) t->drop(t->args);\n"
            "    terra_thread_unregister();\n"
            "    pthread_mutex_lock(&t->lock);\n"
            "    t->done = 1;\n"
            "    pthread_cond_signal(&t->cond);\n"
            "    pthread_mutex_unlock(&t->lock);\n"
            "}\n"
            "static void* terra_pool_worker(void* raw){\n"
            "    (void)raw;\n"
            "    terra_is_worker = 1;\n"
            "    for(;;){\n"
            "        pthread_mutex_lock(&terra_pool_lock);\n"
            "        while(terra_pool_head == NULL && !terra_pool_stop)\n"
            "            pthread_cond_wait(&terra_pool_work, &terra_pool_lock);\n"
            "        if(terra_pool_head == NULL){ pthread_mutex_unlock(&terra_pool_lock); break; }\n"
            "        TerraTask* t = terra_pool_head;\n"
            "        terra_pool_head = t->next;\n"
            "        if(terra_pool_head == NULL) terra_pool_tail = NULL;\n"
            "        pthread_mutex_unlock(&terra_pool_lock);\n"
            "        terra_task_execute(t);\n"
            "    }\n"
            "    return NULL;\n"
            "}\n"
            );
        append_str(gen,
            "static void terra_pool_shutdown(void){\n"
            "    pthread_mutex_lock(&terra_pool_lock);\n"
            "    terra_pool_stop = 1;\n"
            "    pthread_cond_broadcast(&terra_pool_work);\n"
            "    pthread_mutex_unlock(&terra_pool_lock);\n"
            "    for(size_t i = 0; i < terra_pool_workers; i++) pthread_join(terra_pool_ids[i], NULL);\n"
            "}\n"
            "static void terra_pool_init(void){\n"
            "    long cpus = sysconf(_SC_NPROCESSORS_ONLN);\n"
            "    size_t n = cpus > 0 ? (size_t)cpus : 4;\n"
            "    if(n > TERRA_POOL_MAX) n = TERRA_POOL_MAX;\n"
            "    if(n < 1) n = 1;\n"
            "    for(size_t i = 0; i < n; i++){\n"
            "        if(pthread_create(&terra_pool_ids[terra_pool_workers], NULL, terra_pool_worker, NULL) == 0)\n"
            "            terra_pool_workers++;\n"
            "    }\n"
            "    atexit(terra_pool_shutdown);\n"
            "}\n"
            );
        append_str(gen,
            "TERRA_MAYBE_UNUSED static void* terra_task_start(void (*run)(void*), void (*drop)(void*), void* args, size_t size){\n"
            "    pthread_once(&terra_pool_once, terra_pool_init);\n"
            "    TerraTask* t = (TerraTask*)terra_alloc(sizeof *t);\n"
            "    if(t == NULL) return NULL;\n"
            "    t->magic = TERRA_TASK_MAGIC;\n"
            "    t->run = run;\n"
            "    t->drop = drop;\n"
            "    t->result = NULL;\n"
            "    t->result_size = 0;\n"
            "    t->waited = 0;\n"
            "    t->done = 0;\n"
            "    t->next = NULL;\n"
            "    pthread_mutex_init(&t->lock, NULL);\n"
            "    pthread_cond_init(&t->cond, NULL);\n"
            "    t->args = terra_alloc(size == 0 ? 1 : size);\n"
            "    if(t->args == NULL) return NULL;\n"
            "    if(size != 0) memcpy(t->args, args, size);\n"
            "    pthread_mutex_lock(&terra_pool_lock);\n"
            "    if(terra_pool_tail != NULL) terra_pool_tail->next = t; else terra_pool_head = t;\n"
            "    terra_pool_tail = t;\n"
            "    pthread_cond_signal(&terra_pool_work);\n"
            "    pthread_mutex_unlock(&terra_pool_lock);\n"
            "    return t;\n"
            "}\n"
            "/* A worker awaiting a task that is still queued can starve it: run\n"
            " * queued tasks until the awaited one is done. */\n"
            "static void terra_task_help(TerraTask* awaited){\n"
            "    for(;;){\n"
            "        pthread_mutex_lock(&awaited->lock);\n"
            "        int done = awaited->done;\n"
            "        pthread_mutex_unlock(&awaited->lock);\n"
            "        if(done) return;\n"
            "        pthread_mutex_lock(&terra_pool_lock);\n"
            "        TerraTask* t = terra_pool_head;\n"
            "        if(t == NULL){ pthread_mutex_unlock(&terra_pool_lock); return; }\n"
            "        terra_pool_head = t->next;\n"
            "        if(terra_pool_head == NULL) terra_pool_tail = NULL;\n"
            "        pthread_mutex_unlock(&terra_pool_lock);\n"
            "        terra_task_execute(t);\n"
            "    }\n"
            "}\n"
            );
        append_str(gen,
            "TERRA_MAYBE_UNUSED static void* terra_task_wait(void* handle){\n"
            "    if(handle == NULL) terra_panic(\"await on a task that was never started\");\n"
            "    TerraTask* t = (TerraTask*)handle;\n"
            "    if(t->magic != TERRA_TASK_MAGIC) terra_panic(\"await on a non-task value\");\n"
            "    if(t->waited) terra_panic(\"task awaited twice\");\n"
            "    t->waited = 1;\n"
            "    if(terra_is_worker) terra_task_help(t);\n"
            "    pthread_mutex_lock(&t->lock);\n"
            "    while(!t->done) pthread_cond_wait(&t->cond, &t->lock);\n"
            "    pthread_mutex_unlock(&t->lock);\n"
            "    return t->result;\n"
            "}\n"
            "TERRA_MAYBE_UNUSED static void* terra_task_get(void* handle, size_t size){\n"
            "    TerraTask* t = (TerraTask*)handle;\n"
            "    void* result = terra_task_wait(handle);\n"
            "    if(result == NULL) terra_panic(\"task produced no result\");\n"
            "    if(t->result_size != size) terra_panic(\"task result type mismatch\");\n"
            "    return result;\n"
            "}\n"
            "#define TERRA_AWAIT(task, type) (*(type*)terra_task_get((task), sizeof(type)))\n"
            "typedef struct TerraChannelNode { struct TerraChannelNode* next; size_t size; unsigned char data[]; } TerraChannelNode;\n"
            "typedef struct TerraChannel { pthread_mutex_t lock; pthread_cond_t not_empty; pthread_cond_t not_full; TerraChannelNode* head; TerraChannelNode* tail; size_t capacity; size_t count; int closed; } TerraChannel;\n"
            "TERRA_MAYBE_UNUSED static void* terra_channel_new(size_t capacity){\n"
            "    TerraChannel* ch = (TerraChannel*)terra_alloc(sizeof *ch);\n"
            "    if(ch == NULL) return NULL;\n"
            "    pthread_mutex_init(&ch->lock, NULL);\n"
            "    pthread_cond_init(&ch->not_empty, NULL);\n"
            "    pthread_cond_init(&ch->not_full, NULL);\n"
            "    ch->head = NULL;\n"
            "    ch->tail = NULL;\n"
            "    ch->capacity = capacity;\n"
            "    ch->count = 0;\n"
            "    ch->closed = 0;\n"
            "    return ch;\n"
            "}\n"
            "TERRA_MAYBE_UNUSED static void terra_channel_send(void* raw, void* value, size_t size){\n"
            "    TerraChannel* ch = (TerraChannel*)raw;\n"
            "    TerraChannelNode* node = (TerraChannelNode*)terra_alloc(sizeof *node + size);\n"
            "    if(node == NULL) terra_panic(\"out of memory\");\n"
            "    node->next = NULL;\n"
            "    node->size = size;\n"
            "    memcpy(node->data, value, size);\n"
            "    pthread_mutex_lock(&ch->lock);\n"
            "    while(ch->capacity != 0 && ch->count >= ch->capacity && !ch->closed)\n"
            "        pthread_cond_wait(&ch->not_full, &ch->lock);\n"
            "    if(ch->closed){ pthread_mutex_unlock(&ch->lock); terra_panic(\"send on closed channel\"); }\n"
            "    if(ch->tail != NULL) ch->tail->next = node; else ch->head = node;\n"
            "    ch->tail = node;\n"
            "    ch->count++;\n"
            "    pthread_cond_signal(&ch->not_empty);\n"
            "    pthread_mutex_unlock(&ch->lock);\n"
            "}\n"
            "TERRA_MAYBE_UNUSED static void* terra_channel_recv(void* raw, size_t size){\n"
            "    TerraChannel* ch = (TerraChannel*)raw;\n"
            "    pthread_mutex_lock(&ch->lock);\n"
            "    while(ch->head == NULL && !ch->closed) pthread_cond_wait(&ch->not_empty, &ch->lock);\n"
            "    if(ch->head == NULL){ pthread_mutex_unlock(&ch->lock); terra_panic(\"receive on closed channel\"); }\n"
            "    TerraChannelNode* node = ch->head;\n"
            "    ch->head = node->next;\n"
            "    if(ch->head == NULL) ch->tail = NULL;\n"
            "    ch->count--;\n"
            "    pthread_cond_signal(&ch->not_full);\n"
            "    pthread_mutex_unlock(&ch->lock);\n"
            "    void* out = terra_alloc(size == 0 ? 1 : size);\n"
            "    if(out == NULL) return NULL;\n"
            "    memcpy(out, node->data, size < node->size ? size : node->size);\n"
            "    return out;\n"
            "}\n"
            "#define TERRA_CHANNEL_RECV(ch, type) (*(type*)terra_channel_recv((ch), sizeof(type)))\n"
            "TERRA_MAYBE_UNUSED static void terra_channel_close(void* raw){\n"
            "    TerraChannel* ch = (TerraChannel*)raw;\n"
            "    pthread_mutex_lock(&ch->lock);\n"
            "    ch->closed = 1;\n"
            "    pthread_cond_broadcast(&ch->not_empty);\n"
            "    pthread_cond_broadcast(&ch->not_full);\n"
            "    pthread_mutex_unlock(&ch->lock);\n"
            "}\n");
    }
    append_str(gen, "\n");
    append_str(gen,
        "static TerraRCHeader* terra_rc_header(void* obj){\n"
        "    return (TerraRCHeader*)((unsigned char*)obj - TERRA_RC_OFFSET);\n"
        "}\n"
        "#if TERRA_ATOMIC_RC\n"
        "#define TERRA_RC_LOAD(field) __atomic_load_n(&(field), __ATOMIC_ACQUIRE)\n"
        "#define TERRA_RC_STORE(field, value) __atomic_store_n(&(field), (value), __ATOMIC_RELEASE)\n"
        "static int terra_rc_lock_state = 0;\n"
        "static void terra_rc_lock(void){ while(__atomic_exchange_n(&terra_rc_lock_state, 1, __ATOMIC_ACQUIRE)){ } }\n"
        "static void terra_rc_unlock(void){ __atomic_store_n(&terra_rc_lock_state, 0, __ATOMIC_RELEASE); }\n"
        "#else\n"
        "#define TERRA_RC_LOAD(field) (field)\n"
        "#define TERRA_RC_STORE(field, value) ((field) = (value))\n"
        "#define terra_rc_lock() ((void)0)\n"
        "#define terra_rc_unlock() ((void)0)\n"
        "#endif\n"
        "static bool terra_rc_is_counted(void* obj){\n"
        "    TerraRCHeader* h = terra_rc_header(obj);\n"
        "    size_t count = TERRA_RC_LOAD(h->count);\n"
        "    return TERRA_RC_LOAD(h->magic) == TERRA_RC_MAGIC &&\n"
        "           TERRA_RC_LOAD(h->state) == TERRA_RC_ALIVE &&\n"
        "           count != 0 && count <= ((size_t)1 << 48);\n"
        "}\n"
        "static TerraRCHeader* terra_rc_objects = NULL;\n"
        "static size_t terra_rc_object_count = 0;\n"
        "static size_t terra_rc_collect_at = 64;\n"
        "static size_t terra_rc_mark_changed = 0;\n"
        "static void terra_collect_cycles(void);\n"
        "static void terra_rc_register(TerraRCHeader* h){\n"
        "    terra_rc_lock();\n"
        "    h->prev = NULL;\n"
        "    h->next = terra_rc_objects;\n"
        "    if(terra_rc_objects != NULL) terra_rc_objects->prev = h;\n"
        "    terra_rc_objects = h;\n"
        "    terra_rc_object_count++;\n"
        "    bool need_collect = terra_rc_object_count > terra_rc_collect_at;\n"
        "    terra_rc_unlock();\n"
        "#if TERRA_ATOMIC_RC\n"
        "    /* With threads running, collection waits for a quiescent point. */\n"
        "    (void)need_collect;\n"
        "#else\n"
        "    if(need_collect) terra_collect_cycles();\n"
        "#endif\n"
        "}\n"
        "static void terra_rc_unregister(TerraRCHeader* h){\n"
        "    terra_rc_lock();\n"
        "    if(h->prev != NULL) h->prev->next = h->next;\n"
        "    else terra_rc_objects = h->next;\n"
        "    if(h->next != NULL) h->next->prev = h->prev;\n"
        "    h->next = NULL;\n"
        "    h->prev = NULL;\n"
        "    if(terra_rc_object_count > 0) terra_rc_object_count--;\n"
        "    terra_rc_unlock();\n"
        "}\n");
    append_str(gen,
        "TERRA_MAYBE_UNUSED static void* terra_rc_alloc(size_t bytes, void (*deinit)(void*), void (*children)(void*, void (*)(void*))){\n"
        "    if(bytes > SIZE_MAX - TERRA_RC_OFFSET) return NULL;\n"
        "    unsigned char* base = (unsigned char*)terra_alloc(bytes + TERRA_RC_OFFSET);\n"
        "    if(base == NULL) return NULL;\n"
        "    TerraRCHeader* h = (TerraRCHeader*)base;\n"
        "    h->count = 1;\n"
        "    h->state = TERRA_RC_ALIVE;\n"
        "    h->deinit = deinit;\n"
        "    h->magic = TERRA_RC_MAGIC;\n"
        "    h->children = children;\n"
        "    h->trial = 0;\n"
        "    h->mark = 0;\n"
        "    terra_rc_register(h);\n"
        "    return base + TERRA_RC_OFFSET;\n"
        "}\n"
        "TERRA_MAYBE_UNUSED static void* terra_rc_calloc(size_t count, size_t size, void (*deinit)(void*), void (*children)(void*, void (*)(void*))){\n"
        "    if(size != 0 && count > SIZE_MAX / size) return NULL;\n"
        "    return terra_rc_alloc(count * size, deinit, children);\n"
        "}\n"
        "TERRA_MAYBE_UNUSED static void* terra_rc_retain(void* obj){\n"
        "    if(obj == NULL) return NULL;\n"
        "    TerraRCHeader* h = terra_rc_header(obj);\n"
        "    if(TERRA_RC_LOAD(h->magic) != TERRA_RC_MAGIC) return obj;\n"
        "#if TERRA_ATOMIC_RC\n"
        "    size_t count = TERRA_RC_LOAD(h->count);\n"
        "    while(count != 0 && count <= ((size_t)1 << 48)){\n"
        "        if(__atomic_compare_exchange_n(&h->count, &count, count + 1, 0,\n"
        "                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;\n"
        "    }\n"
        "#else\n"
        "    if(h->count != 0 && h->count < SIZE_MAX) h->count++;\n"
        "#endif\n"
        "    return obj;\n"
        "}\n"
        "TERRA_MAYBE_UNUSED static void terra_rc_release(void* obj){\n"
        "    if(obj == NULL || !terra_rc_is_counted(obj)) return;\n"
        "    TerraRCHeader* h = terra_rc_header(obj);\n"
        "#if TERRA_ATOMIC_RC\n"
        "    size_t old = __atomic_fetch_sub(&h->count, 1, __ATOMIC_ACQ_REL);\n"
        "    if(old != 1) return;\n"
        "#else\n"
        "    h->count--;\n"
        "    if(h->count != 0) return;\n"
        "#endif\n"
        "    TERRA_RC_STORE(h->state, TERRA_RC_DEAD);\n"
        "    terra_rc_unregister(h);\n"
        "    if(h->deinit != NULL) h->deinit(obj);\n"
        "}\n"
        "TERRA_MAYBE_UNUSED static size_t terra_rc_count(void* obj){\n"
        "    if(obj == NULL || !terra_rc_is_counted(obj)) return 0;\n"
        "    return terra_rc_header(obj)->count;\n"
        "}\n"
        "/* Initialize an RC header for an object whose storage is a stack slot.\n"
        " * It is not registered with the collector: it cannot outlive the frame. */\n"
        "TERRA_MAYBE_UNUSED static void terra_rc_init_stack(void* base, void (*deinit)(void*), void (*children)(void*, void (*)(void*))){\n"
        "    TerraRCHeader* h = (TerraRCHeader*)base;\n"
        "    h->count = 1;\n"
        "    h->state = TERRA_RC_ALIVE;\n"
        "    h->deinit = deinit;\n"
        "    h->children = children;\n"
        "    h->magic = TERRA_RC_MAGIC;\n"
        "    h->trial = 0;\n"
        "    h->mark = 0;\n"
        "    h->next = NULL;\n"
        "    h->prev = NULL;\n"
        "}\n"
        "/* Weak references: a weak pointer does not own a reference. Borrowing\n"
        " * returns NULL once the object was finalized; ownership is established\n"
        " * by the destination (a local or a field) retaining the value. */\n"
        "TERRA_MAYBE_UNUSED static void* terra_weak_borrow(void* obj){\n"
        "    if(obj == NULL) return NULL;\n");
    append_str(gen,
        "    TerraRCHeader* h = terra_rc_header(obj);\n"
        "    if(h->magic != TERRA_RC_MAGIC || h->state != TERRA_RC_ALIVE) return NULL;\n"
        "    return obj;\n"
        "}\n"
        "static void terra_rc_trial_decrement(void* child){\n"
        "    if(child == NULL) return;\n"
        "    TerraRCHeader* h = terra_rc_header(child);\n"
        "    if(h->magic == TERRA_RC_MAGIC && h->state == TERRA_RC_ALIVE && h->trial > 0) h->trial--;\n"
        "}\n"
        "static void terra_rc_mark_visit(void* child){\n"
        "    if(child == NULL) return;\n"
        "    TerraRCHeader* h = terra_rc_header(child);\n"
        "    if(h->magic == TERRA_RC_MAGIC && h->state == TERRA_RC_ALIVE && !h->mark){\n"
        "        h->mark = 1;\n"
        "        terra_rc_mark_changed = 1;\n"
        "    }\n"
        "}\n"
        "/* Trial-deletion cycle collector. The RC counts are the roots: after\n"
        " * subtracting every internal edge, an object with a positive remainder\n"
        " * is referenced from outside, so everything reachable from it is live.\n"
        " * The rest are unreachable cycles: finalize them once and unregister. */\n"
        "TERRA_MAYBE_UNUSED static void terra_collect_cycles(void){\n"
        "#if TERRA_HAS_STW\n"
        "    /* Spawned threads exist: stop them at safepoints first. If one\n"
        "     * cannot park in time, skip this pass instead of racing. */\n"
        "    if(!terra_stw_begin()) return;\n"
        "#endif\n"
        "    TerraRCHeader* h;\n"
        "    for(h = terra_rc_objects; h != NULL; h = h->next){ h->trial = h->count; h->mark = 0; }\n"
        "    for(h = terra_rc_objects; h != NULL; h = h->next)\n"
        "        if(h->children != NULL) h->children((void*)((unsigned char*)h + TERRA_RC_OFFSET), terra_rc_trial_decrement);\n"
        "    for(h = terra_rc_objects; h != NULL; h = h->next)\n"
        "        if(h->trial > 0) h->mark = 1;\n"
        "    do {\n"
        "        terra_rc_mark_changed = 0;\n"
        "        for(h = terra_rc_objects; h != NULL; h = h->next)\n"
        "            if(h->mark && h->children != NULL) h->children((void*)((unsigned char*)h + TERRA_RC_OFFSET), terra_rc_mark_visit);\n"
        "    } while(terra_rc_mark_changed != 0);\n"
        "    TerraRCHeader* live = NULL;\n"
        "    TerraRCHeader* garbage = NULL;\n"
        "    h = terra_rc_objects;\n"
        "    while(h != NULL){\n"
        "        TerraRCHeader* next = h->next;\n"
        "        h->next = NULL;\n"
        "        h->prev = NULL;\n"
        "        if(!h->mark){ h->state = TERRA_RC_DEAD; h->next = garbage; garbage = h; }\n"
        "        else { h->next = live; if(live != NULL) live->prev = h; live = h; }\n"
        "        h = next;\n"
        "    }\n"
        "    terra_rc_objects = live;\n"
        "    while(garbage != NULL){\n"
        "        TerraRCHeader* next = garbage->next;\n"
        "        if(garbage->deinit != NULL) garbage->deinit((void*)((unsigned char*)garbage + TERRA_RC_OFFSET));\n"
        "        garbage = next;\n"
        "    }\n"
        "    terra_rc_object_count = 0;\n"
        "    for(h = terra_rc_objects; h != NULL; h = h->next) terra_rc_object_count++;\n"
        "    terra_rc_collect_at = terra_rc_object_count * 2 + 64;\n"
        "#if TERRA_HAS_STW\n"
        "    terra_stw_end();\n"
        "#endif\n"
        "}\n\n");
    if (gen->runtime_used & RT_PUT_INT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void put_int(long long v){ printf(\"%lld\\n\", v); }\n");
    }
    if (gen->runtime_used & RT_PUT_FLOAT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void put_float(double v){ printf(\"%g\\n\", v); }\n");
    }
    if (gen->runtime_used & RT_PUT_STR) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void put_str(const char* s){ printf(\"%s\\n\", s ? s : \"(null)\"); }\n");
    }
    if (gen->runtime_used & RT_PANIC) {
        /* A runtime check failure means the program already violated an
         * invariant. Recovery is not offered: terminate immediately so code
         * cannot continue in a compromised state, and mark the function
         * noreturn so the C compiler does not assume it returns. */
        append_str(gen,
            "TERRA_MAYBE_UNUSED TERRA_NORETURN static void terra_panic(const char* msg){ fprintf(stderr, \"runtime error: %s\\n\", msg); abort(); }\n");
    }
    /* Native recursion is bounded: C does not check the stack, so a runaway
     * recursion would otherwise crash with a signal instead of a diagnostic.
     * Every generated Terra function enters and leaves this counter. */
    append_str(gen,
        "#define TERRA_MAX_STACK_DEPTH 1024\n"
        "TERRA_THREAD_LOCAL static size_t terra_stack_depth = 0;\n"
        "TERRA_MAYBE_UNUSED static void terra_enter(void){\n"
        "    if(++terra_stack_depth > TERRA_MAX_STACK_DEPTH) terra_panic(\"call stack depth exceeded\");\n"
        "}\n"
        "TERRA_MAYBE_UNUSED static void terra_leave(void){\n"
        "    if(terra_stack_depth > 0) terra_stack_depth--;\n"
        "}\n");
    if (gen->runtime_used & RT_SECURE_ZERO) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void terra_secure_zero(terra_slice s){\n"
            "    volatile unsigned char *p=(volatile unsigned char*)s.data;\n"
            );
        if (gen->safe) {
            append_str(gen,
                "    if(s.len != 0 && p == NULL) terra_panic(\"invalid secure_zero slice\");\n");
        } else {
            append_str(gen, "    if(p == NULL) return;\n");
        }
        append_str(gen,
            "    for(size_t i=0;i<s.len;i++) p[i]=0;\n"
            "#if (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)\n"
            "    __asm__ __volatile__(\"\" : : \"r\"(p) : \"memory\");\n"
            "#elif defined(_MSC_VER)\n"
            "    _ReadWriteBarrier();\n"
            "#endif\n"
            "}\n");
    }
    if (gen->safe) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void* terra_safe_nonnull(void* p){ if(p == NULL) terra_panic(\"null class reference\"); return p; }\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_narrow(long long value, long long min_value, long long max_value){\n"
            "    if(value < min_value || value > max_value) terra_panic(\"integer conversion out of range\");\n"
            "    return value;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_unsigned_to_signed_narrow(unsigned long long value, long long max_value){ if(value > (unsigned long long)max_value) terra_panic(\"integer conversion out of range\"); return (long long)value; }\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_float_narrow(double value, long long min_value, long long max_value){\n"
            "    if(!isfinite(value) || value >= (double)max_value + 1.0 || (min_value == LLONG_MIN ? value < (double)min_value : value <= (double)min_value - 1.0)) terra_panic(\"integer conversion out of range\");\n"
            "    return (long long)value;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_unsigned_narrow(unsigned long long value, unsigned long long max_value){ if(value > max_value) terra_panic(\"integer conversion out of range\"); return value; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_signed_to_unsigned(long long value, unsigned long long max_value){ if(value < 0 || (unsigned long long)value > max_value) terra_panic(\"integer conversion out of range\"); return (unsigned long long)value; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_float_unsigned_narrow(double value, unsigned long long max_value){ if(!isfinite(value) || value < 0.0 || value >= (double)max_value + 1.0) terra_panic(\"integer conversion out of range\"); return (unsigned long long)value; }\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void* terra_safe_calloc(size_t count, size_t size){\n"
            "    if(size != 0 && count > SIZE_MAX / size) terra_panic(\"allocation size overflow\");\n"
            "    void* p = terra_calloc(count, size);\n"
            "    if(p == NULL) terra_panic(\"out of memory\");\n"
            "    return p;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void* terra_safe_rc_calloc(size_t count, size_t size, void (*deinit)(void*), void (*children)(void*, void (*)(void*))){\n"
            "    if(size != 0 && count > SIZE_MAX / size) terra_panic(\"allocation size overflow\");\n"
            "    void* p = terra_rc_calloc(count, size, deinit, children);\n"
            "    if(p == NULL) terra_panic(\"out of memory\");\n"
            "    return p;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_index_signed(long long i){ return i; }\n"
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_index_unsigned(unsigned long long i){ if(i > (unsigned long long)LLONG_MAX) terra_panic(\"index out of range\"); return (long long)i; }\n"
            "TERRA_MAYBE_UNUSED static inline long long terra_check_index(long long i, size_t n){\n"
            "    if(i < 0 || (unsigned long long)i >= (unsigned long long)n) terra_panic(\"index out of range\");\n"
            "    return i;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void* terra_safe_slice_index(terra_slice s, long long i, size_t element_size){\n"
            "    if(i < 0 || (uint64_t)i >= s.len || s.data == NULL || element_size == 0) terra_panic(\"slice index out of range\");\n"
            "    size_t index = (size_t)i;\n"
            "    if(index > SIZE_MAX / element_size) terra_panic(\"slice offset overflow\");\n"
            "    return (unsigned char*)s.data + index * element_size;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline terra_slice terra_safe_slice_range(terra_slice source, long long start, long long end, bool has_end, size_t element_size){\n"
            "    if(source.len > (size_t)LLONG_MAX || start < 0 || element_size == 0 || (source.len != 0 && source.data == NULL)) terra_panic(\"slice bounds out of range\");\n"
            "    if(!has_end) end = (long long)source.len;\n"
            "    if(end < start || (uint64_t)end > source.len) terra_panic(\"slice bounds out of range\");\n"
            "    size_t offset = (size_t)start;\n"
            "    if(offset > SIZE_MAX / element_size) terra_panic(\"slice offset overflow\");\n"
            "    void* data = source.data;\n"
            "    if(offset != 0) data = (unsigned char*)data + offset * element_size;\n"
            "    return (terra_slice){ .data = data, .len = (size_t)(end - start) };\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline terra_slice terra_safe_string_range(const char* source, long long start, long long end, bool has_end){\n"
            "    if(!source) source = \"\";\n"
            "    size_t length = strlen(source);\n"
            "    if(length > (size_t)LLONG_MAX || start < 0) terra_panic(\"string slice bounds out of range\");\n"
            "    if(!has_end) end = (long long)length;\n"
            "    if(end < start || (uint64_t)end > length) terra_panic(\"string slice bounds out of range\");\n"
            "    return (terra_slice){ .data = (void*)(source + start), .len = (size_t)(end - start) };\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void terra_check_slice(long long start, long long end, size_t n){\n"
            "    if(start < 0 || end < start || (unsigned long long)end > (unsigned long long)n) terra_panic(\"slice bounds out of range\");\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_neg(long long a){\n"
            "    if(a == LLONG_MIN) terra_panic(\"integer overflow\");\n"
            "    return -a;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_shift_count(long long value, unsigned width){\n"
            "    if(value < 0 || (unsigned long long)value >= width) terra_panic(\"shift count out of range\");\n"
            "    return value;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_ushift_count(unsigned long long value, unsigned width){\n"
            "    if(value >= width) terra_panic(\"shift count out of range\");\n"
            "    return (long long)value;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_add(long long a, long long b){\n"
            "    if((b > 0 && a > LLONG_MAX - b) || (b < 0 && a < LLONG_MIN - b)) terra_panic(\"integer overflow\");\n"
            "    return a + b;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_sub(long long a, long long b){\n"
            "    if((b < 0 && a > LLONG_MAX + b) || (b > 0 && a < LLONG_MIN + b)) terra_panic(\"integer overflow\");\n"
            "    return a - b;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_mul(long long a, long long b){\n"
            "    if(a > 0){\n"
            "        if((b > 0 && a > LLONG_MAX / b) ||\n"
            "           (b < 0 && b < LLONG_MIN / a)) terra_panic(\"integer overflow\");\n"
            "    } else if(a < 0){\n"
            "        if((b > 0 && a < LLONG_MIN / b) ||\n"
            "           (b < 0 && b < LLONG_MAX / a)) terra_panic(\"integer overflow\");\n"
            "    }\n"
            "    return a * b;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_div(long long a, long long b){\n"
            "    if(b == 0) terra_panic(\"division by zero\");\n"
            "    if(a == LLONG_MIN && b == -1) terra_panic(\"integer overflow\");\n"
            "    return a / b;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_mod(long long a, long long b){\n"
            "    if(b == 0) terra_panic(\"modulo by zero\");\n"
            "    if(a == LLONG_MIN && b == -1) terra_panic(\"integer overflow\");\n"
            "    return a % b;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_div_narrow(long long a, long long b, long long min_value){ if(!b || (a == min_value && b == -1)) terra_panic(\"integer division overflow\"); return a/b; }\n"
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_mod_narrow(long long a, long long b, long long min_value){ if(!b || (a == min_value && b == -1)) terra_panic(\"integer modulo overflow\"); return a%b; }\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_shl(long long a, long long b){\n"
            "    if(b < 0 || b >= 64) terra_panic(\"shift count out of range\");\n"
            "    if(a < 0 || (b != 0 && a > (LLONG_MAX >> b))) terra_panic(\"integer overflow\");\n"
            "    return a << b;\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_checked_shr(long long a, long long b){\n"
            "    if(b < 0 || b >= 64) terra_panic(\"shift count out of range\");\n"
            "    if(a >= 0) return a >> (unsigned)b;\n"
            "    return -1 - (long long)((~(uint64_t)a) >> (unsigned)b);\n"
            "}\n");
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_uneg(unsigned long long value, unsigned long long max){ if(value > max || value != 0) terra_panic(\"integer underflow\"); return 0; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_uadd(unsigned long long a, unsigned long long b, unsigned long long max){ if(a > max || b > max || b > max-a) terra_panic(\"integer overflow\"); return a+b; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_usub(unsigned long long a, unsigned long long b, unsigned long long max){ if(a > max || b > a) terra_panic(\"integer underflow\"); return a-b; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_umul(unsigned long long a, unsigned long long b, unsigned long long max){ if(a > max || b > max || (b && a > max/b)) terra_panic(\"integer overflow\"); return a*b; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_udiv(unsigned long long a, unsigned long long b, unsigned long long max){ if(a > max || b > max) terra_panic(\"integer overflow\"); if(!b) terra_panic(\"division by zero\"); return a/b; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_umod(unsigned long long a, unsigned long long b, unsigned long long max){ if(a > max || b > max) terra_panic(\"integer overflow\"); if(!b) terra_panic(\"modulo by zero\"); return a%b; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_ushl(unsigned long long a, unsigned long long b, unsigned long long max){ if(a > max) terra_panic(\"integer overflow\"); if(b >= 64) terra_panic(\"shift count out of range\"); if(b && a > (max >> b)) terra_panic(\"integer overflow\"); return a << b; }\n"
            "TERRA_MAYBE_UNUSED static inline unsigned long long terra_checked_ushr(unsigned long long a, unsigned long long b, unsigned long long max){ if(a > max || b > max) terra_panic(\"integer overflow\"); if(b >= 64) terra_panic(\"shift count out of range\"); return a >> b; }\n");
    }
    if (gen->runtime_used & RT_STR_AT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline int terra_str_at(const char* s, long long i){\n"
            "    if(!s) s=\"\";\n"
            "    size_t n=strlen(s);\n"
            "    if(i < 0 || (unsigned long long)i >= (unsigned long long)n) terra_panic(\"string index out of range\");\n"
            "    return (unsigned char)s[(size_t)i];\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_FIND) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_str_find(const char* s, const char* sub){\n"
            "    if(!s) s=\"\";\n"
            "    if(!sub) sub=\"\";\n"
            "    const char* r=strstr(s, sub);\n"
            "    return r ? (long long)(r - s) : -1LL;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_COUNT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_str_count(const char* s, const char* sub){\n"
            "    if(!s) s=\"\";\n"
            "    if(!sub) sub=\"\";\n"
            "    size_t ln=strlen(sub);\n"
            "    if(ln == 0){ size_t n=strlen(s); return n >= (size_t)LLONG_MAX ? LLONG_MAX : (long long)n + 1; }\n"
            "    long long c=0;\n"
            "    const char* p=s;\n"
            "    while((p=strstr(p, sub)) != NULL){ if(c == LLONG_MAX) return LLONG_MAX; c++; p += ln; }\n"
            "    return c;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_CONTAINS) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline int terra_str_contains(const char* s, const char* sub){\n"
            "    if(!s) s=\"\";\n"
            "    if(!sub) sub=\"\";\n"
            "    return strstr(s, sub) != NULL;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_STARTS) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline int terra_str_starts(const char* s, const char* p){\n"
            "    if(!s) s=\"\";\n"
            "    if(!p) p=\"\";\n"
            "    return strncmp(s, p, strlen(p)) == 0;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_ENDS) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline int terra_str_ends(const char* s, const char* p){\n"
            "    if(!s) s=\"\";\n"
            "    if(!p) p=\"\";\n"
            "    size_t ls=strlen(s), lp=strlen(p);\n"
            "    if(lp > ls) return 0;\n"
            "    return strcmp(s + (ls - lp), p) == 0;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_ISEMPTY) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline int terra_str_is_empty(const char* s){ return s == NULL || s[0] == '\\0'; }\n");
    }
    if (gen->runtime_used & (RT_STR_UPPER | RT_STR_LOWER)) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_case(const char* s, int up){\n"
            "    if(!s) s=\"\";\n"
            "    size_t n=strlen(s);\n"
            "    char* r=(char*)terra_alloc(n + 1);\n"
            "    if(!r) return NULL;\n"
            "    for(size_t i=0; i<n; i++){\n"
            "        unsigned char c=(unsigned char)s[i];\n"
            "        r[i]=(char)(up ? toupper(c) : tolower(c));\n"
            "    }\n"
            "    r[n]='\\0';\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_UPPER) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_upper(const char* s){ return terra_str_case(s, 1); }\n");
    }
    if (gen->runtime_used & RT_STR_LOWER) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_lower(const char* s){ return terra_str_case(s, 0); }\n");
    }
    if (gen->runtime_used & RT_STR_TRIM) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_trim(const char* s){\n"
            "    if(!s) s=\"\";\n"
            "    size_t n=strlen(s), b=0, e=n;\n"
            "    while(b < e && isspace((unsigned char)s[b])) b++;\n"
            "    while(e > b && isspace((unsigned char)s[e-1])) e--;\n"
            "    char* r=(char*)terra_alloc(e - b + 1);\n"
            "    if(!r) return NULL;\n"
            "    memcpy(r, s + b, e - b);\n"
            "    r[e-b]='\\0';\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_REPLACE) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_replace(const char* s, const char* from, const char* to){\n"
            "    if(!s) s=\"\";\n"
            "    if(!from) from=\"\";\n"
            "    if(!to) to=\"\";\n"
            "    size_t lf=strlen(from), lt=strlen(to), n=strlen(s);\n"
            "    if(lf == 0){\n"
            "        char* r=(char*)terra_alloc(n + 1);\n"
            "        if(!r) return NULL;\n"
            "        memcpy(r, s, n + 1);\n"
            "        return r;\n"
            "    }\n"
            "    size_t cnt=0;\n"
            "    const char* p=s;\n"
            "    while((p=strstr(p, from)) != NULL){ cnt++; p += lf; }\n"
            "    if(cnt != 0 && lt > (SIZE_MAX - n - 1) / cnt) return NULL;\n"
            "    char* r=(char*)terra_alloc(n + cnt*lt + 1);\n"
            "    if(!r) return NULL;\n"
            "    char* w=r;\n"
            "    p=s;\n"
            "    for(;;){\n"
            "        const char* hit=strstr(p, from);\n"
            "        if(!hit){ size_t rest=strlen(p); memcpy(w, p, rest); w += rest; break; }\n"
            "        memcpy(w, p, (size_t)(hit - p)); w += hit - p;\n"
            "        memcpy(w, to, lt); w += lt;\n"
            "        p = hit + lf;\n"
            "    }\n"
            "    *w='\\0';\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_REVERSE) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_reverse(const char* s){\n"
            "    if(!s) s=\"\";\n"
            "    size_t n=strlen(s);\n"
            "    char* r=(char*)terra_alloc(n + 1);\n"
            "    if(!r) return NULL;\n"
            "    for(size_t i=0; i<n; i++) r[i]=s[n-1-i];\n"
            "    r[n]='\\0';\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_REPEAT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_repeat(const char* s, long long times){\n"
            "    if(!s) s=\"\";\n"
            "    if(times < 0) times = 0;\n"
            "    if((unsigned long long)times > (unsigned long long)SIZE_MAX) return NULL;\n"
            "    size_t n=strlen(s);\n"
            "    if(times != 0 && n > (SIZE_MAX - 1) / (size_t)times) return NULL;\n"
            "    size_t total=n * (size_t)times;\n"
            "    char* r=(char*)terra_alloc(total + 1);\n"
            "    if(!r) return NULL;\n"
            "    for(size_t i=0; i<(size_t)times; i++) memcpy(r + i*n, s, n);\n"
            "    r[total]='\\0';\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_SUBSTR) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_substr(const char* s, long long start, long long end){\n"
            "    if(!s) s=\"\";\n"
            "    size_t n=strlen(s);\n"
            "    if(n > (size_t)LLONG_MAX) return NULL;\n"
            "    if(start < 0) start = 0;\n"
            "    if(start > (long long)n) start = (long long)n;\n"
            "    if(end > (long long)n) end = (long long)n;\n"
            "    if(end < start) end = start;\n"
            "    char* r=(char*)terra_alloc((size_t)(end - start) + 1);\n"
            "    if(!r) return NULL;\n"
            "    memcpy(r, s + start, (size_t)(end - start));\n"
            "    r[end-start]='\\0';\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_SPLIT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static terra_slice terra_str_split(const char* s, const char* sep){\n"
            "    if(!s) s=\"\"; if(!sep) sep=\"\";\n"
            "    size_t lp=strlen(sep);\n"
            "    size_t count=1;\n"
            "    if(lp > 0){\n"
            "        size_t c=0; const char* p=s;\n"
            "        while((p=strstr(p, sep)) != NULL){ c++; p += lp; }\n"
            "        count = c + 1;\n"
            "    }\n"
            "    if(count > (SIZE_MAX / sizeof(char*))){ return (terra_slice){0}; }\n"
            "    char** out=(char**)terra_alloc(count * sizeof(char*));\n"
            "    if(!out) return (terra_slice){0};\n"
            "    size_t idx=0; const char* p=s;\n"
            "    for(;;){\n"
            "        const char* hit = (lp > 0) ? strstr(p, sep) : NULL;\n"
            "        size_t n = hit ? (size_t)(hit - p) : strlen(p);\n"
            "        out[idx]=(char*)terra_alloc(n + 1);\n"
            "        if(!out[idx]) return (terra_slice){0};\n"
            "        memcpy(out[idx], p, n); out[idx][n]='\\0';\n"
            "        idx++;\n"
            "        if(!hit) break;\n"
            "        p = hit + lp;\n"
            "    }\n"
            "    return (terra_slice){ .data = out, .len = count };\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_JOIN) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_join(terra_slice parts, const char* sep){\n"
            "    if(!sep) sep=\"\";\n"
            "    size_t n=parts.len, ls=strlen(sep);\n"
            "    if(!parts.data && n != 0) return NULL;\n"
            "    size_t total=1;\n"
            "    for(size_t i=0; i<n; i++){\n"
            "        const char* p=((char**)parts.data)[i]; if(!p) p=\"\";\n"
            "        size_t lp=strlen(p);\n"
            "        if(lp > SIZE_MAX - total) return NULL;\n"
            "        total += lp;\n"
            "        if(i + 1 < n){\n"
            "            if(ls > SIZE_MAX - total) return NULL;\n"
            "            total += ls;\n"
            "        }\n"
            "    }\n"
            "    char* r=(char*)terra_alloc(total);\n"
            "    if(!r) return NULL;\n"
            "    char* w=r;\n"
            "    for(size_t i=0; i<n; i++){\n"
            "        if(i) { memcpy(w, sep, ls); w += ls; }\n"
            "        const char* p=((char**)parts.data)[i]; if(!p) p=\"\";\n"
            "        size_t lp=strlen(p);\n"
            "        memcpy(w, p, lp); w += lp;\n"
            "    }\n"
            "    *w='\\0';\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_PUT_LEN) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void put_len(const char* s, size_t n){ if(s) fwrite(s, 1, n, stdout); putchar('\\n'); }\n");
    }
    if (gen->runtime_used & RT_CONCAT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* concat(const char* a, const char* b){\n"
            "    if(!a) a=\"\";\n"
            "    if(!b) b=\"\";\n"
            "    size_t la=strlen(a), lb=strlen(b);\n"
            "    if(la == SIZE_MAX || lb > SIZE_MAX - la - 1) return NULL;\n"
            "    char* r=(char*)terra_alloc(la+lb+1);\n"
            "    if(!r) return NULL;\n"
            "    memcpy(r,a,la); memcpy(r+la,b,lb); r[la+lb]=0;\n"
            "    return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_LEN) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_len(const char* s){ if(!s) return 0; size_t n=strlen(s); return n>(size_t)LLONG_MAX ? LLONG_MAX : (long long)n; }\n");
    }
    if (gen->runtime_used & RT_STR_INT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_int(long long v){\n"
            "    char* r=(char*)terra_alloc(32); if(!r) return NULL; snprintf(r,32,\"%lld\",v); return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_STR_FLOAT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_str_float(double v){\n"
            "    char* r=(char*)terra_alloc(32); if(!r) return NULL; snprintf(r,32,\"%g\",v); return r;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_INT_FLOAT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_int_from_float(double v){ if(isnan(v)) return 0; if(v>=(double)LLONG_MAX) return LLONG_MAX; if(v<=(double)LLONG_MIN) return LLONG_MIN; return (long long)v; }\n");
    }
    if (gen->runtime_used & RT_INT_STR) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline long long terra_int_from_str(const char* s){ if(!s) return 0; errno=0; char* end=NULL; long long v=strtoll(s,&end,10); return (end==s || errno==ERANGE) ? 0 : v; }\n");
    }
    if (gen->runtime_used & RT_FLOAT_INT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline double terra_float_from_int(long long v){ return (double)v; }\n");
    }
    if (gen->runtime_used & RT_FLOAT_STR) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline double terra_float_from_str(const char* s){ if(!s) return 0.0; errno=0; char* end=NULL; double v=strtod(s,&end); return (end==s || errno==ERANGE) ? 0.0 : v; }\n");
    }
    if (gen->runtime_used & RT_INT_TRY_STR) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline int terra_int_try_from_str(const char* s, int64_t* out){\n"
            "    if(!s || !out) return 0;\n"
            "    errno=0; char* end=NULL;\n"
            "    int64_t v=strtoll(s,&end,10);\n"
            "    if(end == s || *end != '\\0' || errno == ERANGE) return 0;\n"
            "    *out=v; return 1;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_FLOAT_TRY_STR) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline int terra_float_try_from_str(const char* s, double* out){\n"
            "    if(!s || !out) return 0;\n"
            "    errno=0; char* end=NULL;\n"
            "    double v=strtod(s,&end);\n"
            "    if(end == s || *end != '\\0' || errno == ERANGE) return 0;\n"
            "    *out=v; return 1;\n"
            "}\n");
    }
    if (gen->runtime_used & RT_ASSERT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline void terra_assert(int cond){\n"
            "    if(!cond){ fputs(\"assertion failed\\n\", stderr); exit(1); }\n"
            "}\n");
    }
    if (gen->runtime_used & RT_INPUT) {
        append_str(gen,
            "TERRA_MAYBE_UNUSED static inline char* terra_input(void){\n"
            "    const size_t max_input = (size_t)1 << 24;\n"
            "    size_t cap=256, len=0; char* buf=(char*)terra_alloc(cap); if(!buf) return NULL;\n"
            "    int c;\n"
            "    while((c=fgetc(stdin))!=EOF && c!='\\n'){\n"
            "        if(len >= max_input) break;\n"
            "        if(len+1>=cap){\n"
            "            if(cap>SIZE_MAX/2 || cap >= max_input) return NULL;\n"
            "            size_t next=cap*2; if(next > max_input) next = max_input + 1;\n"
            "            char* nb=(char*)terra_alloc(next); if(!nb) return NULL;\n"
            "            memcpy(nb,buf,len); buf=nb; cap=next;\n"
            "        }\n"
            "        buf[len++]=(char)c;\n"
            "    }\n"
            "    buf[len]='\\0'; return buf;\n"
            "}\n\n");
    }
    append_str(gen, "\n");
}

/* Build the runtime block in a scratch context and prepend it to the already
 * generated program body (runtime code must precede its call sites in C). */
static bool prepend_runtime_block(c99_codegen *gen) {
    if (!gen) return false;

    c99_codegen rt;
    if (!c99_codegen_init(&rt, 1024)) {
        gen->failed = true;
        return false;
    }
    rt.runtime_used = gen->runtime_used;
    rt.program = gen->program;
    rt.freestanding = gen->freestanding;
    rt.safe = gen->safe;
    rt.threaded = gen->threaded;
    rt.uses_spawn = gen->uses_spawn;
    if (rt.freestanding) {
        bool has_class = false;
        for (size_t i = 0; i < gen->program->count; i++)
            if (gen->program->items[i] && gen->program->items[i]->kind == TESS_STMT_CLASS)
                has_class = true;
        if (has_class || (rt.runtime_used & ~RT_SECURE_ZERO) != 0) {
            gen->failed = true;
            c99_codegen_destroy(&rt);
            return false;
        }
    }
    c99_codegen_print_runtime_info(&rt);

    bool ok = !rt.failed && !gen->failed;
    if (ok && rt.size > 0) {
        ok = ensure_capacity(gen, rt.size);
        if (ok) {
            memmove(gen->buffer + rt.size, gen->buffer, gen->size);
            memcpy(gen->buffer, rt.buffer, rt.size);
            gen->size += rt.size;
        }
    }
    if (!ok) {
        gen->failed = true;
    }
    c99_codegen_destroy(&rt);
    return ok;
}

static void c99_codegen_collect_modules(c99_codegen *gen, tess_program *program) {
    if (!gen || !gen->program) return;
    /* Build alias lookup once; expression emission then stays independent of
     * source declaration order. */
    gen->module_alias_count = 0;
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *st = program->items[i];
        if (st && st->kind == TESS_STMT_IMPORT) {
            const char *module = st->as.import.module;
            const char *alias = st->as.import.alias;
            const char *module_key = module ? module : (alias ? alias : "");
            module_add(gen, alias, module_key);
        }
    }
}

static void c99_codegen_generate_globals(c99_codegen *gen,
                                         tess_program *program) {
    /* Top-level constants become file-scope declarations so both the user's
     * `fn main` and top-level statements can see them. */
    if (gen == NULL || program == NULL) return;
    for (size_t i = 0; i < program->count; i++) {
        tess_stmt *st = program->items[i];
        if (st != NULL && st->kind == TESS_STMT_ASSIGN &&
            st->as.assign.is_const) {
            c99_codegen_stmt(gen, st);
        }
    }
}

static char *c99_codegen_run(c99_codegen *gen, tess_program *program) {
    // Top-level constants are visible to every generated function.
    c99_codegen_generate_globals(gen, program);

    // Generate class definitions (records used runtime helpers)
    c99_codegen_generate_classes(gen, program);

    if (gen->module != NULL) {
        /* Module mode deliberately emits declarations without a program main;
         * the caller owns linking the resulting translation unit. */
        if (gen->failed || !ensure_capacity(gen, 1)) return NULL;
        if (!prepend_runtime_block(gen)) return NULL;
        gen->buffer[gen->size] = '\0';
        char *result = gen->buffer;
        gen->buffer = NULL;
        return result;
    }

    // Generate main function
    c99_codegen_generate_main(gen, program);

    /* Never return partial output: callers must not mistake a stubbed
     * expression for successfully generated code. */
    if (gen->failed) {
        return NULL;
    }

    // Prepend the runtime helpers the generated body actually references.
    if (!prepend_runtime_block(gen)) {
        return NULL;
    }

    // Reserve room for the NUL terminator.
    if (!ensure_capacity(gen, 1)) {
        return NULL;
    }
    gen->buffer[gen->size] = '\0';

    // Hand ownership of the grown buffer to the caller.
    char *result = gen->buffer;
    gen->buffer = NULL;
    return result;
}

char *c99_codegen_generate(tess_program *program) {
    return c99_codegen_generate_mode(program, false, false);
}

char *c99_codegen_generate_mode(tess_program *program, bool freestanding,
                                bool safe) {
    if (!program) {
        return NULL;
    }

    c99_codegen gen;
    if (!c99_codegen_init(&gen, 4096)) {
        return NULL;
    }
    gen.program = program;
    gen.freestanding = freestanding;
    gen.safe = safe && !freestanding;
    if (gen.safe || !freestanding) gen.runtime_used |= RT_PANIC;
    c99_codegen_collect_modules(&gen, program);

    char *result = c99_codegen_run(&gen, program);
    /* Release every auxiliary table; on success the output buffer itself has
     * already been handed to the caller and gen.buffer is NULL. */
    c99_codegen_destroy(&gen);
    return result;
}

char *c99_codegen_generate_module(tess_program *program, const char *module) {
    if (!program) {
        return NULL;
    }

    c99_codegen gen;
    if (!c99_codegen_init(&gen, 4096)) {
        return NULL;
    }
    gen.program = program;
    gen.module = module;
    c99_codegen_collect_modules(&gen, program);

    char *result = c99_codegen_run(&gen, program);
    c99_codegen_destroy(&gen);
    return result;
}

size_t c99_codegen_program(tess_program *program, char *out_buffer, size_t buffer_size) {
    if (!program || !out_buffer || buffer_size == 0) {
        return 0;
    }

    out_buffer[0] = '\0';

    char *code = c99_codegen_generate(program);
    if (!code) {
        return 0;
    }

    size_t len = strlen(code);
    if (len >= buffer_size) {
        // The caller's buffer is too small: do not truncate silently.
        free(code);
        return 0;
    }

    memcpy(out_buffer, code, len + 1);
    free(code);
    return len;
}
