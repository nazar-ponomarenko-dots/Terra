/* Lightweight C header prototype scanner.
 *
 * `import "header.h"` exposes the header's functions to Tesseract without
 * manual `extern fn` declarations. The scanner strips comments, string
 * literals and preprocessor lines, then recognizes plain prototypes of the
 * form `ret-type name(params);`. Anything it cannot represent (function
 * pointers, `long double`, exotic attributes) is skipped rather than guessed,
 * so a registration never invents an ABI. The generated C still includes the
 * header itself, which remains the authoritative declaration.
 */

#include "c_header.h"

#include "core_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#endif

/* Scan budget: keeps pathological header trees bounded while covering real
 * library entry headers. GTK3 alone reaches well past a thousand files. */
#define TESS_C_HEADER_MAX_FILES 4096
#define TESS_C_HEADER_MAX_BYTES (32u << 20)
#define TESS_C_HEADER_MAX_DEPTH 32
#define TESS_C_HEADER_MAX_FNS 16384
#define TESS_C_HEADER_MAX_ROOTS 64

typedef enum { TOK_WORD, TOK_NUM, TOK_PUNCT } tok_kind;

typedef struct {
    tok_kind kind;
    const char *begin;
    size_t len;
} tok;

/* -------------------------------------------------------------------------
 * Small growable vectors over core_alloc
 * ------------------------------------------------------------------------- */

static bool grow(void **items, size_t *count, size_t *cap, size_t elem_size,
                 size_t extra) {
    if (*count + extra <= *cap) return true;
    size_t new_cap = *cap == 0 ? 8 : *cap;
    while (new_cap < *count + extra) new_cap *= 2;
    void *arr = core_realloc(*items, *cap * elem_size, new_cap * elem_size);
    if (arr == NULL) return false;
    *items = arr;
    *cap = new_cap;
    return true;
}

static bool push_word(char ***items, size_t *count, size_t *cap,
                      const char *text, size_t len) {
    if (!grow((void **)items, count, cap, sizeof(char *), 1)) return false;
    char *copy = core_alloc(len + 1);
    if (copy == NULL) return false;
    memcpy(copy, text, len);
    copy[len] = '\0';
    (*items)[(*count)++] = copy;
    return true;
}

/* -------------------------------------------------------------------------
 * Keyword tables
 * ------------------------------------------------------------------------- */

static bool word_equals(tok t, const char *word) {
    return t.kind == TOK_WORD && strlen(word) == t.len &&
           memcmp(t.begin, word, t.len) == 0;
}

