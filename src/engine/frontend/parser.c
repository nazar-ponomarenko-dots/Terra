#include "ast.h"

#include "core_alloc.h"
#include "core_diagnostics.h"
#include "lexer.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TESS_MAX_DEPTH 256


typedef struct {
    void *items;
    size_t count;
    size_t cap;
} tess_vec;

/* One recovered parse error. Kept in the program arena, in source order. */
typedef struct tess_parse_error {
    struct tess_parse_error *next;
    uint32_t start;
    uint32_t end;
    char message[256];
    bool has_fix;
    uint32_t fix_start;
    uint32_t fix_end;
    char fix_text[16];
} tess_parse_error;

typedef struct {
    const char *src;
    size_t len;
    const char *path;
    tess_lexer lx;
    tess_token cur;
    tess_token next;
    bool failed;
    char message[256];
    uint32_t err_start;
    uint32_t err_end;
    tess_parse_error *errors;
    tess_parse_error *errors_tail;
    size_t error_count;
    bool pending_fix;
    uint32_t pending_fix_start;
    uint32_t pending_fix_end;
    char pending_fix_text[16];
    tess_program *program;
    int depth;
} tess_parser;

static tess_stmt *parse_statement(tess_parser *p);
static tess_stmt *parse_statement_impl(tess_parser *p);
static tess_stmt *parse_import(tess_parser *p);
static tess_stmt *parse_fn(tess_parser *p, bool external);
static bool token_is_word(const tess_parser *p, tess_token tok,
                          const char *word);

static bool fail_at(tess_parser *p, const char *message, size_t start,
                    size_t end) {
    if (p->failed) {
        return false;
    }
    p->failed = true;
    snprintf(p->message, sizeof p->message, "%s", message);
    if (end > p->len) {
        end = p->len;
    }
    if (start > end) {
        start = end;
    }
    p->err_start = (uint32_t)start;
    p->err_end = (uint32_t)end;
    /* Keep a bounded list of errors so the driver can report several
     * independent mistakes in one run instead of only the first. */
    if (p->error_count < 16) {
        tess_parse_error *err =
            tess_arena_alloc(&p->program->arena, sizeof *err);
        if (err != NULL) {
            err->next = NULL;
            err->start = p->err_start;
            err->end = p->err_end;
            snprintf(err->message, sizeof err->message, "%s", p->message);
            err->has_fix = p->pending_fix;
            err->fix_start = p->pending_fix_start;
            err->fix_end = p->pending_fix_end;
            if (p->pending_fix)
                snprintf(err->fix_text, sizeof err->fix_text, "%s",
                         p->pending_fix_text);
            p->pending_fix = false;
            if (p->errors_tail != NULL) p->errors_tail->next = err;
            else p->errors = err;
            p->errors_tail = err;
            p->error_count++;
        }
    }
    return false;
}

static bool fail_oom(tess_parser *p) {
    return fail_at(p, "out of memory", p->cur.start, p->cur.end);
}

/* Bound statement/block nesting so a pathological input cannot exhaust the C
 * stack before the parser has a chance to report an error. */
static tess_stmt *parse_statement(tess_parser *p) {
    if (p->depth >= TESS_MAX_DEPTH) {
        fail_at(p, "maximum statement nesting depth exceeded", p->cur.start,
                p->cur.end);
        return NULL;
    }
    p->depth++;
    tess_stmt *stmt = parse_statement_impl(p);
    p->depth--;
    return stmt;
}

/* Kind of the token `ahead` positions past `next` (1 = the token after
 * `next`), without consuming anything: class member dispatch needs three
 * lookahead tokens to tell `name: type;` (field) from `name: Type { ... }`
 * (method with a return type). */
static tess_token_kind peek_kind_ahead(tess_parser *p, int ahead) {
    tess_lexer save = p->lx;
    tess_token tok;
    tok.kind = TESS_TOK_EOF;
    for (int i = 0; i < ahead; i++) {
        if (!tess_lexer_next(&p->lx, &tok)) {
            tok.kind = TESS_TOK_EOF;
            break;
        }
    }
    p->lx = save;
    return tok.kind;
}

/* True when the tokens at the current position look like a function
 * declaration without `fn`: `name(...)` followed by a body, `->` or `:`.
 * A call statement ends with `;` or an operator instead. */
static bool looks_like_fn_decl(tess_parser *p) {
    tess_lexer save = p->lx;
    int depth = 1; /* the `(` in p->next is already open */
    bool result = false;
    tess_token tok;
    while (tess_lexer_next(&p->lx, &tok)) {
        if (tok.kind == TESS_TOK_LPAREN) {
            depth++;
        } else if (tok.kind == TESS_TOK_RPAREN) {
            depth--;
            if (depth == 0) {
                if (tess_lexer_next(&p->lx, &tok))
                    result = tok.kind == TESS_TOK_LBRACE ||
                             tok.kind == TESS_TOK_ARROW ||
                             tok.kind == TESS_TOK_COLON;
                break;
            }
        } else if (tok.kind == TESS_TOK_EOF) {
            break;
        }
    }
    p->lx = save;
    return result;
}

static bool lex_into(tess_parser *p, tess_token *tok) {    if (!tess_lexer_next(&p->lx, tok)) {
        fail_at(p, p->lx.error ? p->lx.error : "lexical error",
                p->lx.error_start, p->lx.error_end);
        return false;
    }
    return true;
}

static void advance(tess_parser *p) {
    p->cur = p->next;
    tess_token tok;
    if (!lex_into(p, &tok)) {
        tok.kind = TESS_TOK_EOF;
        tok.start = p->len;
        tok.end = p->len;
    }
    p->next = tok;
}

/* After a failed statement, skip to the next statement boundary so parsing
 * can continue and report more than one independent error. Inside a block we
 * stop before the closing brace; at the top level we consume it. */
static void parser_recover(tess_parser *p, bool stop_at_brace) {
    p->failed = false;
    int depth = 0;
    while (p->cur.kind != TESS_TOK_EOF) {
        if (depth == 0 && p->cur.kind == TESS_TOK_SEMI) {
            advance(p);
            return;
        }
        if (depth == 0 && p->cur.kind == TESS_TOK_RBRACE) {
            if (stop_at_brace) return;
            advance(p);
            return;
        }
        if (p->cur.kind == TESS_TOK_LBRACE) depth++;
        else if (p->cur.kind == TESS_TOK_RBRACE && depth > 0) depth--;
        advance(p);
    }
}

static void token_desc(const tess_parser *p, tess_token tok, char *buf,
                       size_t cap) {
    if (tok.kind == TESS_TOK_EOF) {
        snprintf(buf, cap, "end of input");
        return;
    }
    if (tok.kind == TESS_TOK_IDENT || tok.kind == TESS_TOK_INT ||
        tok.kind == TESS_TOK_FLOAT || tok.kind == TESS_TOK_STRING) {
        size_t n = tok.end - tok.start;
        if (n > 32) {
            n = 32;
        }
        snprintf(buf, cap, "'%.*s'", (int)n, p->src + tok.start);
        return;
    }
    snprintf(buf, cap, "%s", tess_token_kind_name(tok.kind));
}

static bool expect(tess_parser *p, tess_token_kind kind, const char *what) {
    if (p->failed) {
        return false;
    }
    if (p->cur.kind == kind) {
        advance(p);
        return true;
    }
    /* A missing closing token is mechanically fixable: remember an insertion
     * at the current position for --fix. */
    const char *insert = NULL;
    switch (kind) {
        case TESS_TOK_SEMI: insert = ";"; break;
        case TESS_TOK_RPAREN: insert = ")"; break;
        case TESS_TOK_RBRACKET: insert = "]"; break;
        case TESS_TOK_RBRACE: insert = "}"; break;
        default: break;
    }
    if (insert != NULL) {
        p->pending_fix = true;
        p->pending_fix_start = (uint32_t)p->cur.start;
        p->pending_fix_end = (uint32_t)p->cur.start;
        snprintf(p->pending_fix_text, sizeof p->pending_fix_text, "%s", insert);
    }
    char got[64];
    char message[256];
    token_desc(p, p->cur, got, sizeof got);
    snprintf(message, sizeof message, "expected %s, found %s", what, got);
    return fail_at(p, message, p->cur.start, p->cur.end);
}

static bool vec_push(tess_parser *p, tess_vec *v, size_t elem,
                     const void *item) {
    if (v->count == v->cap) {
        size_t cap = v->cap == 0 ? 4 : v->cap * 2;
        if (cap > SIZE_MAX / elem) {
            return fail_oom(p);
        }
        /* Arena growth leaves prior arrays alive; that is safe because the
         * whole AST is reclaimed together after parsing/compilation. */
        void *items = tess_arena_alloc(&p->program->arena, cap * elem);
        if (items == NULL) {
            return fail_oom(p);
        }
        if (v->items != NULL && v->count != 0) {
            memcpy(items, v->items, v->count * elem);
        }
        v->items = items;
        v->cap = cap;
    }
    memcpy((unsigned char *)v->items + v->count * elem, item, elem);
    v->count++;
    return true;
}

static tess_expr *new_expr(tess_parser *p, tess_expr_kind kind, uint32_t start,
                           uint32_t end) {
    tess_expr *e = tess_arena_alloc(&p->program->arena, sizeof *e);
    if (e == NULL) {
        fail_oom(p);
        return NULL;
    }
    e->kind = kind;
    e->start = start;
    e->end = end;
    return e;
}

static tess_stmt *new_stmt(tess_parser *p, tess_stmt_kind kind, uint32_t start,
                           uint32_t end) {
    tess_stmt *s = tess_arena_alloc(&p->program->arena, sizeof *s);
    if (s == NULL) {
        fail_oom(p);
        return NULL;
    }
    s->kind = kind;
    s->start = start;
    s->end = end;
    return s;
}

static char *copy_ident(tess_parser *p, tess_token tok) {
    char *name = tess_arena_strndup(&p->program->arena, p->src + tok.start,
                                    tok.end - tok.start);
    if (name == NULL) {
        fail_oom(p);
    }
    return name;
}

static bool parse_int_token(tess_parser *p, tess_token tok, int64_t *out);

