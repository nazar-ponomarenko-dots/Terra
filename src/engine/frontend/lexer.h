#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    TESS_TOK_EOF,
    TESS_TOK_IDENT,
    TESS_TOK_INT,
    TESS_TOK_FLOAT,
    TESS_TOK_STRING,
    TESS_TOK_RAW_STRING,
    TESS_TOK_AT,
    TESS_TOK_DOT,
    TESS_TOK_DOTDOT,
    TESS_TOK_DOTDOTEQ,
    TESS_TOK_COLON,
    TESS_TOK_SEMI,
    TESS_TOK_COMMA,
    TESS_TOK_LPAREN,
    TESS_TOK_RPAREN,
    TESS_TOK_LBRACE,
    TESS_TOK_RBRACE,
    TESS_TOK_LBRACKET,
    TESS_TOK_RBRACKET,
    TESS_TOK_QUESTION,
    TESS_TOK_BANG,
    TESS_TOK_EQ,
    TESS_TOK_EQEQ,
    TESS_TOK_NEQ,
    TESS_TOK_PLUS,
    TESS_TOK_MINUS,
    TESS_TOK_STAR,
    TESS_TOK_SLASH,
    TESS_TOK_PERCENT,
    TESS_TOK_LT,
    TESS_TOK_LE,
    TESS_TOK_GT,
    TESS_TOK_GE,
    TESS_TOK_ANDAND,
    TESS_TOK_OROR,
    TESS_TOK_AMP,
    TESS_TOK_PIPE,
    TESS_TOK_CARET,
    TESS_TOK_TILDE,
    TESS_TOK_SHL,
    TESS_TOK_SHR,
    TESS_TOK_PLUS_EQ,
    TESS_TOK_MINUS_EQ,
    TESS_TOK_STAR_EQ,
    TESS_TOK_SLASH_EQ,
    TESS_TOK_PERCENT_EQ,
    TESS_TOK_KW_IF,
    TESS_TOK_KW_ELSE,
    TESS_TOK_KW_WHILE,
    TESS_TOK_KW_RETURN,
    TESS_TOK_KW_TRUE,
    TESS_TOK_KW_FALSE,
    TESS_TOK_KW_NULL,
    TESS_TOK_KW_IMPORT,
    TESS_TOK_KW_FN,
    TESS_TOK_KW_LET,
    TESS_TOK_KW_CONST,
    TESS_TOK_KW_FOR,
    TESS_TOK_KW_LINK,
    TESS_TOK_KW_BREAK,
    TESS_TOK_KW_CONTINUE,
    TESS_TOK_KW_EXTERN,
    TESS_TOK_KW_ASM,
    TESS_TOK_KW_VOLATILE,
    TESS_TOK_KW_STRUCT,
    TESS_TOK_KW_UNION,
    TESS_TOK_KW_RECORD,
    TESS_TOK_KW_CLASS,
    TESS_TOK_KW_UNSAFE,
    TESS_TOK_KW_MATCH,
    TESS_TOK_ARROW,
    TESS_TOK_FATARROW,
    TESS_TOK_ELLIPSIS
} tess_token_kind;

typedef struct {
    tess_token_kind kind;
    size_t start;
    size_t end;
} tess_token;

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
    const char *error;
    size_t error_start;
    size_t error_end;
    /* Automatic statement termination for the future dialect (.tf): a
     * newline after a token that can end a statement becomes a SEMI token. */
    bool future_dialect;
    bool have_prev;
    tess_token_kind prev_kind;
    int bracket_depth; /* inside (...) or [...]: newlines do not terminate */
    bool saw_newline;
} tess_lexer;

void tess_lexer_init(tess_lexer *lx, const char *src, size_t len);
bool tess_lexer_next(tess_lexer *lx, tess_token *out);
const char *tess_token_kind_name(tess_token_kind kind);