static bool is_qualifier(tok t) {
    static const char *const names[] = {
        "const", "volatile", "restrict", "__restrict", "__restrict__",
        "register", "extern", "static", "inline", "__inline", "__inline__",
        "__extension__", "_Noreturn", "auto", "_Thread_local", "__thread",
        "__const", "__volatile", "__signed__", "__const__",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (word_equals(t, names[i])) return true;
    return false;
}

static bool is_type_keyword(tok t) {
    static const char *const names[] = {
        "void", "char", "short", "int", "long", "float", "double",
        "signed", "unsigned", "_Bool", "bool", "struct", "union", "enum",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (word_equals(t, names[i])) return true;
    return false;
}

/* Words that may legally start a prototype but never name a function. */
static bool is_annotation(tok t) {
    static const char *const names[] = {
        "__attribute__", "__asm__", "__asm", "asm", "alignas", "_Alignas",
        "__typeof__", "typeof", "typeof_unqual", "sizeof", "_Static_assert",
        "static_assert", "_Alignof", "alignof", "_BitInt", "_Complex",
        "_Imaginary", "constexpr", "goto", "case", "default", "return",
        "if", "for", "while", "switch", "do", "else", "typedef",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (word_equals(t, names[i])) return true;
    return false;
}

/* Uppercase macro-style annotation names (G_GNUC_UNUSED, GLIB_AVAILABLE_IN_2_44). */
static bool word_is_annotation_name(tok t) {
    if (t.kind != TOK_WORD || t.len == 0) return false;
    for (size_t i = 0; i < t.len; i++) {
        char c = t.begin[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

static bool is_fixed_type_name(tok t, const char **out) {
    static const struct { const char *c_name; const char *tess_name; } map[] = {
        {"size_t", "size_t"}, {"ssize_t", "isize"},
        {"ptrdiff_t", "ptrdiff_t"}, {"int8_t", "i8"}, {"uint8_t", "u8"},
        {"int16_t", "i16"}, {"uint16_t", "u16"}, {"int32_t", "i32"},
        {"uint32_t", "u32"}, {"int64_t", "i64"}, {"uint64_t", "u64"},
        {"intptr_t", "isize"}, {"uintptr_t", "usize"},
        {"_Bool", "c_bool"}, {"bool", "c_bool"},
        {"char", "c_char"}, {"signed", "c_int"}, {"unsigned", "c_uint"},
        {"short", "c_short"}, {"int", "c_int"}, {"long", "c_long"},
        {"float", "c_float"}, {"double", "c_double"}, {"void", "void"},
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (word_equals(t, map[i].c_name)) { *out = map[i].tess_name; return true; }
    return false;
}

/* -------------------------------------------------------------------------
 * C type -> Tesseract type-name mapping
 * ------------------------------------------------------------------------- */

static bool strip_qualifiers(const tok *toks, size_t count,
                             const tok **out, size_t *out_count) {
    size_t i = 0;
    while (i < count && is_qualifier(toks[i])) i++;
    *out = toks + i;
    *out_count = count - i;
    return *out_count != 0;
}

static bool map_keyword_combo(const tok *toks, size_t count, char **out) {
    bool has_unsigned = false, has_char = false, has_short = false;
    bool has_float = false, has_double = false, has_bool = false;
    bool has_void = false;
    size_t longs = 0;
    for (size_t i = 0; i < count; i++) {
        if (word_equals(toks[i], "unsigned")) has_unsigned = true;
        else if (word_equals(toks[i], "signed")) { /* no-op */ }
        else if (word_equals(toks[i], "char")) has_char = true;
        else if (word_equals(toks[i], "short")) has_short = true;
        else if (word_equals(toks[i], "long")) longs++;
        else if (word_equals(toks[i], "float")) has_float = true;
        else if (word_equals(toks[i], "double")) has_double = true;
        else if (word_equals(toks[i], "_Bool") || word_equals(toks[i], "bool"))
            has_bool = true;
        else if (word_equals(toks[i], "void")) has_void = true;
        else if (word_equals(toks[i], "int")) { /* int is implied */ }
        else return false;
    }
    const char *base = NULL;
    if (has_void) base = has_char || has_short || longs != 0 || has_float ||
                         has_double || has_bool ? NULL : "void";
    else if (has_bool) base = has_char || has_short || longs != 0 ||
                              has_float || has_double ? NULL : "c_bool";
    else if (has_float) base = !has_char && !has_short && longs == 0 &&
                               !has_double ? "c_float" : NULL;
    else if (has_double) base = longs == 1 && !has_char && !has_short
                                ? NULL /* long double is unsupported */
                                : (!has_char && !has_short && longs == 0
                                   ? "c_double" : NULL);
    else if (has_char)
        base = has_unsigned ? "c_uchar" : "c_char"; /* signed char is c_schar */
    else if (has_short) base = has_unsigned ? "c_ushort" : "c_short";
    else if (longs != 0)
        base = longs == 2 ? (has_unsigned ? "c_ulonglong" : "c_longlong")
                          : (has_unsigned ? "c_ulong" : "c_long");
    else base = has_unsigned ? "c_uint" : "c_int";
    if (base == NULL) return false;
    if (strcmp(base, "void") == 0) { *out = NULL; return true; }
    size_t len = strlen(base);
    char *copy = core_alloc(len + 1);
    if (copy == NULL) return false;
    memcpy(copy, base, len + 1);
    *out = copy;
    return true;
}

/* Maps a stripped, nameless type token range to a Tesseract type name.
 * `stars` are the pointer levels already removed from the range (array
 * parameters decay into one of them). */
static bool map_type_tokens(const tok *toks, size_t count, size_t stars,
                            char **out) {
    const tok *t = NULL;
    size_t n = 0;
    if (!strip_qualifiers(toks, count, &t, &n)) return false;

    /* Leading annotation words (GLIB_AVAILABLE_IN_ALL and friends) precede
     * the real type; drop them while another word follows. */
    while (n >= 2 && t[0].kind == TOK_WORD && !is_type_keyword(t[0]) &&
           t[1].kind == TOK_WORD && !is_qualifier(t[0])) {
        t++;
        n--;
        while (n > 0 && is_qualifier(*t)) { t++; n--; }
    }
    if (n == 0) return false;

    /* Classify the base: a keyword run, a struct/union/enum tag, or a single
     * opaque identifier. Everything after the base must be pointer stars. */
    size_t total_stars = stars;
    char *result = NULL;
    bool all_keywords = true;
    for (size_t i = 0; i < n; i++)
        if (!is_type_keyword(t[i])) { all_keywords = false; break; }
    if (all_keywords) {
        if (!map_keyword_combo(t, n, &result)) return false;
        if (result == NULL) {
            /* A bare `void`: callers treat NULL as "no value". */
            *out = NULL;
            return true;
        }
    } else {
        size_t base_end = 1;
        if (word_equals(t[0], "struct") || word_equals(t[0], "union") ||
            word_equals(t[0], "enum")) {
            if (n < 2 || t[1].kind != TOK_WORD) return false;
            base_end = 2;
        } else if (is_type_keyword(t[0])) {
            while (base_end < n && is_type_keyword(t[base_end])) base_end++;
        } else {
            if (t[0].kind != TOK_WORD || is_annotation(t[0])) return false;
        }
        for (size_t i = base_end; i < n; i++)
            if (!(t[i].kind == TOK_PUNCT && t[i].begin[0] == '*')) return false;
        total_stars += n - base_end;
        n = base_end;
        if (base_end == 2) {
            result = core_alloc(t[1].len + 1);
            if (result == NULL) return false;
            memcpy(result, t[1].begin, t[1].len);
            result[t[1].len] = '\0';
        } else {
            /* stdint/stddef spellings map onto the language's own fixed-width
             * names; other identifiers stay opaque (class-like). */
            const char *fixed = NULL;
            if (is_fixed_type_name(t[0], &fixed)) {
                result = core_alloc(strlen(fixed) + 1);
                if (result == NULL) return false;
                memcpy(result, fixed, strlen(fixed) + 1);
            } else {
                result = core_alloc(t[0].len + 1);
                if (result == NULL) return false;
                memcpy(result, t[0].begin, t[0].len);
                result[t[0].len] = '\0';
            }
        }
    }
    if (result == NULL) return false; /* allocation failed */

    if (strcmp(result, "void") == 0) {
        /* void with no pointer level means the type itself is void; pointer
         * levels collapse onto `ptr`. */
        if (total_stars == 0) {
            core_free(result);
            *out = NULL;
            return true;
        }
        char *ptr = core_alloc(4 + (total_stars - 1));
        if (ptr == NULL) { core_free(result); return false; }
        memcpy(ptr, "ptr", 4);
        for (size_t i = 1; i < total_stars; i++) ptr[3 + i - 1] = '*';
        ptr[3 + total_stars - 1] = '\0';
        core_free(result);
        *out = ptr;
        return true;
    }
    /* `char*` becomes the Tesseract string type; other pointers keep their
     * base name with the star count attached. */
    size_t len = strlen(result);
    if (strcmp(result, "c_char") == 0 && total_stars >= 1) {
        if (total_stars == 1) {
            char *str_type = core_alloc(4);
            if (str_type == NULL) { core_free(result); return false; }
            memcpy(str_type, "str", 4);
            core_free(result);
            *out = str_type;
            return true;
        }
        total_stars--;
    }
    char *final = core_realloc(result, len + 1, len + 1 + total_stars);
    if (final == NULL) { core_free(result); return false; }
    for (size_t i = 0; i < total_stars; i++) final[len + i] = '*';
    final[len + total_stars] = '\0';
    *out = final;
    return true;
}

/* -------------------------------------------------------------------------
 * Prototype recognition
 * ------------------------------------------------------------------------- */

static bool tok_is_punct(tok t, char c) {
    return t.kind == TOK_PUNCT && t.begin[0] == c;
}

/* Parses one parameter token range; appends the mapped type. */
static bool parse_param(const tok *toks, size_t count, bool *variadic,
                        char ***types, size_t *type_count,
                        size_t *type_cap) {
    const tok *t = NULL;
    size_t n = 0;
    if (!strip_qualifiers(toks, count, &t, &n)) return false;
    if (n == 0) return false;

    if (n == 3 && tok_is_punct(t[0], '.') && tok_is_punct(t[1], '.') &&
        tok_is_punct(t[2], '.')) {
        *variadic = true;
        return true;
    }

    /* Array parameters decay to pointers: drop the declared name in front of
     * the first bracket pair and treat the dimension as one pointer level. */
    size_t stars = 0;
    for (size_t i = 0; i < n; i++) {
        if (tok_is_punct(t[i], '[')) {
            if (i == 0 || t[i - 1].kind != TOK_WORD) return false;
            n = i - 1;
            stars = 1;
            break;
        }
    }
    /* A trailing word after another token is the parameter's name. Whole
     * keyword combinations and nameless declarations have no name. */
    bool all_keywords = true;
    for (size_t i = 0; i < n; i++)
        if (!is_type_keyword(t[i])) { all_keywords = false; break; }
    if (!all_keywords && n >= 2 && t[n - 1].kind == TOK_WORD &&
        !is_type_keyword(t[n - 1]) && !is_qualifier(t[n - 1])) {
        n--;
        while (n > 0 && is_qualifier(t[n - 1])) n--;
        if (n == 0) return false;
    }

    char *type = NULL;
    if (!map_type_tokens(t, n, stars, &type)) return false;
    if (type == NULL) return false; /* a parameter cannot be plain void */
    if (!grow((void **)types, type_count, type_cap, sizeof(char *), 1)) {
        core_free(type);
        return false;
    }
    (*types)[(*type_count)++] = type;
    return true;
}

/* Attempts to parse a top-level statement as a function prototype. Returns
 * true and fills `out_fn` fields when the statement is a usable prototype. */
static bool parse_prototype(const tok *toks, size_t count,
                            char **out_name, char **out_ret,
                            char ***out_types, size_t *out_type_count,
                            size_t *out_type_cap, bool *out_variadic) {
    *out_name = NULL;
    *out_ret = NULL;
    size_t i = 0;
    while (i < count && is_qualifier(toks[i])) i++;
    if (i >= count) return false;

    size_t paren = 0;
    while (paren < count && !tok_is_punct(toks[paren], '(')) paren++;
    if (paren < 2 || paren + 1 >= count) return false;
    /* The name sits directly before the first parenthesis. */
    tok name = toks[paren - 1];
    if (name.kind != TOK_WORD || is_type_keyword(name) ||
        is_qualifier(name) || is_annotation(name)) return false;
    if (paren - 1 <= i) return false; /* no return type */
    /* `type (*field)(...)` members and function-pointer declarations put a
     * star right after the opening parenthesis. */
    if (tok_is_punct(toks[paren + 1], '*')) return false;
    /* The prototype must end right after its parameter list. */
    size_t close = paren;
    size_t depth = 0;
    while (close < count) {
        if (tok_is_punct(toks[close], '(')) depth++;
        else if (tok_is_punct(toks[close], ')')) {
            depth--;
            if (depth == 0) break;
        }
        close++;
    }
    if (close >= count) return false;
    /* Trailing declaration suffixes: glibc-style marker macros (`__THROW`,
     * `__wur`), uppercase annotation words (G_GNUC_UNUSED) and their
     * parenthesized arguments. An `__asm__` rename changes the emitted
     * symbol, so such prototypes are skipped. */
    size_t tail = close + 1;
    while (tail < count) {
        tok t = toks[tail];
        if (t.kind == TOK_WORD && (t.len >= 2 && t.begin[0] == '_' &&
                                   t.begin[1] == '_')) {
            if (word_equals(t, "__asm__") || word_equals(t, "__asm"))
                return false;
            tail++;
            continue;
        }
        if (t.kind == TOK_WORD && word_is_annotation_name(t)) {
            tail++;
            continue;
        }
        if (tok_is_punct(t, '(')) {
            size_t group_depth = 0;
            while (tail < count) {
                if (tok_is_punct(toks[tail], '(')) group_depth++;
                else if (tok_is_punct(toks[tail], ')')) {
                    group_depth--;
                    tail++;
                    if (group_depth == 0) break;
                    continue;
                }
                tail++;
            }
            if (group_depth != 0) return false;
            continue;
        }
        return false; /* unknown trailing tokens: skip the function */
    }
    for (size_t j = i; j < paren - 1; j++)
        if (tok_is_punct(toks[j], '[') || tok_is_punct(toks[j], '(') ||
            tok_is_punct(toks[j], '=') || tok_is_punct(toks[j], ':'))
            return false;

    char *ret = NULL;
    if (!map_type_tokens(toks + i, paren - 1 - i, 0, &ret)) return false;

    bool variadic = false;
    char **types = NULL;
    size_t type_count = 0, type_cap = 0;
    bool params_ok = true;
    /* Split parameters on top-level commas; nested parentheses (function
     * pointer parameters) are not representable. */
    if (close > paren + 1) {
        size_t start = paren + 1;
        for (size_t j = paren + 1; j <= close && params_ok; j++) {
            bool boundary = j == close || tok_is_punct(toks[j], ',');
            if (!boundary) continue;
            size_t seg = j - start;
            bool plain_void = seg == 1 && word_equals(toks[start], "void") &&
                              type_count == 0 && !variadic;
            start = j + 1;
            if (plain_void) continue; /* f(void) declares zero parameters */
            if (!parse_param(toks + j - seg, seg, &variadic, &types,
                             &type_count, &type_cap)) {
                params_ok = false;
            }
        }
    }
    if (!params_ok || (variadic && type_count == 0)) {
        /* C requires at least one fixed parameter before `...`; anything
         * unparsable is skipped rather than guessed. */
        for (size_t k = 0; k < type_count; k++) core_free(types[k]);
        core_free(types);
        core_free(ret);
        return false;
    }

    char *name_copy = core_alloc(name.len + 1);
    if (name_copy == NULL) {
        for (size_t k = 0; k < type_count; k++) core_free(types[k]);
        core_free(types);
        core_free(ret);
        return false;
    }
    memcpy(name_copy, name.begin, name.len);
    name_copy[name.len] = '\0';
    *out_name = name_copy;
    *out_ret = ret;
    *out_types = types;
    *out_type_count = type_count;
    *out_type_cap = type_cap;
    *out_variadic = variadic;
    return true;
}

/* -------------------------------------------------------------------------
 * Tokenizer
 * ------------------------------------------------------------------------- */

static bool tokenize(const char *text, size_t len, tok **out_toks,
                     size_t *out_count) {
    tok *toks = NULL;
    size_t count = 0, cap = 0;
    size_t i = 0;
    while (i < len) {
        char c = text[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
            c == '\f' || c == '\v') {
            i++;
            continue;
        }
        tok t = {0};
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
            c == '$') {
            size_t start = i;
            while (i < len) {
                char w = text[i];
                if (!((w >= 'a' && w <= 'z') || (w >= 'A' && w <= 'Z') ||
                      (w >= '0' && w <= '9') || w == '_' || w == '$')) break;
                i++;
            }
            t.kind = TOK_WORD;
            t.begin = text + start;
            t.len = i - start;
        } else if (c >= '0' && c <= '9') {
            size_t start = i;
            while (i < len) {
                char w = text[i];
                if (!((w >= '0' && w <= '9') || (w >= 'a' && w <= 'z') ||
                      (w >= 'A' && w <= 'Z') || w == '.' || w == '_')) break;
                i++;
            }
            t.kind = TOK_NUM;
            t.begin = text + start;
            t.len = i - start;
        } else {
            t.kind = TOK_PUNCT;
            t.begin = text + i;
            t.len = 1;
            i++;
        }
        if (!grow((void **)&toks, &count, &cap, sizeof(tok), 1)) {
            core_free(toks);
            return false;
        }
        toks[count++] = t;
    }
    *out_toks = toks;
    *out_count = count;
    return true;
}

/* Scans one token stream, registering prototypes found between `;` tokens.
 * Braced blocks (struct, enum, inline bodies) are skipped wholesale; the
 * transparent `extern "C" {` wrapper is entered instead. */
static bool scan_tokens(const tok *toks, size_t count, tess_c_header_set *set) {
    size_t i = 0;
    while (i < count) {
        size_t start = i;
        bool transparent_extern = false;
        bool has_braces = false;
        bool parse_this = true;
        bool consumed_delimiter = false;
        while (i < count && !tok_is_punct(toks[i], ';')) {
            if (tok_is_punct(toks[i], '{')) {
                if (i == start + 1 && word_equals(toks[start], "extern")) {
                    /* `extern "C" {`: keep scanning inside the block. */
                    transparent_extern = true;
                    i++;
                    start = i;
                    continue;
                }
                has_braces = true;
                size_t depth = 1;
                i++;
                while (i < count && depth != 0) {
                    if (tok_is_punct(toks[i], '{')) depth++;
                    else if (tok_is_punct(toks[i], '}')) depth--;
                    i++;
                }
                /* A braced body (struct/union/enum definition or an inline
                 * function) ends the current declaration. Without this break
                 * the scanner would keep reading until the next `;` and
                 * swallow the prototype that follows the body. */
                break;
            }
            if (tok_is_punct(toks[i], '}')) {
                if (transparent_extern) {
                    /* End of the extern wrapper: the closing brace does not
                     * finish a prototype. */
                    transparent_extern = false;
                    i++;
                    start = i;
                    parse_this = false;
                    consumed_delimiter = true;
                    break;
                }
                parse_this = false;
            }
            i++;
        }
        if (i < count && !consumed_delimiter) {
            i++; /* consume the `;` */
            consumed_delimiter = true;
        }
        if (!parse_this || has_braces) continue;
        size_t end = consumed_delimiter ? i - 1 : i;
        if (end <= start) continue;
        size_t span = end - start;

        char *name = NULL, *ret = NULL;
        char **types = NULL;
        size_t type_count = 0, type_cap = 0;
        bool variadic = false;
        if (!parse_prototype(toks + start, span, &name, &ret, &types,
                             &type_count, &type_cap, &variadic)) {
            continue;
        }
        /* Skip functions the set already knows about. */
        bool duplicate = false;
        for (size_t k = 0; k < set->fn_count; k++) {
            if (strcmp(set->fns[k].name, name) == 0) { duplicate = true; break; }
        }
        if (duplicate || set->fn_count >= TESS_C_HEADER_MAX_FNS) {
            for (size_t k = 0; k < type_count; k++) core_free(types[k]);
            core_free(types);
            core_free(ret);
            core_free(name);
            continue;
        }
        if (!grow((void **)&set->fns, &set->fn_count, &set->fn_cap,
                  sizeof(tess_c_header_fn), 1)) {
            for (size_t k = 0; k < type_count; k++) core_free(types[k]);
            core_free(types);
            core_free(ret);
            core_free(name);
            return false;
        }
        tess_c_header_fn *slot = &set->fns[set->fn_count++];
        slot->name = name;
        slot->ret_type = ret;
        slot->param_types = types;
        slot->param_count = type_count;
        slot->variadic = variadic;
        (void)type_cap;
    }
    return true;
}

/* -------------------------------------------------------------------------
 * File reading, stripping and include collection
 * ------------------------------------------------------------------------- */

static char *read_file_alloc(const char *path, size_t budget, size_t *out_len) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) return NULL;
    char *text = NULL;
    size_t len = 0, cap = 0;
    char chunk[65536];
    for (;;) {
        size_t want = sizeof chunk;
        if (len + want > budget) want = budget > len ? budget - len : 0;
        if (want == 0) break;
        size_t got = fread(chunk, 1, want, file);
        if (got == 0) break;
        if (!grow((void **)&text, &len, &cap, 1, got)) {
            core_free(text);
            fclose(file);
            return NULL;
        }
        memcpy(text + len, chunk, got);
        len += got;
        if (got < want) break;
    }
    fclose(file);
    if (text != NULL) {
        if (!grow((void **)&text, &len, &cap, 1, 1)) {
            core_free(text);
            return NULL;
        }
        text[len] = '\0';
    }
    *out_len = len;
    return text;
}

/* Replaces comments, string/character literals and preprocessor lines with
 * spaces so the tokenizer only sees declarations. `#include "x.h"` and
 * `#include <x.h>` directives are collected for the recursive scan. */
static bool strip_source(const char *src, size_t len, char *out,
                         char ***includes, size_t *inc_count,
                         size_t *inc_cap) {
    size_t i = 0;
    bool in_block_comment = false;
    while (i < len) {
        char c = src[i];
        /* Comments and literals blank out in place. */
        if (in_block_comment) {
            out[i] = ' ';
            if (c == '*' && i + 1 < len && src[i + 1] == '/') {
                out[i + 1] = ' ';
                i += 2;
                in_block_comment = false;
                continue;
            }
            i++;
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '*') {
            out[i] = out[i + 1] = ' ';
            i += 2;
            in_block_comment = true;
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '/') {
            while (i < len && src[i] != '\n') out[i++] = ' ';
            continue;
        }
        if (c == '"' || c == '\'') {
            char quote = c;
            out[i++] = ' ';
            while (i < len && src[i] != quote && src[i] != '\n') {
                out[i] = ' ';
                if (src[i] == '\\' && i + 1 < len) out[i + 1] = ' ', i++;
                i++;
            }
            if (i < len && src[i] == quote) out[i++] = ' ';
            continue;
        }
        /* Preprocessor lines: erased, except for include directives. */
        size_t line = i;
        while (line < len && src[line] != '\n') line++;
        size_t j = i;
        while (j < line && (src[j] == ' ' || src[j] == '\t')) j++;
        if (j < line && src[j] == '#') {
            for (size_t k = i; k <= line && k < len; k++) out[k] = ' ';
            /* Detect `include` and capture the header name. */
            size_t d = j + 1;
            while (d < line && (src[d] == ' ' || src[d] == '\t')) d++;
            const char *kw = "include";
            size_t kw_len = strlen(kw);
            if (d + kw_len <= line && memcmp(src + d, kw, kw_len) == 0) {
                size_t q = d + kw_len;
                while (q < line && (src[q] == ' ' || src[q] == '\t')) q++;
                if (q < line && (src[q] == '"' || src[q] == '<')) {
                    char closer = src[q] == '"' ? '"' : '>';
                    size_t nbeg = q + 1;
                    size_t nend = nbeg;
                    while (nend < line && src[nend] != closer) nend++;
                    if (nend > nbeg && nend <= line) {
                        if (!push_word(includes, inc_count, inc_cap,
                                       src + nbeg, nend - nbeg)) return false;
                    }
                }
            }
            /* Skip continuation lines of the directive: a line ending in
             * `\` continues the preprocessor line, and its text must not
             * leak into the declaration stream. */
            i = line;
            while (i < len) {
                size_t nl = i;
                size_t k = nl;
                while (k > 0 && (src[k - 1] == ' ' || src[k - 1] == '\t' ||
                                 src[k - 1] == '\r'))
                    k--;
                if (k == 0 || src[k - 1] != '\\') break;
                out[nl] = '\n';
                i = nl + 1;
                while (i < len && src[i] != '\n') out[i++] = ' ';
            }
            continue;
        }
        memcpy(out + i, src + i, line - i);
        i = line;
        if (i < len) { out[i] = '\n'; i++; }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Include path resolution
 * ------------------------------------------------------------------------- */

typedef struct {
    char **roots;
    size_t count;
    size_t cap;
} include_roots;

/* Extra roots supplied by the driver (for example -I flags). They live for
 * the whole process, like the compiler's own configuration. */
static char *extra_include_dirs[TESS_C_HEADER_MAX_ROOTS];
static size_t extra_include_count;

void tess_c_header_add_include_dir(const char *dir) {
    if (dir == NULL || dir[0] == '\0' ||
        extra_include_count >= TESS_C_HEADER_MAX_ROOTS)
        return;
    for (size_t i = 0; i < extra_include_count; i++)
        if (strcmp(extra_include_dirs[i], dir) == 0) return;
    size_t len = strlen(dir);
    char *copy = core_alloc(len + 1);
    if (copy == NULL) return;
    memcpy(copy, dir, len + 1);
    extra_include_dirs[extra_include_count++] = copy;
}

static void roots_free(include_roots *roots) {
    for (size_t i = 0; i < roots->count; i++) core_free(roots->roots[i]);
    core_free(roots->roots);
    memset(roots, 0, sizeof *roots);
}

static void roots_add_existing(include_roots *roots, const char *path) {
#ifndef _WIN32
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return;
#else
    (void)path;
    return;
#endif
    size_t len = strlen(path);
    if (!grow((void **)&roots->roots, &roots->count, &roots->cap,
              sizeof(char *), 1)) return;
    char *copy = core_alloc(len + 1);
    if (copy == NULL) return;
    memcpy(copy, path, len + 1);
    roots->roots[roots->count++] = copy;
}

/* Collects multiarch glibc roots and compiler resource roots so nested
 * system headers resolve the same way the C compiler resolves them.
 * `TERRA_INCLUDE_PATH` (colon-separated) supplies extra roots first, which
 * also covers vendored or non-default header trees such as GTK. */
static void roots_add_discovered(include_roots *roots) {
#ifndef _WIN32
    /* Include directories from the driver come first, like -I flags do. */
    for (size_t i = 0; i < extra_include_count &&
                     roots->count < TESS_C_HEADER_MAX_ROOTS; i++)
        roots_add_existing(roots, extra_include_dirs[i]);
    const char *extra = getenv("TERRA_INCLUDE_PATH");
    if (extra != NULL && extra[0] != '\0') {
        const char *at = extra;
        while (*at != '\0' && roots->count < TESS_C_HEADER_MAX_ROOTS) {
            const char *end = strchr(at, ':');
            size_t len = end != NULL ? (size_t)(end - at) : strlen(at);
            if (len != 0) {
                char root[512];
                size_t copy = len < sizeof root - 1 ? len : sizeof root - 1;
                memcpy(root, at, copy);
                root[copy] = '\0';
                roots_add_existing(roots, root);
            }
            if (end == NULL) break;
            at = end + 1;
        }
    }
    static const char *const base_dirs[] = {
        "/usr/include", "/usr/local/include",
    };
    for (size_t i = 0; i < sizeof base_dirs / sizeof base_dirs[0]; i++)
        roots_add_existing(roots, base_dirs[i]);
    if (roots->count >= TESS_C_HEADER_MAX_ROOTS) return;

    /* Debian-style multiarch directories next to /usr/include. */
    DIR *dir = opendir("/usr/include");
    if (dir != NULL) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL &&
               roots->count < TESS_C_HEADER_MAX_ROOTS) {
            size_t len = strlen(entry->d_name);
            if (len > 10 && strcmp(entry->d_name + len - 10, "-linux-gnu") == 0) {
                char path[512];
                snprintf(path, sizeof path, "/usr/include/%s", entry->d_name);
                roots_add_existing(roots, path);
            }
        }
        closedir(dir);
    }
    if (roots->count >= TESS_C_HEADER_MAX_ROOTS) return;

    /* Clang and GCC resource directories (stddef.h, stdarg.h, ...). */
    static const char *const resource_bases[] = { "/usr/lib/clang", "/usr/lib/gcc" };
    for (size_t b = 0; b < sizeof resource_bases / sizeof resource_bases[0]; b++) {
        DIR *base = opendir(resource_bases[b]);
        if (base == NULL) continue;
        struct dirent *outer;
        while ((outer = readdir(base)) != NULL &&
               roots->count < TESS_C_HEADER_MAX_ROOTS) {
            if (outer->d_name[0] == '.') continue;
            char inner_path[512];
            snprintf(inner_path, sizeof inner_path, "%s/%s",
                     resource_bases[b], outer->d_name);
            DIR *inner = opendir(inner_path);
            if (inner == NULL) continue;
            struct dirent *mid;
            while ((mid = readdir(inner)) != NULL &&
                   roots->count < TESS_C_HEADER_MAX_ROOTS) {
                if (mid->d_name[0] == '.') continue;
                /* Worst case: inner_path (511) + '/' + d_name (255)
                 * + "/include" (8) + NUL = 776, so no truncation. */
                char path[776];
                snprintf(path, sizeof path, "%s/%s/include",
                         inner_path, mid->d_name);
                roots_add_existing(roots, path);
            }
            closedir(inner);
        }
        closedir(base);
    }
#endif
}

static char *path_join(const char *root, const char *header) {
    size_t root_len = strlen(root);
    size_t header_len = strlen(header);
    bool needs_slash = root_len != 0 && root[root_len - 1] != '/';
    char *path = core_alloc(root_len + (needs_slash ? 1 : 0) + header_len + 1);
    if (path == NULL) return NULL;
    memcpy(path, root, root_len);
    size_t at = root_len;
    if (needs_slash) path[at++] = '/';
    memcpy(path + at, header, header_len);
    path[at + header_len] = '\0';
    return path;
}

/* Resolves a header name against the importing file's directory first, then
 * the system roots. Returns a heap path or NULL. */
static char *resolve_header(const include_roots *roots, const char *dir,
                            const char *header) {
    if (dir != NULL && dir[0] != '\0') {
        char *path = path_join(dir, header);
        if (path == NULL) return NULL;
        FILE *probe = fopen(path, "rb");
        if (probe != NULL) {
            fclose(probe);
            return path;
        }
        core_free(path);
    }
    for (size_t i = 0; i < roots->count; i++) {
        char *path = path_join(roots->roots[i], header);
        if (path == NULL) return NULL;
        FILE *probe = fopen(path, "rb");
        if (probe != NULL) {
            fclose(probe);
            return path;
        }
        core_free(path);
    }
    return NULL;
}

static bool dir_of(const char *path, char *out, size_t out_size) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL) return false;
    size_t len = (size_t)(slash - path);
    if (len == 0 || len >= out_size) return false;
    memcpy(out, path, len);
    out[len] = '\0';
    return true;
}

static bool set_remember_file(tess_c_header_set *set, const char *path) {
    size_t len = strlen(path);
    if (!grow((void **)&set->files, &set->file_count, &set->file_cap,
              sizeof(char *), 1)) return false;
    char *copy = core_alloc(len + 1);
    if (copy == NULL) return false;
    memcpy(copy, path, len + 1);
    set->files[set->file_count++] = copy;
    return true;
}

static bool set_already_scanned(const tess_c_header_set *set,
                                const char *path) {
    for (size_t i = 0; i < set->file_count; i++)
        if (strcmp(set->files[i], path) == 0) return true;
    return false;
}

/* -------------------------------------------------------------------------
 * Recursive header scan
 * ------------------------------------------------------------------------- */

static tess_c_header_status scan_file(char *path /* owned */, size_t depth,
                                      tess_c_header_set *set,
                                      const include_roots *roots) {
    if (set_already_scanned(set, path)) {
        core_free(path);
        return TESS_C_HEADER_OK;
    }
    if (depth > TESS_C_HEADER_MAX_DEPTH ||
        set->file_count >= TESS_C_HEADER_MAX_FILES ||
        set->total_bytes >= TESS_C_HEADER_MAX_BYTES) {
        core_free(path);
        return TESS_C_HEADER_OK; /* graceful partial scan */
    }
    if (!set_remember_file(set, path)) {
        core_free(path);
        return TESS_C_HEADER_ERROR;
    }

    size_t remaining = TESS_C_HEADER_MAX_BYTES > set->total_bytes
        ? TESS_C_HEADER_MAX_BYTES - set->total_bytes : 0;
    size_t len = 0;
    char *text = read_file_alloc(path, remaining, &len);
    if (text == NULL) {
        core_free(path);
        return TESS_C_HEADER_ERROR;
    }
    set->total_bytes += len;

    char dir[512];
    bool have_dir = dir_of(path, dir, sizeof dir);
    core_free(path);

    char *stripped = core_alloc(len + 1);
    if (stripped == NULL) {
        core_free(text);
        return TESS_C_HEADER_ERROR;
    }
    char **includes = NULL;
    size_t inc_count = 0, inc_cap = 0;
    if (!strip_source(text, len, stripped, &includes, &inc_count, &inc_cap)) {
        core_free(stripped);
        core_free(text);
        for (size_t i = 0; i < inc_count; i++) core_free(includes[i]);
        core_free(includes);
        return TESS_C_HEADER_ERROR;
    }
    core_free(text);

    tok *toks = NULL;
    size_t tok_count = 0;
    bool ok = tokenize(stripped, len, &toks, &tok_count);
    if (ok) ok = scan_tokens(toks, tok_count, set);
    core_free(toks);
    core_free(stripped);
    if (!ok) {
        for (size_t i = 0; i < inc_count; i++) core_free(includes[i]);
        core_free(includes);
        return TESS_C_HEADER_ERROR;
    }

    tess_c_header_status status = TESS_C_HEADER_OK;
    for (size_t i = 0; i < inc_count && status == TESS_C_HEADER_OK; i++) {
        char *next = resolve_header(roots, have_dir ? dir : NULL, includes[i]);
        if (next == NULL) continue; /* optional nested include */
        status = scan_file(next, depth + 1, set, roots);
    }
    for (size_t i = 0; i < inc_count; i++) core_free(includes[i]);
    core_free(includes);
    return status;
}

tess_c_header_status tess_c_header_scan(const char *header,
                                        tess_c_header_set *set) {
    if (header == NULL || set == NULL) return TESS_C_HEADER_ERROR;
    include_roots roots = {0};
    roots_add_discovered(&roots);
    if (roots.count == 0) {
        roots_free(&roots);
        return TESS_C_HEADER_UNAVAILABLE;
    }
    char *path = resolve_header(&roots, NULL, header);
    if (path == NULL) {
        roots_free(&roots);
        return TESS_C_HEADER_NOT_FOUND;
    }
    tess_c_header_status status = scan_file(path, 0, set, &roots);
    roots_free(&roots);
    return status;
}

void tess_c_header_set_free(tess_c_header_set *set) {
    if (set == NULL) return;
    for (size_t i = 0; i < set->fn_count; i++) {
        core_free(set->fns[i].name);
        core_free(set->fns[i].ret_type);
        if (set->fns[i].param_types != NULL) {
            for (size_t j = 0; j < set->fns[i].param_count; j++)
                core_free(set->fns[i].param_types[j]);
            core_free(set->fns[i].param_types);
        }
    }
    core_free(set->fns);
    for (size_t i = 0; i < set->file_count; i++) core_free(set->files[i]);
    core_free(set->files);
    memset(set, 0, sizeof *set);
}