static char *parse_type_name(tess_parser *p, const char *message) {
    /* Leading stars are just the readable spelling of a pointer suffix:
     * *i32 normalizes to i32*. */
    size_t prefix_stars = 0;
    while (p->cur.kind == TESS_TOK_STAR) {
        prefix_stars++;
        advance(p);
    }
    bool is_volatile = p->cur.kind == TESS_TOK_KW_VOLATILE;
    if (is_volatile) advance(p);
    if (p->cur.kind != TESS_TOK_IDENT) {
        fail_at(p, message, p->cur.start, p->cur.end);
        return NULL;
    }
    char *base = copy_ident(p, p->cur);
    if (base == NULL) return NULL;
    advance(p);

    /* array[T, N] is the readable spelling of a fixed-size array. It
     * normalizes to the internal T[N] form, inserting the outer length before
     * the dimensions the element type already carries. */
    if (strcmp(base, "array") == 0 && p->cur.kind == TESS_TOK_LBRACKET) {
        advance(p);
        char *element = parse_type_name(p,
                                        "expected an element type in array[...]");
        if (element == NULL) return NULL;
        if (!expect(p, TESS_TOK_COMMA,
                    "`,` between the array element type and length"))
            return NULL;
        tess_token length_tok = p->cur;
        if (length_tok.kind != TESS_TOK_INT) {
            fail_at(p, "array[...] needs a constant length", p->cur.start,
                    p->cur.end);
            return NULL;
        }
        int64_t length = 0;
        if (!parse_int_token(p, length_tok, &length)) return NULL;
        if (length <= 0 || length > 2147483647LL) {
            fail_at(p, "array length is out of range", length_tok.start,
                    length_tok.end);
            return NULL;
        }
        advance(p);
        if (!expect(p, TESS_TOK_RBRACKET, "`]` after array type")) return NULL;
        size_t elem_len = strlen(element);
        char *merged = tess_arena_alloc(&p->program->arena, elem_len + 32);
        if (merged == NULL) { fail_oom(p); return NULL; }
        size_t cut = strcspn(element, "[");
        memcpy(merged, element, cut);
        int written = snprintf(merged + cut, elem_len + 32 - cut,
                               "[%" PRId64 "]", length);
        if (written <= 0) { fail_oom(p); return NULL; }
        memcpy(merged + cut + (size_t)written, element + cut,
               elem_len - cut + 1);
        base = merged;
    }

    size_t n = strlen(base), cap = n + 128;
    char *type = tess_arena_alloc(&p->program->arena, cap);
    if (type == NULL) { fail_oom(p); return NULL; }
    memcpy(type, base, n + 1);
    for (size_t k = 0; k < prefix_stars; k++) {
        if (n + 2 >= cap) return fail_oom(p), NULL;
        type[n++] = '*'; type[n] = '\0';
    }
    while (p->cur.kind == TESS_TOK_STAR) {
        if (n + 2 >= cap) return fail_oom(p), NULL;
        type[n++] = '*'; type[n] = '\0'; advance(p);
    }
    bool slice_parameter = false;
    while (p->cur.kind == TESS_TOK_LBRACKET) {
        advance(p);
        if ((strcmp(base, "slice") == 0 || strcmp(base, "atomic") == 0 ||
             strcmp(base, "channel") == 0) &&
            !slice_parameter && p->cur.kind == TESS_TOK_IDENT) {
            slice_parameter = true;
            char *element = copy_ident(p, p->cur);
            if (element == NULL) return NULL;
            advance(p);
            if (!expect(p, TESS_TOK_RBRACKET, "`]` after the element type")) return NULL;
            size_t en = strlen(element);
            if (n + en + 8 >= cap) return fail_oom(p), NULL;
            type[n++] = '['; memcpy(type + n, element, en); n += en;
            type[n++] = ']'; type[n] = '\0';
        } else {
            tess_token length_tok = p->cur;
            if (length_tok.kind != TESS_TOK_INT) {
                fail_at(p, "fixed array type needs a constant length", p->cur.start, p->cur.end);
                return NULL;
            }
            int64_t length = 0;
            if (!parse_int_token(p, length_tok, &length)) return NULL;
            /* C has no zero-length arrays, and the declared length must fit
             * the target's object-size limits. Store a normalized decimal so
             * binary/hex spellings never leak into the generated C. */
            if (length <= 0 || length > 2147483647LL) {
                fail_at(p, "array length is out of range", length_tok.start,
                        length_tok.end);
                return NULL;
            }
            advance(p);
            if (!expect(p, TESS_TOK_RBRACKET, "`]` after array length")) return NULL;
            char digits[32];
            int dim_len = snprintf(digits, sizeof digits, "%" PRId64, length);
            if (dim_len <= 0 || (size_t)dim_len >= sizeof digits) {
                fail_at(p, "array length is out of range", length_tok.start,
                        length_tok.end);
                return NULL;
            }
            if (n + (size_t)dim_len + 3 >= cap) return fail_oom(p), NULL;
            type[n++] = '['; memcpy(type + n, digits, (size_t)dim_len);
            n += (size_t)dim_len;
            type[n++] = ']'; type[n] = '\0';
        }
    }
    if (is_volatile) {
        if (n + 10 >= cap) return fail_oom(p), NULL;
        memmove(type + 9, type, n + 1); memcpy(type, "volatile ", 9);
    }
    return type;
}

static bool is_hex(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int hex_value(unsigned char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return c - 'A' + 10;
}

static char *unescape_range(tess_parser *p, size_t start, size_t end,
                            bool collapse_braces, size_t *out_len) {
    char *out = tess_arena_alloc(&p->program->arena, end - start + 1);
    if (out == NULL) {
        fail_oom(p);
        return NULL;
    }
    size_t n = 0;
    size_t i = start;
    while (i < end) {
        unsigned char c = (unsigned char)p->src[i++];
        if (c == '{' && collapse_braces && i < end && p->src[i] == '{') {
            out[n++] = '{';
            i++;
            continue;
        }
        if (c == '}' && collapse_braces && i < end && p->src[i] == '}') {
            out[n++] = '}';
            i++;
            continue;
        }
        if (c != '\\') {
            out[n++] = (char)c;
            continue;
        }
        if (i >= end) {
            fail_at(p, "unterminated escape sequence", i - 1, i);
            return NULL;
        }
        unsigned char e = (unsigned char)p->src[i++];
        switch (e) {
            case '"': out[n++] = '"'; break;
            case '\'': out[n++] = '\''; break;
            case '\\': out[n++] = '\\'; break;
            case 'n': out[n++] = '\n'; break;
            case 't': out[n++] = '\t'; break;
            case 'r': out[n++] = '\r'; break;
            case 'a': out[n++] = '\a'; break;
            case 'b': out[n++] = '\b'; break;
            case 'f': out[n++] = '\f'; break;
            case 'v': out[n++] = '\v'; break;
            case '0': out[n++] = '\0'; break;
            case 'x': {
                if (i + 2 > end || !is_hex((unsigned char)p->src[i]) ||
                    !is_hex((unsigned char)p->src[i + 1])) {
                    fail_at(p, "`\\x` needs two hex digits", i - 2, i);
                    return NULL;
                }
                out[n++] = (char)(hex_value((unsigned char)p->src[i]) * 16 +
                                  hex_value((unsigned char)p->src[i + 1]));
                i += 2;
                break;
            }
            default:
                fail_at(p, "unknown escape sequence", i - 2, i);
                return NULL;
        }
    }
    out[n] = '\0';
    *out_len = n;
    return out;
}

static char *unescape_string(tess_parser *p, tess_token tok, size_t *out_len) {
    return unescape_range(p, tok.start + 1, tok.end - 1, false, out_len);
}

static bool parse_int_token(tess_parser *p, tess_token tok, int64_t *out) {
    size_t n = tok.end - tok.start;
    char buf[64];
    if (n >= sizeof buf) {
        return fail_at(p, "integer literal is too long", tok.start, tok.end);
    }
    memcpy(buf, p->src + tok.start, n);
    buf[n] = '\0';
    errno = 0;
    char *end = NULL;
    /* The lexer keeps hex and binary literals as single tokens. strtoll
     * accepts the 0x prefix for base 16, but not the 0b prefix, so skip that
     * prefix explicitly. */
    int base = 10;
    if (n >= 2 && buf[0] == '0' && (buf[1] == 'x' || buf[1] == 'X')) {
        base = 16;
    } else if (n >= 2 && buf[0] == '0' && (buf[1] == 'b' || buf[1] == 'B')) {
        base = 2;
        memmove(buf, buf + 2, n - 1);
    }
    long long value = strtoll(buf, &end, base);
    if (errno == ERANGE || end == buf || *end != '\0') {
        return fail_at(p, "invalid integer literal", tok.start, tok.end);
    }
    *out = (int64_t)value;
    return true;
}

static bool parse_float_token(tess_parser *p, tess_token tok, double *out) {
    size_t n = tok.end - tok.start;
    char buf[64];
    if (n >= sizeof buf) {
        return fail_at(p, "float literal is too long", tok.start, tok.end);
    }
    memcpy(buf, p->src + tok.start, n);
    buf[n] = '\0';
    errno = 0;
    char *end = NULL;
    double value = strtod(buf, &end);
    if (errno == ERANGE || end == buf || *end != '\0') {
        return fail_at(p, "invalid float literal", tok.start, tok.end);
    }
    *out = value;
    return true;
}

static tess_expr *parse_expr(tess_parser *p);
static tess_expr *parse_expr_impl(tess_parser *p);

static tess_expr **parse_args(tess_parser *p, size_t *out_count,
                              uint32_t *out_end) {
    advance(p);
    tess_vec args = {0};
    if (p->cur.kind != TESS_TOK_RPAREN) {
        for (;;) {
            tess_expr *arg = parse_expr(p);
            if (arg == NULL) {
                return NULL;
            }
            if (!vec_push(p, &args, sizeof arg, &arg)) {
                return NULL;
            }
            if (p->cur.kind == TESS_TOK_COMMA) {
                advance(p);
                if (p->cur.kind == TESS_TOK_RPAREN) {
                    fail_at(p, "expected a parameter after `,`",
                            p->cur.start, p->cur.end);
                    return NULL;
                }
                continue;
            }
            break;
        }
    }
    *out_end = (uint32_t)p->cur.end;
    if (!expect(p, TESS_TOK_RPAREN, "`)` to close the argument list")) {
        return NULL;
    }
    *out_count = args.count;
    return args.items;
}

static tess_expr *fstring_concat(tess_parser *p, tess_expr *left,
                                 tess_expr *right) {
    if (left == NULL) return right;
    if (right == NULL) return left;
    tess_expr *bin = new_expr(p, TESS_EXPR_BINARY, left->start, right->end);
    if (bin == NULL) return NULL;
    bin->as.binary.op = TESS_BIN_ADD;
    bin->as.binary.lhs = left;
    bin->as.binary.rhs = right;
    return bin;
}

static tess_expr *fstring_text_part(tess_parser *p, size_t start, size_t end) {
    if (end <= start) return NULL;
    size_t len = 0;
    char *data = unescape_range(p, start, end, true, &len);
    if (data == NULL) return NULL;
    tess_expr *e = new_expr(p, TESS_EXPR_STRING, (uint32_t)start,
                            (uint32_t)end);
    if (e == NULL) return NULL;
    e->as.string.data = data;
    e->as.string.len = len;
    return e;
}

static tess_expr *fstring_expr_part(tess_parser *p, tess_expr *inner) {
    tess_expr *callee = new_expr(p, TESS_EXPR_IDENT, inner->start,
                                inner->start);
    if (callee == NULL) return NULL;
    callee->as.ident = tess_arena_strndup(&p->program->arena, "str", 3);
    if (callee->as.ident == NULL) {
        fail_oom(p);
        return NULL;
    }
    tess_expr **args = tess_arena_alloc(&p->program->arena, sizeof *args);
    if (args == NULL) {
        fail_oom(p);
        return NULL;
    }
    args[0] = inner;
    tess_expr *call = new_expr(p, TESS_EXPR_CALL, inner->start, inner->end);
    if (call == NULL) return NULL;
    call->as.call.callee = callee;
    call->as.call.args = args;
    call->as.call.arg_count = 1;
    return call;
}

/* Parse one `{ ... }` interpolation body in place, on the original source so
 * every node keeps absolute positions. The sub-parser is bounded by the
 * closing brace, so it can never read past the f-string. */
static tess_expr *parse_interpolation(tess_parser *p, size_t start,
                                      size_t end) {
    tess_parser sub = {0};
    sub.src = p->src;
    sub.len = end;
    sub.path = p->path;
    sub.program = p->program;
    sub.cur.kind = TESS_TOK_EOF;
    sub.next.kind = TESS_TOK_EOF;
    tess_lexer_init(&sub.lx, p->src, end);
    sub.lx.pos = start;
    lex_into(&sub, &sub.cur);
    if (!sub.failed) lex_into(&sub, &sub.next);
    tess_expr *e = sub.failed ? NULL : parse_expr(&sub);
    if (sub.failed) {
        fail_at(p, sub.message, sub.err_start, sub.err_end);
        return NULL;
    }
    if (e == NULL) {
        fail_at(p, "invalid interpolation expression", start, end);
        return NULL;
    }
    if (sub.cur.kind != TESS_TOK_EOF) {
        fail_at(p, "unexpected token after interpolation expression",
                sub.cur.start, sub.cur.end);
        return NULL;
    }
    return e;
}

static tess_expr *parse_fstring(tess_parser *p, tess_token tok) {
    size_t content_start = tok.start + 1;
    size_t content_end = tok.end - 1;
    tess_expr *result = NULL;
    size_t text_start = content_start;
    size_t i = content_start;
    while (i < content_end) {
        unsigned char c = (unsigned char)p->src[i];
        if (c == '\\') {
            i += 2;
            continue;
        }
        if (c == '{' && i + 1 < content_end && p->src[i + 1] == '{') {
            i += 2;
            continue;
        }
        if (c == '}' && i + 1 < content_end && p->src[i + 1] == '}') {
            i += 2;
            continue;
        }
        if (c == '{') {
            tess_expr *text = fstring_text_part(p, text_start, i);
            if (p->failed) return NULL;
            result = fstring_concat(p, result, text);
            if (result == NULL && text != NULL) return NULL;
            size_t expr_start = i + 1;
            size_t j = expr_start;
            int depth = 0;
            bool in_string = false;
            while (j < content_end) {
                char d = p->src[j];
                if (in_string) {
                    if (d == '\\') { j += 2; continue; }
                    if (d == '"') in_string = false;
                    j++;
                    continue;
                }
                if (d == '"') { in_string = true; j++; continue; }
                if (d == '{') { depth++; j++; continue; }
                if (d == '}') {
                    if (depth == 0) break;
                    depth--;
                }
                j++;
            }
            if (j >= content_end) {
                fail_at(p, "unterminated `{` in interpolated string", i,
                        content_end);
                return NULL;
            }
            tess_expr *inner = parse_interpolation(p, expr_start, j);
            if (inner == NULL) return NULL;
            tess_expr *part = fstring_expr_part(p, inner);
            if (part == NULL) return NULL;
            result = fstring_concat(p, result, part);
            if (result == NULL) return NULL;
            i = j + 1;
            text_start = i;
            continue;
        }
        if (c == '}') {
            fail_at(p, "unmatched `}` in interpolated string", i, i + 1);
            return NULL;
        }
        i++;
    }
    tess_expr *tail = fstring_text_part(p, text_start, content_end);
    if (p->failed) return NULL;
    result = fstring_concat(p, result, tail);
    if (result == NULL) {
        result = new_expr(p, TESS_EXPR_STRING, (uint32_t)content_start,
                          (uint32_t)content_start);
        if (result == NULL) return NULL;
        result->as.string.data = tess_arena_strndup(&p->program->arena, "", 0);
        result->as.string.len = 0;
    }
    result->start = (uint32_t)tok.start;
    result->end = (uint32_t)tok.end;
    return result;
}

static tess_expr *parse_primary(tess_parser *p) {
    tess_token tok = p->cur;
    switch (tok.kind) {
        case TESS_TOK_KW_IF: {
            /* `if` in expression position: `let m = if c { a } else { b };`.
             * Branches hold one expression each; it lowers to the same
             * ternary the `?:` form produces. */
            uint32_t start = (uint32_t)tok.start;
            advance(p);
            bool parenthesized = p->cur.kind == TESS_TOK_LPAREN;
            if (parenthesized) advance(p);
            tess_expr *cond = parse_expr(p);
            if (cond == NULL) return NULL;
            if (parenthesized &&
                !expect(p, TESS_TOK_RPAREN, "`)` after the condition"))
                return NULL;
            if (!expect(p, TESS_TOK_LBRACE, "`{` after the condition"))
                return NULL;
            tess_expr *then_expr = parse_expr(p);
            if (then_expr == NULL) return NULL;
            if (!expect(p, TESS_TOK_RBRACE, "`}` after the then value"))
                return NULL;
            if (p->cur.kind != TESS_TOK_KW_ELSE) {
                fail_at(p, "if used as an expression needs an `else`",
                        start, p->cur.end);
                return NULL;
            }
            advance(p);
            tess_expr *else_expr = NULL;
            if (p->cur.kind == TESS_TOK_KW_IF) {
                else_expr = parse_primary(p);
            } else {
                if (!expect(p, TESS_TOK_LBRACE, "`{` after `else`"))
                    return NULL;
                else_expr = parse_expr(p);
                if (else_expr == NULL) return NULL;
                if (!expect(p, TESS_TOK_RBRACE, "`}` after the else value"))
                    return NULL;
            }
            if (else_expr == NULL) return NULL;
            tess_expr *e = new_expr(p, TESS_EXPR_TERNARY, start,
                                    else_expr->end);
            if (e == NULL) return NULL;
            e->as.ternary.cond = cond;
            e->as.ternary.then_expr = then_expr;
            e->as.ternary.else_expr = else_expr;
            return e;
        }
        case TESS_TOK_KW_MATCH: {
            /* match lowers to a chain of ternaries on the existing AST:
             *   match x { case 1 => a, else => b }
             * becomes
             *   x == 1 ? a : b
             * so sema and codegen need no match-specific logic. */
            uint32_t start = (uint32_t)tok.start;
            advance(p);
            tess_expr *scrutinee = parse_expr(p);
            if (scrutinee == NULL) return NULL;
            if (!expect(p, TESS_TOK_LBRACE, "`{` after the match value"))
                return NULL;
            tess_vec patterns = {0}, values = {0};
            tess_expr *else_value = NULL;
            bool seen_else = false;
            while (p->cur.kind != TESS_TOK_RBRACE &&
                   p->cur.kind != TESS_TOK_EOF) {
                tess_expr *pattern = NULL;
                if (p->cur.kind == TESS_TOK_KW_ELSE) {
                    if (seen_else) {
                        fail_at(p, "duplicate `else` arm", p->cur.start,
                                p->cur.end);
                        return NULL;
                    }
                    seen_else = true;
                    advance(p);
                } else {
                    if (!token_is_word(p, p->cur, "case")) {
                        fail_at(p, "expected `case` or `else` in match",
                                p->cur.start, p->cur.end);
                        return NULL;
                    }
                    advance(p);
                    pattern = parse_expr(p);
                    if (pattern == NULL) return NULL;
                }
                if (!expect(p, TESS_TOK_FATARROW,
                            "`=>` after the match arm")) return NULL;
                tess_expr *value = parse_expr(p);
                if (value == NULL) return NULL;
                if (seen_else) {
                    else_value = value;
                } else if (!vec_push(p, &patterns, sizeof pattern, &pattern) ||
                           !vec_push(p, &values, sizeof value, &value)) {
                    return NULL;
                }
                if (p->cur.kind == TESS_TOK_COMMA) advance(p);
                else break;
            }
            uint32_t end = (uint32_t)p->cur.end;
            if (!expect(p, TESS_TOK_RBRACE, "`}` after match arms"))
                return NULL;
            if (!seen_else) {
                fail_at(p,
                        "match needs an `else` arm until enums are supported",
                        start, end);
                return NULL;
            }
            tess_expr *result = else_value;
            for (size_t i = patterns.count; i > 0; i--) {
                tess_expr *cond =
                    new_expr(p, TESS_EXPR_BINARY, start, end);
                if (cond == NULL) return NULL;
                cond->as.binary.op = TESS_BIN_EQ;
                cond->as.binary.lhs = scrutinee;
                cond->as.binary.rhs = ((tess_expr **)patterns.items)[i - 1];
                tess_expr *tern =
                    new_expr(p, TESS_EXPR_TERNARY, start, end);
                if (tern == NULL) return NULL;
                tern->as.ternary.cond = cond;
                tern->as.ternary.then_expr =
                    ((tess_expr **)values.items)[i - 1];
                tern->as.ternary.else_expr = result;
                result = tern;
            }
            return result;
        }
        case TESS_TOK_IDENT: {
            if (tok.end - tok.start == 1 && p->src[tok.start] == 'f' &&
                p->next.kind == TESS_TOK_STRING && p->next.start == tok.end) {
                tess_token str_tok = p->next;
                advance(p); /* `f` */
                advance(p); /* the string */
                return parse_fstring(p, str_tok);
            }
            advance(p);
            char *name = copy_ident(p, tok);
            if (name == NULL) {
                return NULL;
            }
            tess_expr *e = new_expr(p, TESS_EXPR_IDENT, (uint32_t)tok.start,
                                    (uint32_t)tok.end);
            if (e == NULL) {
                return NULL;
            }
            e->as.ident = name;
            if (p->cur.kind == TESS_TOK_LBRACE &&
                p->next.kind == TESS_TOK_IDENT &&
                peek_kind_ahead(p, 1) == TESS_TOK_COLON) {
                advance(p);
                tess_vec names = {0}, values = {0};
                while (p->cur.kind != TESS_TOK_RBRACE && p->cur.kind != TESS_TOK_EOF) {
                    if (p->cur.kind != TESS_TOK_IDENT) {
                        fail_at(p, "expected a record field name", p->cur.start, p->cur.end);
                        return NULL;
                    }
                    char *field = copy_ident(p, p->cur);
                    advance(p);
                    if (!expect(p, TESS_TOK_COLON, "`:` after record field name")) return NULL;
                    tess_expr *value = parse_expr(p);
                    if (!value || !vec_push(p, &names, sizeof field, &field) ||
                        !vec_push(p, &values, sizeof value, &value)) return NULL;
                    if (p->cur.kind != TESS_TOK_COMMA) break;
                    advance(p);
                }
                uint32_t end = (uint32_t)p->cur.end;
                if (!expect(p, TESS_TOK_RBRACE, "`}` after record initializer")) return NULL;
                tess_expr *init = new_expr(p, TESS_EXPR_RECORD_INIT, e->start, end);
                if (init == NULL) return NULL;
                init->as.record_init.type_name = name;
                init->as.record_init.names = names.items;
                init->as.record_init.values = values.items;
                init->as.record_init.count = names.count;
                return init;
            }
            return e;
        }
        case TESS_TOK_INT: {
            int64_t value = 0;
            if (!parse_int_token(p, tok, &value)) {
                return NULL;
            }
            advance(p);
            tess_expr *e = new_expr(p, TESS_EXPR_INT, (uint32_t)tok.start,
                                    (uint32_t)tok.end);
            if (e == NULL) {
                return NULL;
            }
            e->as.int_value = value;
            return e;
        }
        case TESS_TOK_FLOAT: {
            double value = 0;
            if (!parse_float_token(p, tok, &value)) {
                return NULL;
            }
            advance(p);
            tess_expr *e = new_expr(p, TESS_EXPR_FLOAT, (uint32_t)tok.start,
                                    (uint32_t)tok.end);
            if (e == NULL) {
                return NULL;
            }
            e->as.float_value = value;
            return e;
        }
        case TESS_TOK_RAW_STRING: {
            /* Raw strings keep every byte between the quotes verbatim. */
            size_t len = tok.end - tok.start - 2;
            char *data = tess_arena_alloc(&p->program->arena, len + 1);
            if (data == NULL) {
                fail_oom(p);
                return NULL;
            }
            memcpy(data, p->src + tok.start + 1, len);
            data[len] = '\0';
            advance(p);
            tess_expr *e = new_expr(p, TESS_EXPR_STRING, (uint32_t)tok.start,
                                    (uint32_t)tok.end);
            if (e == NULL) return NULL;
            e->as.string.data = data;
            e->as.string.len = len;
            return e;
        }
        case TESS_TOK_STRING: {
            size_t len = 0;
            char *data = unescape_string(p, tok, &len);
            if (data == NULL) {
                return NULL;
            }
            advance(p);
            tess_expr *e = new_expr(p, TESS_EXPR_STRING, (uint32_t)tok.start,
                                    (uint32_t)tok.end);
            if (e == NULL) {
                return NULL;
            }
            e->as.string.data = data;
            e->as.string.len = len;
            return e;
        }
        case TESS_TOK_KW_TRUE:
        case TESS_TOK_KW_FALSE: {
            advance(p);
            tess_expr *e = new_expr(p, TESS_EXPR_BOOL, (uint32_t)tok.start,
                                    (uint32_t)tok.end);
            if (e == NULL) {
                return NULL;
            }
            e->as.bool_value = tok.kind == TESS_TOK_KW_TRUE;
            return e;
        }
        case TESS_TOK_KW_NULL: {
            advance(p);
            return new_expr(p, TESS_EXPR_NULL, (uint32_t)tok.start,
                            (uint32_t)tok.end);
        }
        case TESS_TOK_AT: {
            advance(p);
            if (p->cur.kind != TESS_TOK_IDENT) {
                fail_at(p, "expected a module name after `@`", p->cur.start,
                        p->cur.end);
                return NULL;
            }
            char *name = copy_ident(p, p->cur);
            if (name == NULL) {
                return NULL;
            }
            uint32_t end = (uint32_t)p->cur.end;
            advance(p);
            tess_expr *e = new_expr(p, TESS_EXPR_MODULE, (uint32_t)tok.start,
                                    end);
            if (e == NULL) {
                return NULL;
            }
            e->as.module = name;
            return e;
        }
        case TESS_TOK_LPAREN: {
            uint32_t start = (uint32_t)tok.start;
            advance(p);
            tess_expr *e = parse_expr(p);
            if (e == NULL) {
                return NULL;
            }
            uint32_t end = (uint32_t)p->cur.end;
            if (!expect(p, TESS_TOK_RPAREN, "`)` to close the group")) {
                return NULL;
            }
            e->start = start;
            e->end = end;
            return e;
        }
        case TESS_TOK_LBRACKET: {
            tess_vec items = {0};
            uint32_t start = (uint32_t)tok.start;
            advance(p);
            while (p->cur.kind != TESS_TOK_RBRACKET && p->cur.kind != TESS_TOK_EOF) {
                tess_expr *item = parse_expr(p);
                if (item == NULL || !vec_push(p, &items, sizeof item, &item)) return NULL;
                /* [value; count] repeats one value: a compact way to fill an
                 * array with a default, as in [0.0; 4]. */
                if (items.count == 1 && p->cur.kind == TESS_TOK_SEMI) {
                    advance(p);
                    tess_token count_tok = p->cur;
                    int64_t count = 0;
                    if (count_tok.kind != TESS_TOK_INT ||
                        !parse_int_token(p, count_tok, &count)) {
                        fail_at(p, "repeat count must be an integer literal",
                                count_tok.start, count_tok.end);
                        return NULL;
                    }
                    if (count <= 0 || count > (1 << 20)) {
                        fail_at(p, "repeat count is out of range",
                                count_tok.start, count_tok.end);
                        return NULL;
                    }
                    advance(p);
                    items.count = 0;
                    for (int64_t k = 0; k < count; k++)
                        if (!vec_push(p, &items, sizeof item, &item)) return NULL;
                    break;
                }
                if (p->cur.kind != TESS_TOK_COMMA) break;
                advance(p);
            }
            uint32_t end = (uint32_t)p->cur.end;
            if (!expect(p, TESS_TOK_RBRACKET, "`]` after array literal")) return NULL;
            if (items.count == 0) {
                fail_at(p, "array literal cannot be empty", start, end);
                return NULL;
            }
            tess_expr *e = new_expr(p, TESS_EXPR_ARRAY, start, end);
            if (e == NULL) return NULL;
            e->as.array.items = items.items;
            e->as.array.count = items.count;
            return e;
        }
        default:
            fail_at(p, "expected an expression", tok.start, tok.end);
            return NULL;
    }
}

static tess_expr *parse_postfix(tess_parser *p) {
    tess_expr *e = parse_primary(p);
    if (e == NULL) {
        return NULL;
    }
    for (;;) {
        if (p->cur.kind == TESS_TOK_DOT) {
            advance(p);
            if (p->cur.kind != TESS_TOK_IDENT) {
                fail_at(p, "expected a member name after `.`", p->cur.start,
                        p->cur.end);
                return NULL;
            }
            tess_token name_tok = p->cur;
            advance(p);
            char *name = copy_ident(p, name_tok);
            if (name == NULL) {
                return NULL;
            }
            tess_expr *member =
                new_expr(p, TESS_EXPR_MEMBER, e->start, (uint32_t)name_tok.end);
            if (member == NULL) {
                return NULL;
            }
            member->as.member.object = e;
            member->as.member.name = name;
            e = member;
        } else if (p->cur.kind == TESS_TOK_LPAREN) {
            size_t argc = 0;
            uint32_t end = 0;
            tess_expr **args = parse_args(p, &argc, &end);
            if (args == NULL && p->failed) {
                return NULL;
            }
            tess_expr *call = new_expr(p, TESS_EXPR_CALL, e->start, end);
            if (call == NULL) {
                return NULL;
            }
            call->as.call.callee = e;
            call->as.call.args = args;
            call->as.call.arg_count = argc;
            e = call;
        } else if (p->cur.kind == TESS_TOK_LBRACKET) {
            advance(p);
            tess_expr *first = NULL;
            if (p->cur.kind != TESS_TOK_COLON) first = parse_expr(p);
            if (p->cur.kind == TESS_TOK_COLON) {
                advance(p);
                tess_expr *last = p->cur.kind == TESS_TOK_RBRACKET ? NULL : parse_expr(p);
                if (!expect(p, TESS_TOK_RBRACKET, "`]` after slice")) return NULL;
                tess_expr *sub = new_expr(p, TESS_EXPR_SLICE, e->start, (uint32_t)p->cur.end);
                if (sub == NULL) return NULL;
                sub->as.slice.object = e; sub->as.slice.start = first; sub->as.slice.end = last;
                e = sub;
                continue;
            }
            if (first == NULL || !expect(p, TESS_TOK_RBRACKET, "`]` after the index")) return NULL;
            tess_expr *sub = new_expr(p, TESS_EXPR_INDEX, e->start, first->end);
            if (sub == NULL) return NULL;
            sub->as.index.object = e; sub->as.index.index = first;
            e = sub;
        } else {
            break;
        }
    }
    return e;
}

static tess_expr *parse_unary_impl(tess_parser *p);

static tess_expr *parse_unary(tess_parser *p) {
    if (p->depth >= TESS_MAX_DEPTH) {
        fail_at(p, "maximum expression nesting depth exceeded", p->cur.start,
               p->cur.end);
        return NULL;
    }
    p->depth++;
    tess_expr *e = parse_unary_impl(p);
    p->depth--;
    return e;
}

static tess_expr *parse_unary_impl(tess_parser *p) {
    tess_unary_op op;
    /* `await` is contextual, so it stays usable as an ordinary name. */
    if (p->cur.kind == TESS_TOK_IDENT && token_is_word(p, p->cur, "await") &&
        p->next.kind != TESS_TOK_SEMI && p->next.kind != TESS_TOK_EOF) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        tess_expr *operand = parse_unary(p);
        if (operand == NULL) return NULL;
        tess_expr *e = new_expr(p, TESS_EXPR_UNARY, start, operand->end);
        if (e == NULL) return NULL;
        e->as.unary.op = TESS_UN_AWAIT;
        e->as.unary.operand = operand;
        return e;
    }
    switch (p->cur.kind) {
        case TESS_TOK_BANG: op = TESS_UN_NOT; break;
        case TESS_TOK_MINUS: op = TESS_UN_NEG; break;
        case TESS_TOK_PLUS: op = TESS_UN_POS; break;
        case TESS_TOK_TILDE: op = TESS_UN_BIT_NOT; break;
        case TESS_TOK_AMP: op = TESS_UN_ADDRESS; break;
        case TESS_TOK_STAR: op = TESS_UN_DEREFERENCE; break;
        default: return parse_postfix(p);
    }
    uint32_t start = (uint32_t)p->cur.start;
    advance(p);
    /* Recurse through the guarded wrapper: a chain of unary operators must be
     * depth-checked just like parenthesized nesting. */
    tess_expr *operand = parse_unary(p);
    if (operand == NULL) {
        return NULL;
    }
    tess_expr *e = new_expr(p, TESS_EXPR_UNARY, start, operand->end);
    if (e == NULL) {
        return NULL;
    }
    e->as.unary.op = op;
    e->as.unary.operand = operand;
    return e;
}

static int binary_prec(tess_token_kind kind) {
    switch (kind) {
        case TESS_TOK_OROR: return 1;
        case TESS_TOK_ANDAND: return 2;
        case TESS_TOK_PIPE: return 3;
        case TESS_TOK_CARET: return 4;
        case TESS_TOK_AMP: return 5;
        case TESS_TOK_EQEQ:
        case TESS_TOK_NEQ: return 6;
        case TESS_TOK_LT:
        case TESS_TOK_LE:
        case TESS_TOK_GT:
        case TESS_TOK_GE: return 7;
        case TESS_TOK_SHL:
        case TESS_TOK_SHR: return 8;
        case TESS_TOK_PLUS:
        case TESS_TOK_MINUS: return 9;
        case TESS_TOK_STAR:
        case TESS_TOK_SLASH:
        case TESS_TOK_PERCENT: return 10;
        default: return 0;
    }
}

static tess_binary_op binary_op(tess_token_kind kind) {
    switch (kind) {
        case TESS_TOK_OROR: return TESS_BIN_OR;
        case TESS_TOK_ANDAND: return TESS_BIN_AND;
        case TESS_TOK_PIPE: return TESS_BIN_BIT_OR;
        case TESS_TOK_CARET: return TESS_BIN_BIT_XOR;
        case TESS_TOK_AMP: return TESS_BIN_BIT_AND;
        case TESS_TOK_EQEQ: return TESS_BIN_EQ;
        case TESS_TOK_NEQ: return TESS_BIN_NE;
        case TESS_TOK_LT: return TESS_BIN_LT;
        case TESS_TOK_LE: return TESS_BIN_LE;
        case TESS_TOK_GT: return TESS_BIN_GT;
        case TESS_TOK_GE: return TESS_BIN_GE;
        case TESS_TOK_PLUS: return TESS_BIN_ADD;
        case TESS_TOK_MINUS: return TESS_BIN_SUB;
        case TESS_TOK_STAR: return TESS_BIN_MUL;
        case TESS_TOK_SLASH: return TESS_BIN_DIV;
        case TESS_TOK_PERCENT: return TESS_BIN_MOD;
        case TESS_TOK_SHL: return TESS_BIN_SHL;
        case TESS_TOK_SHR: return TESS_BIN_SHR;
        default: return TESS_BIN_ADD;
    }
}

static tess_expr *parse_binary(tess_parser *p, int min_prec) {
    tess_expr *lhs = parse_unary(p);
    if (lhs == NULL) {
        return NULL;
    }
    for (;;) {
        int prec = binary_prec(p->cur.kind);
        if (prec == 0 || prec < min_prec) {
            break;
        }
        tess_token_kind kind = p->cur.kind;
        uint32_t start = lhs->start;
        advance(p);
        tess_expr *rhs = parse_binary(p, prec + 1);
        if (rhs == NULL) {
            return NULL;
        }
        tess_expr *e = new_expr(p, TESS_EXPR_BINARY, start, rhs->end);
        if (e == NULL) {
            return NULL;
        }
        e->as.binary.op = binary_op(kind);
        e->as.binary.lhs = lhs;
        e->as.binary.rhs = rhs;
        lhs = e;
    }
    return lhs;
}

/* Parenthesized expressions, nested calls, and ternary branches all recurse
 * through this entry point. Bound the complete expression tree before it can
 * exhaust the C stack in parsing or later recursive AST passes. */
static tess_expr *parse_expr(tess_parser *p) {
    if (p->depth >= TESS_MAX_DEPTH) {
        fail_at(p, "maximum expression nesting depth exceeded", p->cur.start,
                p->cur.end);
        return NULL;
    }
    p->depth++;
    tess_expr *e = parse_expr_impl(p);
    p->depth--;
    return e;
}

static tess_expr *parse_expr_impl(tess_parser *p) {
    tess_expr *cond = parse_binary(p, 1);
    if (cond == NULL) {
        return NULL;
    }
    if (p->cur.kind != TESS_TOK_QUESTION) {
        return cond;
    }
    advance(p);
    /* Recursive branches are guarded by parse_expr. */
    tess_expr *then_expr = parse_expr(p);
    if (then_expr == NULL) {
        return NULL;
    }
    if (!expect(p, TESS_TOK_COLON, "`:` in a conditional expression")) {
        return NULL;
    }
    tess_expr *else_expr = parse_expr(p);
    if (else_expr == NULL) {
        return NULL;
    }
    tess_expr *e = new_expr(p, TESS_EXPR_TERNARY, cond->start, else_expr->end);
    if (e == NULL) {
        return NULL;
    }
    e->as.ternary.cond = cond;
    e->as.ternary.then_expr = then_expr;
    e->as.ternary.else_expr = else_expr;
    return e;
}

static tess_stmt *parse_block_body(tess_parser *p) {
    uint32_t start = (uint32_t)p->cur.start;
    if (!expect(p, TESS_TOK_LBRACE, "`{` to open a block")) return NULL;
    tess_vec items = {0};
    while (p->cur.kind != TESS_TOK_RBRACE &&
           p->cur.kind != TESS_TOK_EOF) {
        tess_stmt *stmt = parse_statement(p);
        if (stmt == NULL) {
            if (!p->failed) break;
            parser_recover(p, true);
            continue;
        }
        if (stmt->kind != TESS_STMT_EMPTY) {
            if (!vec_push(p, &items, sizeof stmt, &stmt)) {
                return NULL;
            }
        }
    }
    uint32_t end = (uint32_t)p->cur.end;
    if (p->failed) return NULL;
    if (!expect(p, TESS_TOK_RBRACE, "`}` to close the block")) {
        return NULL;
    }
    tess_stmt *block = new_stmt(p, TESS_STMT_BLOCK, start, end);
    if (block == NULL) {
        return NULL;
    }
    block->as.block.items = items.items;
    block->as.block.count = items.count;
    return block;
}

static bool token_is_word(const tess_parser *p, tess_token tok,
                          const char *word) {
    size_t n = strlen(word);
    return tok.kind == TESS_TOK_IDENT && (size_t)(tok.end - tok.start) == n &&
           memcmp(p->src + tok.start, word, n) == 0;
}

static tess_expr *synthetic_ident(tess_parser *p, const char *name,
                                 uint32_t start, uint32_t end) {
    tess_expr *e = new_expr(p, TESS_EXPR_IDENT, start, end);
    if (e == NULL) return NULL;
    e->as.ident = tess_arena_strndup(&p->program->arena, name, strlen(name));
    if (e->as.ident == NULL) {
        fail_oom(p);
        return NULL;
    }
    return e;
}

static tess_expr *synthetic_int(tess_parser *p, int64_t value,
                               uint32_t start, uint32_t end) {
    tess_expr *e = new_expr(p, TESS_EXPR_INT, start, end);
    if (e == NULL) return NULL;
    e->as.int_value = value;
    return e;
}

static tess_expr *synthetic_binary(tess_parser *p, tess_binary_op op,
                                  tess_expr *lhs, tess_expr *rhs,
                                  uint32_t start, uint32_t end) {
    if (lhs == NULL || rhs == NULL) return NULL;
    tess_expr *e = new_expr(p, TESS_EXPR_BINARY, start, end);
    if (e == NULL) return NULL;
    e->as.binary.op = op;
    e->as.binary.lhs = lhs;
    e->as.binary.rhs = rhs;
    return e;
}

/* Parse `for name in ...`:
 *   for i in a..b      -> C-style loop with an exclusive bound
 *   for i in a..=b     -> inclusive bound
 *   for x in items     -> foreach node (handled by sema and codegen)
 * The upper bound of a range is bound to a temporary so it is evaluated
 * exactly once. */
/* Optional `reduction(+: total, count)` clause of a parallel loop. */
static bool parse_reduction_clause(tess_parser *p, tess_vec *vars,
                                   tess_vec *ops) {
    if (p->cur.kind != TESS_TOK_IDENT || !token_is_word(p, p->cur, "reduction"))
        return true;
    advance(p);
    if (!expect(p, TESS_TOK_LPAREN, "`(` after `reduction`")) return false;
    for (;;) {
        tess_binary_op op;
        switch (p->cur.kind) {
            case TESS_TOK_PLUS: op = TESS_BIN_ADD; break;
            case TESS_TOK_MINUS: op = TESS_BIN_SUB; break;
            case TESS_TOK_STAR: op = TESS_BIN_MUL; break;
            case TESS_TOK_AMP: op = TESS_BIN_BIT_AND; break;
            case TESS_TOK_PIPE: op = TESS_BIN_BIT_OR; break;
            case TESS_TOK_CARET: op = TESS_BIN_BIT_XOR; break;
            default:
                fail_at(p, "expected a reduction operator (+ - * & | ^)",
                        p->cur.start, p->cur.end);
                return false;
        }
        advance(p);
        if (!expect(p, TESS_TOK_COLON, "`:` after the reduction operator"))
            return false;
        for (;;) {
            if (p->cur.kind != TESS_TOK_IDENT) {
                fail_at(p, "expected a variable in the reduction clause",
                        p->cur.start, p->cur.end);
                return false;
            }
            char *name = copy_ident(p, p->cur);
            if (name == NULL) return false;
            advance(p);
            int op_value = (int)op;
            if (!vec_push(p, vars, sizeof name, &name) ||
                !vec_push(p, ops, sizeof op_value, &op_value))
                return false;
            if (p->cur.kind == TESS_TOK_COMMA) { advance(p); continue; }
            break;
        }
        if (p->cur.kind == TESS_TOK_RPAREN) { advance(p); return true; }
        if (p->cur.kind != TESS_TOK_COMMA) {
            fail_at(p, "expected `,` or `)` in the reduction clause",
                    p->cur.start, p->cur.end);
            return false;
        }
        advance(p);
    }
}

static tess_stmt *parse_for_in(tess_parser *p, uint32_t start) {
    if (p->cur.kind != TESS_TOK_IDENT) {
        fail_at(p, "expected a loop variable after `for`", p->cur.start,
                p->cur.end);
        return NULL;
    }
    tess_token var_tok = p->cur;
    char *var = copy_ident(p, var_tok);
    if (var == NULL) return NULL;
    advance(p);
    if (!token_is_word(p, p->cur, "in")) {
        fail_at(p, "expected `in` after the loop variable", p->cur.start,
                p->cur.end);
        return NULL;
    }
    advance(p);

    tess_expr *first = parse_expr(p);
    if (first == NULL) return NULL;

    if (p->cur.kind == TESS_TOK_DOTDOT || p->cur.kind == TESS_TOK_DOTDOTEQ) {
        bool inclusive = p->cur.kind == TESS_TOK_DOTDOTEQ;
        advance(p);
        tess_expr *last = parse_expr(p);
        if (last == NULL) return NULL;
        tess_vec reduction_vars = {0}, reduction_ops = {0};
        if (!parse_reduction_clause(p, &reduction_vars, &reduction_ops))
            return NULL;
        tess_stmt *body = parse_statement(p);
        if (body == NULL) return NULL;

        char end_name[64];
        snprintf(end_name, sizeof end_name, "__for_end_%u", start);

        tess_stmt *end_decl = new_stmt(p, TESS_STMT_ASSIGN, start, last->end);
        if (end_decl == NULL) return NULL;
        end_decl->as.assign.target =
            synthetic_ident(p, end_name, start, start);
        end_decl->as.assign.value = last;
        end_decl->as.assign.declaration = true;
        if (end_decl->as.assign.target == NULL) return NULL;

        tess_stmt *init = new_stmt(p, TESS_STMT_ASSIGN, var_tok.start,
                                   first->end);
        if (init == NULL) return NULL;
        init->as.assign.target =
            synthetic_ident(p, var, var_tok.start, var_tok.end);
        init->as.assign.value = first;
        init->as.assign.declaration = true;
        if (init->as.assign.target == NULL) return NULL;

        tess_expr *cond = synthetic_binary(
            p, inclusive ? TESS_BIN_LE : TESS_BIN_LT,
            synthetic_ident(p, var, var_tok.start, var_tok.end),
            synthetic_ident(p, end_name, last->start, last->end),
            var_tok.start, last->end);
        if (cond == NULL) return NULL;

        tess_expr *step = new_expr(p, TESS_EXPR_ASSIGN, var_tok.start,
                                   last->end);
        if (step == NULL) return NULL;
        step->as.assign.target =
            synthetic_ident(p, var, var_tok.start, var_tok.end);
        step->as.assign.value = synthetic_binary(
            p, TESS_BIN_ADD,
            synthetic_ident(p, var, var_tok.start, var_tok.end),
            synthetic_int(p, 1, var_tok.start, var_tok.end),
            var_tok.start, var_tok.end);
        if (step->as.assign.target == NULL ||
            step->as.assign.value == NULL) return NULL;

        tess_stmt *loop = new_stmt(p, TESS_STMT_FOR, start, body->end);
        if (loop == NULL) return NULL;
        loop->as.for_stmt.init = init;
        loop->as.for_stmt.condition = cond;
        loop->as.for_stmt.step = step;
        loop->as.for_stmt.body = body;
        loop->as.for_stmt.reduction_vars = reduction_vars.items;
        loop->as.for_stmt.reduction_ops = reduction_ops.items;
        loop->as.for_stmt.reduction_count = reduction_vars.count;

        tess_vec items = {0};
        if (!vec_push(p, &items, sizeof end_decl, &end_decl) ||
            !vec_push(p, &items, sizeof loop, &loop)) return NULL;
        tess_stmt *block = new_stmt(p, TESS_STMT_BLOCK, start, body->end);
        if (block == NULL) return NULL;
        block->as.block.items = items.items;
        block->as.block.count = items.count;
        return block;
    }

    tess_stmt *body = parse_statement(p);
    if (body == NULL) return NULL;
    tess_stmt *loop = new_stmt(p, TESS_STMT_FOR, start, body->end);
    if (loop == NULL) return NULL;
    loop->as.for_stmt.init = NULL;
    loop->as.for_stmt.condition = NULL;
    loop->as.for_stmt.step = NULL;
    loop->as.for_stmt.body = body;
    loop->as.for_stmt.foreach = true;
    loop->as.for_stmt.foreach_var = var;
    loop->as.for_stmt.iterable = first;
    return loop;
}

static bool compound_op_from_token(tess_token_kind kind, tess_binary_op *out) {
    switch (kind) {
        case TESS_TOK_PLUS_EQ: *out = TESS_BIN_ADD; return true;
        case TESS_TOK_MINUS_EQ: *out = TESS_BIN_SUB; return true;
        case TESS_TOK_STAR_EQ: *out = TESS_BIN_MUL; return true;
        case TESS_TOK_SLASH_EQ: *out = TESS_BIN_DIV; return true;
        case TESS_TOK_PERCENT_EQ: *out = TESS_BIN_MOD; return true;
        default: return false;
    }
}

static tess_stmt *parse_statement_impl(tess_parser *p) {    if (p->cur.kind == TESS_TOK_KW_UNSAFE) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        if (p->cur.kind == TESS_TOK_KW_FN) {
            tess_stmt *fn_stmt = parse_fn(p, false);
            if (fn_stmt != NULL && fn_stmt->kind == TESS_STMT_FN)
                fn_stmt->as.fn.is_unsafe = true;
            return fn_stmt;
        }
        tess_stmt *body = parse_block_body(p);
        if (body == NULL) return NULL;
        tess_stmt *stmt = new_stmt(p, TESS_STMT_UNSAFE, start, body->end);
        if (stmt != NULL) stmt->as.unsafe_body = body;
        return stmt;
    }
    if (p->cur.kind == TESS_TOK_KW_ASM) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        bool is_volatile = false;
        if (p->cur.kind == TESS_TOK_KW_VOLATILE) { is_volatile = true; advance(p); }
        if (!expect(p, TESS_TOK_LPAREN, "`(` after asm")) return NULL;
        if (p->cur.kind != TESS_TOK_STRING) {
            fail_at(p, "asm currently requires one string template", p->cur.start, p->cur.end);
            return NULL;
        }
        size_t n = 0;
        char *text = unescape_string(p, p->cur, &n);
        if (text == NULL) return NULL;
        uint32_t end = (uint32_t)p->cur.end;
        advance(p);
        if (!expect(p, TESS_TOK_RPAREN, "`)` after asm template") ||
            !expect(p, TESS_TOK_SEMI, "`;` after asm")) return NULL;
        tess_stmt *stmt = new_stmt(p, TESS_STMT_ASM, start, end);
        if (stmt != NULL) { stmt->as.assembly.text = text; stmt->as.assembly.is_volatile = is_volatile; }
        return stmt;
    }
    if (p->cur.kind == TESS_TOK_SEMI) {
        uint32_t start = (uint32_t)p->cur.start;
        uint32_t end = (uint32_t)p->cur.end;
        advance(p);
        return new_stmt(p, TESS_STMT_EMPTY, start, end);
    }
    if (p->cur.kind == TESS_TOK_LBRACE) {
        return parse_block_body(p);
    }
    if (p->cur.kind == TESS_TOK_KW_LINK) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        if (p->cur.kind != TESS_TOK_STRING) {
            fail_at(p, "expected a library name after `link`",
                    p->cur.start, p->cur.end);
            return NULL;
        }
        size_t len = 0;
        char *library = unescape_string(p, p->cur, &len);
        if (library == NULL) return NULL;
        if (strlen(library) != len) {
            fail_at(p, "library name cannot contain a NUL byte",
                    p->cur.start, p->cur.end);
            return NULL;
        }
        /* `--compile` passes this as a single `-l<name>` argument. Reject
         * characters that could select an explicit path (`-l:` / `-l/`),
         * traverse directories, or inject control bytes. */
        if (len == 0 || library[0] == '-' || library[0] == '.' ) {
            fail_at(p, "library name is empty or starts with `-`/`.`",
                    p->cur.start, p->cur.end);
            return NULL;
        }
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)library[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '+' || c == '-' || c == '.')) {
                fail_at(p, "library name contains an unsafe character",
                        p->cur.start, p->cur.end);
                return NULL;
            }
        }
        advance(p);
        uint32_t end = (uint32_t)p->cur.end;
        if (p->cur.kind == TESS_TOK_SEMI) {
            end = (uint32_t)p->cur.end;
            advance(p);
        }
        tess_stmt *stmt = new_stmt(p, TESS_STMT_LINK, start, end);
        if (stmt == NULL) return NULL;
        stmt->as.link.library = library;
        return stmt;
    }
    if (p->cur.kind == TESS_TOK_KW_IF) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        bool parenthesized = p->cur.kind == TESS_TOK_LPAREN;
        if (parenthesized) advance(p);
        tess_expr *cond = parse_expr(p);
        if (cond == NULL) {
            return NULL;
        }
        if (parenthesized &&
            !expect(p, TESS_TOK_RPAREN, "`)` after the condition")) {
            return NULL;
        }
        tess_stmt *then_branch = parse_statement(p);
        if (then_branch == NULL) {
            return NULL;
        }
        tess_stmt *else_branch = NULL;
        if (p->cur.kind == TESS_TOK_KW_ELSE) {
            advance(p);
            else_branch = parse_statement(p);
            if (else_branch == NULL) {
                return NULL;
            }
        }
        uint32_t end = else_branch ? else_branch->end : then_branch->end;
        tess_stmt *stmt = new_stmt(p, TESS_STMT_IF, start, end);
        if (stmt == NULL) {
            return NULL;
        }
        stmt->as.if_stmt.cond = cond;
        stmt->as.if_stmt.then_branch = then_branch;
        stmt->as.if_stmt.else_branch = else_branch;
        return stmt;
    }
    if (p->cur.kind == TESS_TOK_KW_WHILE) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        bool parenthesized = p->cur.kind == TESS_TOK_LPAREN;
        if (parenthesized) advance(p);
        tess_expr *cond = parse_expr(p);
        if (cond == NULL) {
            return NULL;
        }
        if (parenthesized &&
            !expect(p, TESS_TOK_RPAREN, "`)` after the condition")) {
            return NULL;
        }
        tess_stmt *body = parse_statement(p);
        if (body == NULL) {
            return NULL;
        }
        tess_stmt *stmt = new_stmt(p, TESS_STMT_WHILE, start, body->end);
        if (stmt == NULL) {
            return NULL;
        }
        stmt->as.while_stmt.cond = cond;
        stmt->as.while_stmt.body = body;
        return stmt;
    }
    bool parallel = false;
    /* `parallel` is contextual, so it stays usable as an ordinary name. */
    if (p->cur.kind == TESS_TOK_IDENT && token_is_word(p, p->cur, "parallel") &&
        p->next.kind == TESS_TOK_KW_FOR) {
        parallel = true;
        advance(p);
    }
    if (p->cur.kind == TESS_TOK_IDENT && token_is_word(p, p->cur, "parallel") &&
        p->next.kind == TESS_TOK_LBRACE) {
        /* parallel { section; section; }: each direct statement is a section. */
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        tess_stmt *body = parse_block_body(p);
        if (body == NULL) return NULL;
        tess_stmt *stmt = new_stmt(p, TESS_STMT_PARALLEL, start, body->end);
        if (stmt == NULL) return NULL;
        stmt->as.parallel_body = body;
        return stmt;
    }
    if (p->cur.kind == TESS_TOK_KW_FOR) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        if (p->cur.kind != TESS_TOK_LPAREN) {
            tess_stmt *loop = parse_for_in(p, start);
            /* A range loop is wrapped in a block holding the range end and
             * the loop itself; mark the loop, not the block. */
            if (loop != NULL && loop->kind == TESS_STMT_FOR) {
                loop->as.for_stmt.parallel = parallel;
            } else if (loop != NULL && loop->kind == TESS_STMT_BLOCK) {
                for (size_t i = 0; i < loop->as.block.count; i++)
                    if (loop->as.block.items[i]->kind == TESS_STMT_FOR)
                        loop->as.block.items[i]->as.for_stmt.parallel = parallel;
            }
            return loop;
        }
        if (!expect(p, TESS_TOK_LPAREN, "`(` after `for`")) return NULL;

        /* The initializer reuses normal declaration/assignment syntax and
         * consumes its terminating semicolon. An empty one is legal. */
        tess_stmt *init = parse_statement(p);
        if (init == NULL) return NULL;

        tess_expr *condition = NULL;
        if (p->cur.kind != TESS_TOK_SEMI) {
            condition = parse_expr(p);
            if (condition == NULL) return NULL;
        }
        if (!expect(p, TESS_TOK_SEMI, "`;` after the for condition"))
            return NULL;

        tess_expr *step = NULL;
        if (p->cur.kind != TESS_TOK_RPAREN) {
            tess_expr *target = parse_expr(p);
            if (target == NULL) return NULL;
            tess_expr *value = NULL;
            tess_binary_op compound_op;
            if (compound_op_from_token(p->cur.kind, &compound_op)) {
                advance(p);
                tess_expr *rhs = parse_expr(p);
                if (rhs == NULL) return NULL;
                value = synthetic_binary(p, compound_op, target, rhs,
                                         target->start, rhs->end);
                if (value == NULL) return NULL;
            } else {
                if (!expect(p, TESS_TOK_EQ, "`=` in the for step")) return NULL;
                value = parse_expr(p);
                if (value == NULL) return NULL;
            }
            step = new_expr(p, TESS_EXPR_ASSIGN, target->start, value->end);
            if (step == NULL) return NULL;
            step->as.assign.target = target;
            step->as.assign.value = value;
        }
        if (!expect(p, TESS_TOK_RPAREN, "`)` after the for clauses"))
            return NULL;
        tess_vec reduction_vars = {0}, reduction_ops = {0};
        if (!parse_reduction_clause(p, &reduction_vars, &reduction_ops))
            return NULL;
        tess_stmt *body = parse_statement(p);
        if (body == NULL) return NULL;

        tess_stmt *stmt = new_stmt(p, TESS_STMT_FOR, start, body->end);
        if (stmt == NULL) return NULL;
        stmt->as.for_stmt.init = init;
        stmt->as.for_stmt.condition = condition;
        stmt->as.for_stmt.step = step;
        stmt->as.for_stmt.body = body;
        stmt->as.for_stmt.parallel = parallel;
        stmt->as.for_stmt.reduction_vars = reduction_vars.items;
        stmt->as.for_stmt.reduction_ops = reduction_ops.items;
        stmt->as.for_stmt.reduction_count = reduction_vars.count;
        return stmt;
    }
    if (p->cur.kind == TESS_TOK_KW_RETURN) {
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        tess_expr *value = NULL;
        if (p->cur.kind != TESS_TOK_SEMI) {
            value = parse_expr(p);
            if (value == NULL) {
                return NULL;
            }
        }
        uint32_t end = value != NULL ? value->end : (uint32_t)p->cur.start;
        if (!expect(p, TESS_TOK_SEMI, "`;` after `return`")) {
            return NULL;
        }
        tess_stmt *stmt = new_stmt(p, TESS_STMT_RETURN, start, end);
        if (stmt == NULL) {
            return NULL;
        }
        stmt->as.ret = value;
        return stmt;
    }
    if (p->cur.kind == TESS_TOK_KW_BREAK ||
        p->cur.kind == TESS_TOK_KW_CONTINUE) {
        bool is_break = p->cur.kind == TESS_TOK_KW_BREAK;
        uint32_t start = (uint32_t)p->cur.start;
        advance(p);
        uint32_t end = (uint32_t)p->cur.end;
        if (!expect(p, TESS_TOK_SEMI, "`;` after the loop control statement"))
            return NULL;
        tess_stmt *stmt = new_stmt(p, is_break ? TESS_STMT_BREAK
                                              : TESS_STMT_CONTINUE,
                                  start, end);
        return stmt;
    }

    bool explicit_let = p->cur.kind == TESS_TOK_KW_LET;
    bool is_const = p->cur.kind == TESS_TOK_KW_CONST;
    bool declaration = explicit_let || is_const;
    if (declaration) advance(p);
    tess_expr *first = parse_expr(p);
    if (first == NULL) {
        return NULL;
    }
    if (declaration && first->kind != TESS_EXPR_IDENT) {
        fail_at(p, "`let` must introduce a variable name", first->start,
                first->end);
        return NULL;
    }
    char *declared_type = NULL;
    if ((declaration || first->kind == TESS_EXPR_IDENT) &&
        p->cur.kind == TESS_TOK_COLON) {
        advance(p);
        declared_type = parse_type_name(p, "expected a type after `:`");
        if (declared_type == NULL) return NULL;
        /* `name: type` declares without `let` in the minimal style. */
        declaration = true;
    }
    /* `let x: T;` declares without a value; C zero-initializes it. */
    if (declaration && !is_const && p->cur.kind == TESS_TOK_SEMI) {
        if (declared_type == NULL) {
            fail_at(p, "`let` without a value needs a type, e.g. `let x: int;`",
                    first->start, first->end);
            return NULL;
        }
        advance(p);
        tess_stmt *stmt = new_stmt(p, TESS_STMT_ASSIGN, first->start,
                                   (uint32_t)p->cur.end);
        if (stmt == NULL) return NULL;
        stmt->as.assign.target = first;
        stmt->as.assign.value = NULL;
        stmt->as.assign.declaration = true;
        stmt->as.assign.declared_type = declared_type;
        return stmt;    }
    if (p->cur.kind == TESS_TOK_EQ) {
        if (first->kind != TESS_EXPR_IDENT && first->kind != TESS_EXPR_MEMBER && first->kind != TESS_EXPR_INDEX && !(first->kind == TESS_EXPR_UNARY && first->as.unary.op == TESS_UN_DEREFERENCE)) {
            fail_at(p, "invalid assignment target", first->start, first->end);
            return NULL;
        }
        advance(p);
        tess_expr *value = parse_expr(p);
        if (value == NULL) {
            return NULL;
        }
        if (!expect(p, TESS_TOK_SEMI, "`;` after an assignment")) {
            return NULL;
        }
        tess_stmt *stmt = new_stmt(p, TESS_STMT_ASSIGN, first->start, value->end);
        if (stmt == NULL) {
            return NULL;
        }
        stmt->as.assign.target = first;
        stmt->as.assign.value = value;
        stmt->as.assign.declaration = declaration;
        stmt->as.assign.declared_type = declared_type;
        stmt->as.assign.is_const = is_const;
        stmt->as.assign.explicit_let = explicit_let;
        return stmt;
    }
    tess_binary_op compound_op;
    if (!declaration && compound_op_from_token(p->cur.kind, &compound_op)) {
        if (first->kind != TESS_EXPR_IDENT && first->kind != TESS_EXPR_MEMBER &&
            first->kind != TESS_EXPR_INDEX &&
            !(first->kind == TESS_EXPR_UNARY &&
              first->as.unary.op == TESS_UN_DEREFERENCE)) {
            fail_at(p, "invalid assignment target", first->start, first->end);
            return NULL;
        }
        advance(p);
        tess_expr *value = parse_expr(p);
        if (value == NULL) return NULL;
        if (!expect(p, TESS_TOK_SEMI, "`;` after an assignment")) return NULL;
        tess_stmt *stmt = new_stmt(p, TESS_STMT_ASSIGN, first->start,
                                   value->end);
        if (stmt == NULL) return NULL;
        stmt->as.assign.target = first;
        stmt->as.assign.value = value;
        stmt->as.assign.declaration = false;
        stmt->as.assign.declared_type = NULL;
        stmt->as.assign.compound = true;
        stmt->as.assign.compound_op = compound_op;
        return stmt;
    }
    if (declaration) {
        fail_at(p, "expected `=` after the variable name", p->cur.start,
                p->cur.end);
        return NULL;
    }
    if (!expect(p, TESS_TOK_SEMI, "`;` after an expression")) {
        return NULL;
    }
    tess_stmt *stmt = new_stmt(p, TESS_STMT_EXPR, first->start, first->end);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.expr = first;
    return stmt;
}

static bool parse_field(tess_parser *p, tess_vec *fields) {
    tess_token name_tok = p->cur;
    advance(p);
    if (!expect(p, TESS_TOK_COLON, "`:` after a field name")) {
        return false;
    }
    char *type_name = parse_type_name(p, "expected a type name");
    if (type_name == NULL) return false;
    tess_field field = {0};
    field.name = copy_ident(p, name_tok);
    if (field.name == NULL) {
        return false;
    }
    field.type = type_name;
    field.start = (uint32_t)name_tok.start;
    field.end = (uint32_t)p->cur.start;
    if (!expect(p, TESS_TOK_SEMI, "`;` after a field declaration")) {
        return false;
    }
    return vec_push(p, fields, sizeof field, &field);
}

static bool parse_method(tess_parser *p, tess_vec *methods) {
    bool explicit_fn = p->cur.kind == TESS_TOK_KW_FN;
    if (explicit_fn) advance(p);
    if (p->cur.kind != TESS_TOK_IDENT) {
        fail_at(p, "expected a method name", p->cur.start, p->cur.end);
        return false;
    }
    tess_token name_tok = p->cur;
    advance(p);
    tess_vec params = {0};
    if (explicit_fn && p->cur.kind != TESS_TOK_LPAREN) {
        fail_at(p, "a `fn` method must declare its parameter list",
                p->cur.start, p->cur.end);
        return false;
    }
    if (p->cur.kind == TESS_TOK_LPAREN) {
        advance(p);
        if (p->cur.kind != TESS_TOK_RPAREN) {
            for (;;) {
                if (p->cur.kind != TESS_TOK_IDENT) {
                    fail_at(p, "expected a parameter name", p->cur.start,
                            p->cur.end);
                    return false;
                }
                tess_token param_name = p->cur;
                advance(p);
                if (!expect(p, TESS_TOK_COLON,
                            "`:` after a parameter name")) {
                    return false;
                }
                char *param_type = parse_type_name(p, "expected a type name");
                if (param_type == NULL) return false;
                tess_param param = {0};
                param.name = copy_ident(p, param_name);
                if (param.name == NULL) {
                    return false;
                }
                param.type = param_type;
                if (!vec_push(p, &params, sizeof param, &param)) {
                    return false;
                }
                if (p->cur.kind == TESS_TOK_COMMA) {
                    advance(p);
                    continue;
                }
                break;
            }
        }
        if (!expect(p, TESS_TOK_RPAREN, "`)` after the parameters")) {
            return false;
        }
    }
    char *ret_type = NULL;
    if (p->cur.kind == TESS_TOK_COLON || p->cur.kind == TESS_TOK_ARROW) {
        advance(p);
        ret_type = parse_type_name(p, "expected a return type after `:` or `->`");
        if (ret_type == NULL) return false;
    }

    tess_stmt *body = parse_block_body(p);
    if (body == NULL) {
        return false;
    }
    tess_method method = {0};
    method.name = copy_ident(p, name_tok);
    if (method.name == NULL) {
        return false;
    }
    method.ret_type = ret_type;
    method.params = params.items;
    method.param_count = params.count;
    method.body = body;
    method.explicit_fn = explicit_fn;
    method.start = (uint32_t)name_tok.start;
    method.end = body->end;
    return vec_push(p, methods, sizeof method, &method);
}

static tess_stmt *parse_class(tess_parser *p) {
    bool explicit_class = p->cur.kind == TESS_TOK_KW_CLASS;
    if (explicit_class) advance(p);
    if (p->cur.kind != TESS_TOK_IDENT) {
        fail_at(p, "expected a class name", p->cur.start, p->cur.end);
        return NULL;
    }
    tess_token name_tok = p->cur;
    advance(p);
    
    /* At file scope, IDENT followed by `{` is the class declaration form;
     * ordinary blocks begin with `{` directly. */
    if (!expect(p, TESS_TOK_LBRACE, "`{` after a class name")) {
        return NULL;
    }
    
    uint32_t start = (uint32_t)p->cur.start;
    tess_vec fields = {0};
    tess_vec methods = {0};
    
    // Parse class fields and methods
    while (!p->failed && p->cur.kind != TESS_TOK_RBRACE &&
           p->cur.kind != TESS_TOK_EOF) {
        if (p->cur.kind == TESS_TOK_SEMI) {
            advance(p);
            continue;
        }
        if (p->cur.kind == TESS_TOK_KW_FN) {
            if (!parse_method(p, &methods)) return NULL;
            continue;
        } else if (p->cur.kind != TESS_TOK_IDENT) {
            fail_at(p, "expected a field or method declaration", p->cur.start,
                    p->cur.end);
            return NULL;
        }
        
        // Check next token
        if (p->next.kind == TESS_TOK_COLON &&
            (peek_kind_ahead(p, 2) == TESS_TOK_LBRACE ||
             (peek_kind_ahead(p, 2) == TESS_TOK_KW_VOLATILE &&
              peek_kind_ahead(p, 3) == TESS_TOK_LBRACE))) {
            // `name: Type { ... }` is a method with a return type; a field
            // would be terminated by `;` right after the type.
            if (!parse_method(p, &methods)) {
                return NULL;
            }
        } else if (p->next.kind == TESS_TOK_COLON) {
            // This is a field
            if (!parse_field(p, &fields)) {
                return NULL;
            }
        } else if (p->next.kind == TESS_TOK_LPAREN ||
                   p->next.kind == TESS_TOK_LBRACE) {
            // This is a method
            if (!parse_method(p, &methods)) {
                return NULL;
            }
        } else {
            fail_at(p, "expected `:` or a method body after the member name",
                    p->cur.start, p->next.end);
            return NULL;
        }
    }
    
    uint32_t end = (uint32_t)p->cur.end;
    if (!expect(p, TESS_TOK_RBRACE, "`}` to close the class")) {
        return NULL;
    }
    
    // Allocate the class structure
    tess_class *cls = tess_arena_alloc(&p->program->arena, sizeof *cls);
    if (cls == NULL) {
        return NULL;
    }
    
    cls->name = copy_ident(p, name_tok);
    if (cls->name == NULL) {
        return NULL;
    }
    
    cls->fields = fields.items;
    cls->field_count = fields.count;
    cls->methods = methods.items;
    cls->method_count = methods.count;
    cls->explicit_class = explicit_class;
    cls->start = (uint32_t)name_tok.start;
    cls->end = end;
    
    tess_stmt *stmt = new_stmt(p, TESS_STMT_CLASS, start, end);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.class_decl = cls;
    return stmt;
}

static tess_stmt *parse_record(tess_parser *p) {
    bool is_union = p->cur.kind == TESS_TOK_KW_UNION;
    uint32_t start = (uint32_t)p->cur.start;
    advance(p);
    if (p->cur.kind != TESS_TOK_IDENT) {
        fail_at(p, "expected a record name", p->cur.start, p->cur.end);
        return NULL;
    }
    char *name = copy_ident(p, p->cur);
    advance(p);
    if (!expect(p, TESS_TOK_LBRACE, "`{` after record name")) return NULL;
    tess_vec fields = {0};
    while (!p->failed && p->cur.kind != TESS_TOK_RBRACE && p->cur.kind != TESS_TOK_EOF) {
        if (p->cur.kind == TESS_TOK_SEMI) { advance(p); continue; }
        if (p->cur.kind != TESS_TOK_IDENT || !parse_field(p, &fields)) return NULL;
    }
    uint32_t end = (uint32_t)p->cur.end;
    if (!expect(p, TESS_TOK_RBRACE, "`}` after record fields")) return NULL;
    tess_record *record = tess_arena_alloc(&p->program->arena, sizeof *record);
    if (!record) { fail_oom(p); return NULL; }
    record->name = name; record->fields = fields.items;
    record->field_count = fields.count; record->is_union = is_union;
    tess_stmt *stmt = new_stmt(p, TESS_STMT_RECORD, start, end);
    if (stmt) stmt->as.record_decl = record;
    return stmt;
}

static bool ident_is_word(tess_parser *p, const char *word) {
    size_t n = strlen(word);
    return p->cur.kind == TESS_TOK_IDENT &&
           (size_t)(p->cur.end - p->cur.start) == n &&
           memcmp(p->src + p->cur.start, word, n) == 0;
}

static tess_stmt *parse_import(tess_parser *p) {
    uint32_t start = (uint32_t)p->cur.start;
    uint32_t end = (uint32_t)p->cur.end;
    advance(p); /* `import` */

    tess_stmt *stmt = new_stmt(p, TESS_STMT_IMPORT, start, end);
    if (stmt == NULL) return NULL;
    stmt->as.import.module = NULL;
    stmt->as.import.path = NULL;
    stmt->as.import.alias = NULL;

    if (p->cur.kind == TESS_TOK_IDENT) {
        char *name = copy_ident(p, p->cur);
        if (name == NULL) return NULL;
        stmt->as.import.module = name;
        stmt->as.import.alias = name;
        advance(p);
        /* Native C modules may attach one system header. `import c
         * "stdio.h" as io` gives calls through `io` a C namespace while the
         * header supplies the declarations to the generated translation unit. */
        if (strcmp(name, "c") == 0 && p->cur.kind == TESS_TOK_STRING) {
            size_t header_len = 0;
            stmt->as.import.path = unescape_string(p, p->cur, &header_len);
            if (stmt->as.import.path == NULL) return NULL;
            if (strlen(stmt->as.import.path) != header_len) {
                fail_at(p, "C header name cannot contain a NUL byte",
                        p->cur.start, p->cur.end);
                return NULL;
            }
            advance(p);
        }
    } else if (p->cur.kind == TESS_TOK_STRING) {
        size_t len = 0;
        char *path = unescape_string(p, p->cur, &len);
        if (path == NULL) return NULL;
        if (strlen(path) != len) {
            fail_at(p, "import path cannot contain a NUL byte",
                    p->cur.start, p->cur.end);
            return NULL;
        }
        size_t n = len;
        while (n > 0 && (path[n - 1] == '.' || path[n - 1] == '/')) {
            n--;
        }
        size_t slash = 0;
        for (size_t i = 0; i < n; i++) {
            if (path[i] == '/') slash = i;
        }
        size_t base = slash < n ? slash + 1 : 0;
        size_t blen = n - base;
        bool c_header = blen > 2 && path[blen + base - 2] == '.' &&
                        path[blen + base - 1] == 'h';
        if (c_header) {
            stmt->as.import.module = tess_arena_strndup(
                &p->program->arena, "c", 1);
            if (stmt->as.import.module == NULL) return fail_oom(p), NULL;
            blen -= 2;
        }
        char *alias = tess_arena_alloc(&p->program->arena, blen + 1);
        if (alias == NULL) return NULL;
        memcpy(alias, path + base, blen);
        alias[blen] = '\0';
        stmt->as.import.path = path;
        stmt->as.import.alias = alias;
        advance(p);
    } else {
        fail_at(p, "expected module name or string path after `import`",
                p->cur.start, p->cur.end);
        return NULL;
    }

    if (ident_is_word(p, "as")) {
        advance(p);
        if (p->cur.kind != TESS_TOK_IDENT) {
            fail_at(p, "expected an alias after `as`", p->cur.start, p->cur.end);
            return NULL;
        }
        char *alias = copy_ident(p, p->cur);
        if (alias == NULL) return NULL;
        stmt->as.import.alias = alias;
        advance(p);
    }

    if (p->cur.kind == TESS_TOK_SEMI) advance(p);
    else if (p->cur.kind != TESS_TOK_EOF &&
             p->cur.kind != TESS_TOK_RBRACE) {
        fail_at(p, "expected `;` after import", p->cur.start, p->cur.end);
        return NULL;
    }

    return stmt;
}

static tess_stmt *parse_fn(tess_parser *p, bool external) {
    uint32_t start = (uint32_t)p->cur.start;
    uint32_t end;
    bool explicit_fn = false;
    if (external) {
        advance(p); /* `extern` */
        if (p->cur.kind != TESS_TOK_KW_FN) {
            fail_at(p, "expected `fn` after `extern`", p->cur.start,
                    p->cur.end);
            return NULL;
        }
    }
    if (p->cur.kind == TESS_TOK_KW_FN) {
        explicit_fn = true;
        advance(p); /* `fn` */
    }

    /* Function position in the source is its keyword, with the full span
     * recorded after the body is parsed below. */

    if (p->cur.kind != TESS_TOK_IDENT) {
        fail_at(p, "expected a function name after `fn`", p->cur.start, p->cur.end);
        return NULL;
    }
    tess_token name_tok = p->cur;
    char *name = copy_ident(p, name_tok);
    if (name == NULL) return NULL;
    advance(p);

    if (!expect(p, TESS_TOK_LPAREN, "`(` after the function name")) return NULL;

    tess_vec params = {0};
    bool variadic = false;
    if (p->cur.kind != TESS_TOK_RPAREN) {
        for (;;) {
            if (p->cur.kind == TESS_TOK_ELLIPSIS) {
                if (!external || params.count == 0) {
                    fail_at(p, "variadic parameters require an extern function and at least one fixed parameter",
                            p->cur.start, p->cur.end);
                    return NULL;
                }
                variadic = true;
                advance(p);
                if (p->cur.kind != TESS_TOK_RPAREN) {
                    fail_at(p, "`...` must be the final parameter",
                            p->cur.start, p->cur.end);
                    return NULL;
                }
                break;
            }
            if (p->cur.kind != TESS_TOK_IDENT) {
                fail_at(p, "expected a parameter name", p->cur.start, p->cur.end);
                return NULL;
            }
            tess_token param_name = p->cur;
            advance(p);
            if (!expect(p, TESS_TOK_COLON, "`:` after a parameter name")) return NULL;
            char *param_type = parse_type_name(p, "expected a parameter type");
            if (param_type == NULL) return NULL;
            tess_param param = {0};
            param.name = copy_ident(p, param_name);
            if (param.name == NULL) return NULL;
            param.type = param_type;
            if (!vec_push(p, &params, sizeof param, &param)) return NULL;
            if (p->cur.kind == TESS_TOK_COMMA) {
                advance(p);
                if (p->cur.kind == TESS_TOK_RPAREN) {
                    fail_at(p, "expected a parameter after `,`",
                            p->cur.start, p->cur.end);
                    return NULL;
                }
                continue;
            }
            break;
        }
    }
    if (!expect(p, TESS_TOK_RPAREN, "`)` after the parameters")) return NULL;

    char *ret_type = NULL;
    if (p->cur.kind == TESS_TOK_COLON || p->cur.kind == TESS_TOK_ARROW) {
        advance(p);
        ret_type = parse_type_name(p, "expected a return type after `:` or `->`");
        if (ret_type == NULL) return NULL;
        /* C's explicit `void` return is the language's no-value return. */
        if (external && strcmp(ret_type, "void") == 0) ret_type = NULL;
    }

    tess_stmt *body = NULL;
    if (external) {
        end = (uint32_t)p->cur.end;
        if (!expect(p, TESS_TOK_SEMI, "`;` after an extern declaration"))
            return NULL;
    } else {
        body = parse_block_body(p);
        if (body == NULL) return NULL;
        end = body->end;
    }

    tess_stmt *stmt = new_stmt(p, TESS_STMT_FN, start, end);
    if (stmt == NULL) return NULL;
    stmt->as.fn.params = params.items;
    stmt->as.fn.param_count = params.count;
    stmt->as.fn.name = name;
    stmt->as.fn.ret_type = ret_type;
    stmt->as.fn.fn_body = body;
    stmt->as.fn.external = external;
    stmt->as.fn.variadic = variadic;
    stmt->as.fn.explicit_fn = explicit_fn;
    return stmt;
}

static void report_error(const char *src, size_t srclen, const char *path,
                         uint32_t start, uint32_t end, const char *message,
                         const char *help) {
    char code_buf[640];
    char code_storage[8];
    const char *code = core_diagnostic_code(message);
    const char *explain_code = code;
    if (explain_code == NULL && message[0] == 'E' && message[1] >= '0' &&
        message[1] <= '9' && message[2] >= '0' && message[2] <= '9' &&
        message[3] >= '0' && message[3] <= '9' && message[4] >= '0' &&
        message[4] <= '9' && message[5] == ':') {
        memcpy(code_storage, message, 5);
        code_storage[5] = '\0';
        explain_code = code_storage;
    }
    if (code != NULL) {
        snprintf(code_buf, sizeof code_buf, "%s: %s", code, message);
        message = code_buf;
    }
    const char *name = path != NULL ? path : "<input>";
    core_located *at = core_locate(src, srclen, (core_span){start, end}, message);
    if (at == NULL) {
        fprintf(stderr, "%s: error: %s\n", name, message);
        return;
    }
    if (help != NULL) {
        size_t n = strlen(help);
        at->help = core_alloc(n + 1);
        if (at->help != NULL) memcpy(at->help, help, n + 1);
    }
    if (core_diagnostics_json_mode()) {
        core_diagnostics_write_json(stderr, name, message, at);
        core_located_free(at);
        return;
    }
    char *block = core_format_block(name, message, at);
    if (block == NULL) {
        fprintf(stderr, "%s: error: %s\n", name, message);
        core_located_free(at);
        return;
    }
    fputs(block, stderr);
    size_t n = strlen(block);
    if (n == 0 || block[n - 1] != '\n') {
        fputc('\n', stderr);
    }
    core_free(block);
    core_diagnostics_extra(stderr, explain_code);
    core_located_free(at);
}

tess_program *tess_parse(const char *src, size_t len, const char *path) {
    return tess_parse_fix(src, len, path, NULL);
}

tess_program *tess_parse_fix(const char *src, size_t len, const char *path,
                             tess_fix *fix) {
    if (fix != NULL) fix->valid = false;
    if (src == NULL && len != 0) {
        return NULL;
    }
    tess_program *program = core_alloc(sizeof *program);
    if (program == NULL) {
        return NULL;
    }
    memset(program, 0, sizeof *program);
    /* The file extension selects the dialect profile: `.tf` is the future
     * (minimalist) profile. It only changes diagnostics, never semantics. */
    if (path != NULL) {
        size_t plen = strlen(path);
        if (plen >= 3 && path[plen - 3] == '.' &&
            (path[plen - 2] == 't' || path[plen - 2] == 'T') &&
            (path[plen - 1] == 'f' || path[plen - 1] == 'F'))
            program->future_dialect = true;
    }

    if (len > UINT32_MAX || len == SIZE_MAX) {
        core_free(program);
        return NULL;
    }
    char *source = core_alloc(len + 1);
    if (source == NULL) {
        core_free(program);
        return NULL;
    }
    if (len != 0) {
        memcpy(source, src, len);
    }
    source[len] = '\0';

    tess_parser p = {0};
    p.src = source;
    p.len = len;
    p.path = path;
    p.program = program;
    p.cur.kind = TESS_TOK_EOF;
    p.next.kind = TESS_TOK_EOF;
    tess_lexer_init(&p.lx, source, len);
    p.lx.future_dialect = program->future_dialect;
    lex_into(&p, &p.cur);
    if (!p.failed) {
        lex_into(&p, &p.next);
    }

    tess_vec items = {0};
    /* Top-level dispatch is explicit because class declarations, imports and
     * functions have dedicated syntax that is not a regular statement. */
    while (p.cur.kind != TESS_TOK_EOF) {
        /* `unsafe;` as the first statement marks the whole file as an
         * unchecked boundary: in --safe builds, native calls, raw pointers
         * and asm no longer need a per-call `unsafe { }` block. */
        if (p.cur.kind == TESS_TOK_KW_UNSAFE && p.next.kind == TESS_TOK_SEMI) {
            if (items.count != 0 || program->unsafe_all) {
                fail_at(&p, "`unsafe;` must appear once, before any declaration",
                        p.cur.start, p.cur.end);
                parser_recover(&p, false);
                continue;
            }
            advance(&p);
            advance(&p);
            program->unsafe_all = true;
            continue;
        }
        tess_stmt *stmt = NULL;
        if (p.cur.kind == TESS_TOK_KW_IMPORT) {
            stmt = parse_import(&p);
        } else if (p.cur.kind == TESS_TOK_IDENT &&
                   token_is_word(&p, p.cur, "async") &&
                   p.next.kind == TESS_TOK_KW_FN) {
            advance(&p);
            stmt = parse_fn(&p, false);
            if (stmt != NULL) stmt->as.fn.is_async = true;
        } else if (p.cur.kind == TESS_TOK_KW_FN) {
            stmt = parse_fn(&p, false);
        } else if (p.cur.kind == TESS_TOK_KW_EXTERN) {
            stmt = parse_fn(&p, true);
        } else if (p.cur.kind == TESS_TOK_KW_CLASS) {
            stmt = parse_class(&p);
        } else if (p.cur.kind == TESS_TOK_KW_STRUCT || p.cur.kind == TESS_TOK_KW_UNION || p.cur.kind == TESS_TOK_KW_RECORD) {
            stmt = parse_record(&p);
        } else if (p.cur.kind == TESS_TOK_IDENT &&
                   p.next.kind == TESS_TOK_LPAREN &&
                   looks_like_fn_decl(&p)) {
            stmt = parse_fn(&p, false);
        } else {
            bool is_class = p.cur.kind == TESS_TOK_IDENT &&
                            p.next.kind == TESS_TOK_LBRACE;
            stmt = is_class ? parse_class(&p) : parse_statement(&p);
        }
        if (stmt == NULL) {
            if (!p.failed) break;
            parser_recover(&p, false);
            continue;
        }
        if (stmt->kind != TESS_STMT_EMPTY) {
            if (!vec_push(&p, &items, sizeof stmt, &stmt)) {
                break;
            }
        }
    }

    if (p.errors != NULL || p.failed) {
        for (tess_parse_error *err = p.errors; err != NULL; err = err->next) {
            char help[64];
            const char *help_text = NULL;
            if (err->has_fix) {
                snprintf(help, sizeof help, "insert `%s` here", err->fix_text);
                help_text = help;
                if (fix != NULL && !fix->valid) {
                    fix->valid = true;
                    fix->start = err->fix_start;
                    fix->end = err->fix_end;
                    snprintf(fix->replacement, sizeof fix->replacement, "%s",
                             err->fix_text);
                }
            }
            report_error(source, len, path, err->start, err->end,
                         err->message, help_text);
        }
        tess_program_free(program);
        core_free(source);
        return NULL;
    }

    program->items = items.items;
    program->count = items.count;
    core_free(source);
    return program;
}
