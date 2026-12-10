#include "core_diagnostics.h"

#include "core_alloc.h"

#include <stdio.h>
#include <string.h>

static bool json_mode;

void core_diagnostics_set_json(bool enabled) { json_mode = enabled; }
bool core_diagnostics_json_mode(void) { return json_mode; }

/* ------------------------------------------------------------------------- */
/* Long-form explanations                                                     */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char *code;
    const char *text;
} diagnostic_doc;

static const diagnostic_doc diagnostic_docs[] = {
    {"E0001", "E0001: lexical error\n\n"
              "The source text could not be split into tokens: an "
              "unterminated string or comment, an unknown escape, or a "
              "malformed numeric literal. The lexer is the first stage of the "
              "compiler and knows nothing about meaning, so it can only point "
              "at the text itself. Fix the text at the caret."},
    {"E0002", "E0002: syntax error\n\n"
              "The parser reads tokens left to right and expects a particular "
              "shape at each point (a name after `fn`, a `;` after a "
              "statement, a `)` after a condition). The token at the caret "
              "does not fit that shape. Check the construct around the caret: "
              "a name, type, operator or closing delimiter is usually "
              "missing."},
    {"E0003", "E0003: resource limit\n\n"
              "The input is too large or too deeply nested, or memory ran "
              "out. These limits exist so a pathological input cannot crash "
              "the compiler. Split the program or reduce the nesting."},
    {"E1100", "E1100: type error\n\n"
              "Every value has a type, and each operation accepts only some "
              "of them. Terra checks types before generating C so the C "
              "compiler never has to guess. Convert explicitly with "
              "`int(...)`, `float(...)` or `str(...)`, or use a boolean "
              "comparison such as `x != 0`."},
    {"E1200", "E1200: unchecked operation\n\n"
              "Raw pointers, native C calls and asm bypass the checks that "
              "make `--safe` meaningful: the compiler cannot prove their "
              "arguments. The `unsafe` marker makes that responsibility "
              "visible instead of hiding it. Put them inside "
              "`unsafe { ... }`, or write `unsafe;` as the first statement of "
              "the file."},
    {"E1300", "E1300: declaration error\n\n"
              "A name is declared twice, a constant is reassigned, or a "
              "declaration is not allowed here. Names must be unique in their "
              "scope so a reference is never ambiguous. Rename, remove, or "
              "move the declaration."},
    {"E1400", "E1400: call error\n\n"
              "A call has the wrong number of arguments or calls something "
              "that is not callable. The compiler checks calls against the "
              "declaration, so check the callee's parameter list."},
    {"E1500", "E1500: sequence error\n\n"
              "An array, slice or string operation is invalid: the indexed "
              "value is not a sequence, the index is not an integer, or the "
              "bounds are wrong. Sequences carry a length, and an index must "
              "fall inside it."},
    {"E1600", "E1600: module or import error\n\n"
              "A module alias is unknown, a file import is unsupported, or a "
              "C header could not be used. Import a native module or a "
              "system C header before referring to its members."},
    {"E1700", "E1700: control-flow error\n\n"
              "`break`, `continue` or `return` appears outside the construct "
              "that allows it. Each one transfers control to an enclosing "
              "loop or function, so it needs one."},
    {"E1001", "E1001: undefined name\n\n"
              "A name is used before it is declared. The compiler resolves "
              "names from the innermost scope outwards; if nothing matches, "
              "the name does not exist yet. Check the spelling, declare it "
              "first (`name = value;` or `let name = value;`), or import the "
              "module that provides it. `terra --fix <file>` applies the "
              "suggested replacement when the name is a misspelling."},
    {"E1002", "E1002: undefined function\n\n"
              "The called function is not declared. Functions must be defined "
              "with `fn` or imported from a C header before they are called. "
              "Check the spelling; `terra --fix <file>` applies the suggested "
              "name."},
    {"E1003", "E1003: unknown class member\n\n"
              "The field or method does not exist on this class. A class is a"
              " fixed set of fields and methods, so the member must be "
              "declared in the class body. Check the class declaration or the "
              "spelling of the member."},
    {"E1004", "E1004: unknown string method\n\n"
              "String methods are built into the language rather than looked "
              "up at runtime. See the list in the README or "
              "`examples/stdlib/string_methods.t` for the supported names."},
    {"E1005", "E1005: unknown type\n\n"
              "The type name is not a primitive, a declared class, or a "
              "record. Types must be declared before they are used, so "
              "declare the type first or fix the spelling."},
    {"E1006", "E1006: unknown C module member\n\n"
              "The C module does not expose this function. Either the header "
              "was not imported, the header does not declare it, or it is "
              "macro-generated (declare it with `extern fn`)."},
    {"E2001", "E2001: index is always out of bounds\n\n"
              "`--verify` tracks the possible value ranges of every integer "
              "and proved that every possible index is outside the sequence. "
              "This is reported by `--verify` and is always a bug."},
    {"E2002", "E2002: division by zero\n\n"
              "The divisor is provably zero on every path. Integer division "
              "by zero is undefined in C, so the compiler rejects it instead "
              "of generating code that could crash."},
    {"E2003", "E2003: shift count out of range\n\n"
              "Shifting by a negative amount or by the width of the type or "
              "more is undefined behaviour in C."},
    {"E2004", "E2004: integer overflow is guaranteed\n\n"
              "`--verify` tracked the operands' value ranges and proved that "
              "every possible result is outside the signed 64-bit range. "
              "Signed overflow is undefined behaviour in C, so the compiler "
              "rejects the operation instead of generating code that could "
              "wrap or be optimized incorrectly."},
    {"W0001", "W0001: unused variable\n\n"
              "A local variable is declared and never read. Remove it, use "
              "it, or prefix its name with `_` to say it is intentional."},
    {"W0002", "W0002: unreachable statement\n\n"
              "A statement follows one that always transfers control "
              "(`return`, `break`, `continue`), so it can never run."},
    {"W0003", "W0003: redundant `let` in the future dialect\n\n"
              "In `.tf` files the minimal form is native: `name = value;` or "
              "`name: type = value;`. `let` is still accepted, just discouraged."},
    {"W0004", "W0004: optional `fn` in the future dialect\n\n"
              "In `.tf` files a function can be declared as "
              "`name(...) { ... }`; the `fn` keyword is accepted but redundant."},
    {"W0005", "W0005: optional `class` in the future dialect\n\n"
              "In `.tf` files a type can be declared as `Name { ... }`; the "
              "`class` keyword is accepted but redundant."},
};

const char *core_diagnostic_explanation(const char *code) {
    if (code == NULL) return NULL;
    for (size_t i = 0; i < sizeof diagnostic_docs / sizeof diagnostic_docs[0];
         i++)
        if (strcmp(diagnostic_docs[i].code, code) == 0)
            return diagnostic_docs[i].text;
    return NULL;
}

static bool explain_mode;

void core_diagnostics_set_explain(bool enabled) { explain_mode = enabled; }
bool core_diagnostics_explain_mode(void) { return explain_mode; }

void core_diagnostics_extra(FILE *out, const char *code) {
    if (out == NULL || code == NULL || json_mode) return;
    const char *text = core_diagnostic_explanation(code);
    if (text == NULL) return;
    if (explain_mode) {
        fprintf(out, "\n--- why this is an error (%s) ---\n%s\n", code, text);
    } else {
        fprintf(out,
                "hint: re-run with `--why` for a full explanation.\n");
    }
}

void core_diagnostics_write_json(FILE *out, const char *path,
                                 const char *message,
                                 const core_located *at) {
    core_diagnostics_write_json_kind(out, "error", path, message, at);
}

void core_diagnostics_write_json_kind(FILE *out, const char *severity,
                                      const char *path, const char *message,
                                      const core_located *at) {
    core_json_value *doc =
        core_diagnostics_json_kind(path, severity, message, at);
    if (doc == NULL) return;
    char *text = core_json_render(doc);
    if (text != NULL) {
        fputs(text, out);
        core_free(text);
    }
    core_json_free(doc);
}

#define CORE_TAB_WIDTH 4u
#define CORE_WINDOW 100u

/* ------------------------------------------------------------------------- */
/* UTF-8                                                                      */
/* ------------------------------------------------------------------------- */

static size_t seq_len(unsigned char b) {
    if (b < 0x80u) return 1;
    if (b >= 0xC2u && b <= 0xDFu) return 2;
    if (b >= 0xE0u && b <= 0xEFu) return 3;
    if (b >= 0xF0u && b <= 0xF4u) return 4;
    return 0;
}

static bool is_cont(unsigned char b) {
    return (b & 0xC0u) == 0x80u;
}

/*
 * Length in bytes of the character starting at `s[i]`. Invalid input is treated
 * as a one-byte character so callers always advance.
 */
static size_t char_len(const unsigned char *s, size_t n, size_t i) {
    size_t need = seq_len(s[i]);
    if (need == 0) return 1;
    if (need == 1) return 1;
    if (i + need > n) return 1;
    for (size_t k = 1; k < need; k++) {
        if (!is_cont(s[i + k])) return 1;
    }
    return need;
}

/* ------------------------------------------------------------------------- */
/* Growable buffer                                                            */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} dbuf;

static bool db_grow(dbuf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1) return false;
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    char *p = core_realloc(b->data, b->cap, cap);
    if (!p) return false;
    b->data = p;
    b->cap = cap;
    return true;
}

static bool db_putn(dbuf *b, const char *s, size_t n) {
    if (n == 0) return true;
    if (s == NULL) return false;
    if (!db_grow(b, n)) return false;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

static bool db_puts(dbuf *b, const char *s) {
    return db_putn(b, s, strlen(s));
}

static bool db_putc(dbuf *b, char c) {
    return db_putn(b, &c, 1);
}

static bool db_spaces(dbuf *b, size_t n) {
    if (!db_grow(b, n)) return false;
    memset(b->data + b->len, ' ', n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

static bool db_u32(dbuf *b, uint32_t v) {
    char tmp[10];
    size_t i = sizeof(tmp);
    do {
        i--;
        tmp[i] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0);
    return db_putn(b, tmp + i, sizeof(tmp) - i);
}

static size_t u32_digits(uint32_t v) {
    size_t n = 1;
    while (v >= 10u) {
        v /= 10u;
        n++;
    }
    return n;
}

/* ------------------------------------------------------------------------- */
/* Source navigation                                                          */
/* ------------------------------------------------------------------------- */

static void line_col(const char *src, size_t srclen, uint32_t start,
                     uint32_t *out_line, uint32_t *out_col) {
    size_t limit = start < srclen ? start : srclen;
    uint32_t line = 1;
    uint32_t col = 1;
    size_t offset = 0;
    size_t i = 0;
    const unsigned char *s = (const unsigned char *)src;

    while (i < srclen) {
        if (offset >= limit) break;
        size_t clen = char_len(s, srclen, i);
        bool bom = i == 0 && clen == 3 && s[0] == 0xEFu && s[1] == 0xBBu &&
                   s[2] == 0xBFu;
        offset += clen;
        if (bom) {
            i += clen;
            continue;
        }
        if (s[i] == '\n' && clen == 1) {
            line++;
            col = 1;
        } else {
            col++;
        }
        i += clen;
    }

    *out_line = line;
    *out_col = col;
}

/* The line itself, 1-based, without its terminator and without a trailing CR. */
static char *line_text(const char *src, size_t srclen, uint32_t line,
                       size_t *out_len) {
    size_t start = 0;
    for (uint32_t l = 1; l < line; l++) {
        const char *nl = memchr(src + start, '\n', srclen - start);
        if (!nl) {
            char *empty = core_alloc(1);
            if (empty) empty[0] = '\0';
            *out_len = 0;
            return empty;
        }
        start = (size_t)(nl - src) + 1;
    }
    const char *nl = memchr(src + start, '\n', srclen - start);
    size_t end = nl ? (size_t)(nl - src) : srclen;
    while (end > start && src[end - 1] == '\r') {
        end--;
    }
    size_t len = end - start;
    char *out = core_alloc(len + 1);
    if (!out) return NULL;
    memcpy(out, src + start, len);
    out[len] = '\0';
    *out_len = len;
    return out;
}

typedef struct {
    size_t off;
    size_t len;
    size_t col;
    size_t width;
} cell;

static size_t cell_width(const unsigned char *line, size_t off, size_t col) {
    if (line[off] == '\t') {
        return CORE_TAB_WIDTH - (col % CORE_TAB_WIDTH);
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Locate                                                                     */
/* ------------------------------------------------------------------------- */

const char *core_get_hint(const char *message) {
    struct rule {
        const char *prefix;
        const char *hint;
    };
    static const struct rule rules[] = {
        {"expected an expression, found end of input",
         "the file ends before the expression is complete; check for a missing operand or closing delimiter."},
        {"expected an expression",
         "check for a missing value, an extra operator, or a delimiter in the preceding expression."},
        {"expected `)` after the condition, found `=`",
         "use `==` to compare; a single `=` assigns a value."},
        {"expected `)`",
         "add the closing `)` for this call or parenthesized expression."},
        {"expected `}`",
         "add the closing `}` for this block, class, struct, or union."},
        {"expected `]`",
         "add the closing `]` for this array, index, slice, or type."},
        {"expected `;`",
         "add the missing `;` after the statement."},
        {"unexpected character",
         "check for a typo or unsupported character, such as a smart quote."},
        {"unterminated block comment", "close the comment with `*/`."},
        {"unterminated string",
         "close the string with `\"`; escape an embedded quote as `\\\"`."},
        {"unterminated escape sequence",
         "finish the escape or remove the trailing backslash."},
        {"unknown escape sequence",
         "use a supported escape: `\\n`, `\\t`, `\\r`, `\\a`, `\\b`, `\\f`, `\\v`, `\\0`, `\\\\`, `\\\"`, `\\'`, or `\\xHH`; raw strings `r\"...\"` need no escapes."},
        {"`\\x` needs two hex digits",
         "write exactly two hexadecimal digits after `\\x`, for example `\\x41`."},
        {"malformed hex literal",
         "write `0x` followed by at least one hexadecimal digit."},
        {"malformed binary literal",
         "write `0b` followed only by `0` and `1` digits."},
        {"invalid suffix on number",
         "remove the letters after the numeric literal; numeric type suffixes are not supported."},
        {"invalid integer literal",
         "check the literal's digits and ensure its value fits in a signed 64-bit integer."},
        {"invalid float literal",
         "check the decimal digits and exponent in the floating-point literal."},
        {"maximum expression nesting depth exceeded",
         "simplify or split the deeply nested expression."},
        {"maximum statement nesting depth exceeded",
         "split the deeply nested blocks or control-flow statements."},
        {"`let` must introduce a variable name",
         "write a new identifier after `let`, for example `let count = 0;`."},
        {"expected `=` after the variable name",
         "initialize the declared variable with `=`, for example `let count = 0;`."},
        {"invalid assignment target",
         "assign only to a variable, field, array element, or dereferenced pointer."},
        {"expression is not assignable",
         "assign only to a variable, field, array element, or dereferenced pointer."},
        {"undefined name",
         "check the spelling and declare the variable before using it."},
        {"undefined function",
         "check the spelling or declare the function with `fn` in this file; Tesseract file imports are not supported."},
        {"wrong number of arguments to function",
         "check the function declaration and pass the required number of arguments."},
        {"`put` expects exactly",
         "pass the single value that `put` prints."},
        {"`assert` expects exactly",
         "pass one boolean expression to `assert`."},
        {"`len` expects exactly",
         "pass one string, array, or slice to `len`."},
        {"`str` expects exactly",
         "pass one value to convert to a string."},
        {"`int` expects exactly",
         "pass one value to convert to an integer."},
        {"`float` expects exactly",
         "pass one value to convert to a float."},
        {"`print` expects exactly",
         "pass the single value that `print` prints."},
        {"`putln` expects exactly",
         "pass the single value that `putln` prints."},
        {"`input` expects exactly",
         "`input` takes no arguments; call `input()`."},
        {"method `",
         "check the method declaration and pass the required number and types of arguments."},
        {"`str.",
         "check the string method's required argument count and argument types."},
        {"str has no method",
         "check the string method name against the built-in string methods."},
        {"math has no function",
         "check the name; supported functions include `sqrt`, `pow`, `floor`, `ceil`, `round`, `abs`, `min`, `max`, `exp`, and `log`."},
        {"unknown module",
         "import a supported native module such as `math` or a C header before using its alias."},
        {"binary operator requires numeric types",
         "use numeric operands for arithmetic, or use `+` with two strings to concatenate them."},
        {"incompatible types in comparison",
         "compare values of compatible types, such as two numbers or two strings."},
        {"cannot assign",
         "assign only to a variable, field, array element, or pointer target, and keep the value compatible with its type."},
        {"initializer is incompatible with declared variable type",
         "make the initializer match the type after `:`, or remove the explicit type."},
        {"if condition must be bool",
         "use a boolean expression, for example `if (count > 0) { ... }`."},
        {"while condition must be bool",
         "use a boolean expression, for example `while (count < limit) { ... }`."},
        {"for condition must be bool",
         "use a boolean expression in the condition, for example `i < limit`."},
        {"ternary condition must be bool",
         "use a boolean expression before `?`, for example `ready ? yes : no`."},
        {"array and pointer index must be an integer",
         "use an integer expression as the index."},
        {"indexing requires an array, slice, string, or pointer",
         "index only an array, slice, string, or pointer value."},
        {"slicing requires an array, slice, or pointer",
         "take a slice from an array, slice, or pointer, and use integer bounds."},
        {"slice bounds must be integers",
         "use integer expressions for both slice bounds."},
        {"division by zero",
         "make the divisor non-zero before performing integer division."},
        {"modulo by zero",
         "make the divisor non-zero before performing integer modulo."},
        {"shift operator requires integer operands",
         "use integer values on both sides of `<<` or `>>`."},
        {"`break` is only valid inside a loop",
         "move `break` into a `while` or `for` loop."},
        {"`continue` is only valid inside a loop",
         "move `continue` into a `while` or `for` loop."},
        {"`return` outside a function or method body",
         "put `return` inside an `fn` or class method body."},
        {"file imports are not supported",
         "only native modules and C header imports are currently supported."},
        {"C header must be",
         "use a relative system header name such as `stdio.h`; traversal and absolute paths are not allowed."},
        {"unknown declared variable type",
         "use a built-in type, a declared class or record, or a supported pointer, array, or slice type."},
        {"unknown type `",
         "check the type name or declare the class or record before using it."},
        {"class `",
         "check the member name against the class's declared fields and methods."},
        {"struct or union `",
         "check the field name against the struct or union declaration."},
        {"`main` must be a Tesseract function",
         "declare the entry point as `fn main()` or `fn main(): int` without parameters."},
        {"native C calls are unchecked",
         "wrap the call in `unsafe { ... }`, or write `unsafe;` as the first statement of the file."},
        {"function contains unchecked operations",
         "call it inside `unsafe { ... }`, or write `unsafe;` as the first statement of the file."},
        {"raw pointer member access is unchecked",
         "put the access inside `unsafe { ... }`."},
        {"raw pointer indexing is unchecked",
         "put the indexing inside `unsafe { ... }`."},
        {"raw pointer slicing",
         "put the slice inside `unsafe { ... }`."},
        {"raw pointer arithmetic is unchecked",
         "put the arithmetic inside `unsafe { ... }`."},
        {"raw pointer dereference is unchecked",
         "put the dereference inside `unsafe { ... }`."},
        {"slice came from an unchecked boundary",
         "use the slice inside `unsafe { ... }`, or validate it first."},
        {"secure_zero on an untrusted slice",
         "call it inside `unsafe { ... }` after validating the slice."},
        {"match needs an `else` arm",
         "add `else => <value>` until enums make the arms exhaustive."},
        {"`unsafe;` must appear",
         "put `unsafe;` once, as the first statement of the file."},
        {"cannot use a compound assignment on undeclared variable",
         "declare the variable first, for example `x = 0;`."},
        {"a top-level const needs a constant initializer",
         "use literals or arithmetic on literals; a top-level const becomes a file-scope declaration."},
        {"cannot iterate over this value",
         "iterate over an array or a slice, for example `for x in items { ... }`."},
        {"repeat count must be an integer literal",
         "write a decimal integer literal, for example `[0.0; 4]`."},
        {"record initializer names an unknown struct or union",
         "declare the record first or fix its name."},
        {"initializer names an unknown record field",
         "check the field name against the record declaration."},
        {"union initializer may initialize only one field",
         "initialize a single union field; the others share the same storage."},
        {"variable is already declared",
         "assign to the existing variable instead, or choose another name."},
        {"duplicate",
         "rename one of the declarations; names must be unique in their scope."},
        {"cannot print a class instance",
         "print one of its fields instead."},
        {"cannot print an array or slice value",
         "print an element, or use `len(...)` for the length."},
        {"cannot print a pointer value",
         "print the value it points to with `*p`, or convert it first."},
        {"cannot print a struct or union value",
         "print one of its fields instead."},
        {"fixed-size arrays cannot be",
         "an array is not a value in C: take a slice with `[start:end]`."},
        {"index is always out of bounds",
         "check the index and the sequence length; --verify proved every possible index is invalid."},
        {"division by zero is guaranteed",
         "the divisor is zero on every path; check the expression before dividing."},
        {"shift count is out of range",
         "shift by an amount between 0 and the width of the type minus one."},
        {"expected a class name",
         "write the class name after the declaration, for example `class Box { ... }`."},
        {"expected a field or method declaration",
         "declare a field as `name: type;` or a method as `fn name(...) { ... }`."},
        {"expected a function name after `fn`",
         "write `fn name(...) -> type { ... }`."},
        {"expected a method name", "write the method name before its parameter list."},
        {"expected a module name after `@`",
         "write a known module name after `@`, such as `@math.sqrt(...)`."},
        {"expected an alias after `as`",
         "write the local name for the import, for example `import \"stdio.h\" as stdio;`."},
        {"expected a parameter",
         "write parameters as `name: type`, separated by commas."},
        {"expected a parameter name", "write a parameter name before its `: type`."},
        {"expected a record field name", "write a field as `name: type;`."},
        {"expected a record name",
         "write `struct Name { ... }`, `union Name { ... }` or `record Name { ... }`."},
        {"expected `case` or `else` in match",
         "write `case value => result,` or `else => result,`."},
        {"expected `fn` after `extern`", "write `extern fn name(...) -> type;`."},
        {"expected `in` after the loop variable",
         "write `for item in collection { ... }`."},
        {"expected a loop variable after `for`",
         "write `for item in collection { ... }`."},
        {"expected module name or string path after `import`",
         "write `import math;` or `import \"stdio.h\";`."},
        {"expected `:` or a method body after the member name",
         "write `name: type;` for a field or `fn name(...) { ... }` for a method."},
        {"expected a member name after `.`", "write the field or method name after the dot."},
        {"expected a library name after `link`", "write `link \"library\";`."},
        {"expected `;` after import", "terminate the import with `;`."},
        {"array literal cannot be empty", "add at least one element, for example `[0]` or `[0; 4]`."},
        {"fixed array type needs a constant length",
         "write an integer literal length, for example `int[3]`."},
        {"array[...] needs a constant length",
         "write an integer literal length, for example `array[i32, 3]`."},
        {"array length is out of range", "use a positive length that fits the target."},
        {"repeat count is out of range", "use a small positive count, for example `[0.0; 4]`."},
        {"repeat count must be an integer literal",
         "write a decimal integer literal as the count."},
        {"asm currently requires one string template",
         "write `asm volatile(\"...\");` with one string template."},
        {"`...` must be the final parameter", "move `...` to the end of the parameter list."},
        {"variadic parameters require an extern function",
         "declare variadic parameters only on `extern fn`."},
        {"integer literal is too long", "use a shorter literal or a smaller type."},
        {"float literal is too long", "use a shorter floating-point literal."},
        {"invalid interpolation expression", "put a normal expression inside `{ ... }`."},
        {"unexpected token after interpolation expression",
         "close the interpolation right after the expression."},
        {"unmatched `}` in interpolated string", "escape a literal brace as `}}`."},
        {"unterminated `{` in interpolated string",
         "close the interpolation with `}` or escape a literal brace as `{{`."},
        {"a `fn` method must declare its parameter list",
         "write `fn name() { ... }` even when there are no parameters."},
        {"address-of requires an assignable expression",
         "take the address of a variable, field or element, for example `&value`."},
        {"record field initializer has incompatible type",
         "give the field a value of its declared type."},
        {"struct and union declarations are only allowed at top level",
         "move the declaration out of the function body."},
        {"unsafe block has no body", "put the unchecked operations inside `unsafe { ... }`."},
        {"unary negation requires numeric type",
         "negate only integers or floats."},
        {"unknown field type", "declare the type first or fix its spelling."},
        {"unknown return type", "declare the return type first or fix its spelling."},
        {"expected ",
         "check the tokens around the caret; a name, type or delimiter is missing."},
        {"unused variable",
         "remove it, use it, or prefix the name with `_` to keep it intentionally."},
        {"unreachable statement",
         "remove it or move it before the terminating statement."},
        {"`let` is redundant", "write `name = value;` or `name: type = value;`."},
        {"`fn` is optional", "declare functions as `name(...) { ... }`."},
        {"`class` is optional", "declare types as `Name { ... }`."},
    };

    if (!message) return NULL;
    /* Coded diagnostics read `E1001: ...` or `W0001: ...`; match the hint
     * rules against the text after the code. */
    if ((message[0] == 'E' || message[0] == 'W') && message[1] >= '0' &&
        message[1] <= '9' && message[2] >= '0' && message[2] <= '9' &&
        message[3] >= '0' && message[3] <= '9' && message[4] >= '0' &&
        message[4] <= '9' && message[5] == ':' && message[6] == ' ')
        message += 7;
    for (size_t i = 0; i < sizeof(rules) / sizeof(rules[0]); i++) {
        size_t n = strlen(rules[i].prefix);
        if (strncmp(message, rules[i].prefix, n) == 0) {
            return rules[i].hint;
        }
    }
    return NULL;
}

/* Stable numeric code for a diagnostic message, or NULL when it has none.
 * Messages that already start with a code return NULL. */
const char *core_diagnostic_code(const char *message) {
    if (message == NULL) return NULL;
    if (message[0] == 'E' && message[1] >= '0' && message[1] <= '9' &&
        message[2] >= '0' && message[2] <= '9' && message[3] >= '0' &&
        message[3] <= '9' && message[4] >= '0' && message[4] <= '9' &&
        message[5] == ':')
        return NULL;

    static const struct {
        const char *prefix;
        const char *code;
    } rules[] = {
        /* Lexical */
        {"unexpected character", "E0001"},
        {"unterminated ", "E0001"},
        {"unknown escape sequence", "E0001"},
        {"malformed ", "E0001"},
        {"invalid suffix on number", "E0001"},
        {"invalid integer literal", "E0001"},
        {"invalid float literal", "E0001"},
        {"`\\x` needs two hex digits", "E0001"},
        /* Resource limits */
        {"maximum ", "E0003"},
        {"out of memory", "E0003"},
        /* Safety boundaries */
        {"native C calls are unchecked", "E1200"},
        {"function contains unchecked operations", "E1200"},
        {"raw pointer", "E1200"},
        {"slice came from an unchecked boundary", "E1200"},
        {"secure_zero on an untrusted slice", "E1200"},
        /* Declarations */
        {"cannot assign to constant", "E1300"},
        {"cannot assign to a function name", "E1300"},
        {"cannot assign to class", "E1300"},
        {"cannot assign to builtin", "E1300"},
        {"variable `", "E1300"},
        {"variable is already declared", "E1300"},
        {"duplicate", "E1300"},
        {"`main` must be", "E1300"},
        {"a top-level const", "E1300"},
        /* Types */
        {"cannot assign", "E1100"},
        {"initializer is incompatible", "E1100"},
        {"record field initializer has incompatible type", "E1100"},
        {"binary operator requires numeric types", "E1100"},
        {"incompatible types in comparison", "E1100"},
        {"unary negation requires numeric type", "E1100"},
        {"ternary condition must be bool", "E1100"},
        {"if condition must be bool", "E1100"},
        {"while condition must be bool", "E1100"},
        {"for condition must be bool", "E1100"},
        /* Calls */
        {"wrong number of arguments", "E1400"},
        {"method `", "E1400"},
        /* Sequences */
        {"array", "E1500"},
        {"index", "E1500"},
        {"slicing", "E1500"},
        /* Modules and C interop */
        {"unknown module", "E1600"},
        {"file imports are not supported", "E1600"},
        {"C header must be", "E1600"},
        {"unknown member", "E1600"},
        /* Control flow */
        {"`break` is only valid", "E1700"},
        {"`continue` is only valid", "E1700"},
        {"`return` outside", "E1700"},
        /* Syntax (last, so the specific rules above win) */
        {"expected ", "E0002"},
        {"invalid ", "E0002"},
        {"unexpected token", "E0002"},
        {"repeat count", "E0002"},
        {"library name", "E0002"},
        {"import path cannot", "E0002"},
        {"C header name cannot", "E0002"},
    };
    for (size_t i = 0; i < sizeof rules / sizeof rules[0]; i++) {
        size_t n = strlen(rules[i].prefix);
        if (strncmp(message, rules[i].prefix, n) == 0) return rules[i].code;
    }
    /* Argument-count messages start with the function name. */
    if (strstr(message, " expects ") != NULL) return "E1400";
    return NULL;
}

core_located *core_locate(const char *src, size_t srclen, core_span span,
                          const char *message) {
    if (!src) { src = ""; srclen = 0; }

    uint32_t line = 1;
    uint32_t col = 1;
    line_col(src, srclen, span.start, &line, &col);

    size_t llen = 0;
    char *text_line = line_text(src, srclen, line, &llen);
    if (!text_line) return NULL;

    /* Every byte is at most one character, so llen cells is an upper bound. */
    cell *cells = NULL;
    size_t ncells = 0;
    if (llen != 0) {
        cells = core_alloc(llen * sizeof(*cells));
        if (!cells) {
            core_free(text_line);
            return NULL;
        }
        const unsigned char *u = (const unsigned char *)text_line;
        size_t i = 0;
        size_t column = 0;
        while (i < llen) {
            size_t clen = char_len(u, llen, i);
            cells[ncells].off = i;
            cells[ncells].len = clen;
            cells[ncells].col = column;
            cells[ncells].width = cell_width(u, i, column);
            column += cells[ncells].width;
            ncells++;
            i += clen;
        }
    }

    size_t target = 0;
    size_t idx = (size_t)(col > 0 ? col - 1 : 0);
    if (idx < ncells) {
        target = cells[idx].col;
    } else {
        for (size_t i = 0; i < ncells; i++) {
            size_t end = cells[i].col + cells[i].width;
            if (end > target) target = end;
        }
    }

    /* Window long lines on both sides of the caret: a diagnostic must never
     * dump a 200 KB source line into a terminal. */
    bool windowed = target >= CORE_WINDOW ||
                    ncells > (size_t)4 * (size_t)CORE_WINDOW;
    size_t cut = 0;
    if (windowed) {
        cut = target > (CORE_WINDOW - 10u) ? target - (CORE_WINDOW - 10u) : 0;
    }
    size_t right_limit = windowed ? cut + CORE_WINDOW : 0;
    bool truncated_right = false;

    size_t first_index = 0;
    if (windowed) {
        while (first_index < ncells && cells[first_index].col < cut) {
            first_index++;
        }
    }
    size_t first_col = first_index < ncells ? cells[first_index].col : 0;
    size_t caret_col = target - first_col + (windowed ? 1u : 0u);

    dbuf body = {0};
    bool ok = true;
    const unsigned char *u = (const unsigned char *)text_line;
    for (size_t i = first_index; ok && i < ncells; i++) {
        if (windowed && cells[i].col >= right_limit) {
            truncated_right = true;
            break;
        }
        if (u[cells[i].off] == '\t') {
            ok = db_spaces(&body, cells[i].width);
        } else {
            ok = db_putn(&body, text_line + cells[i].off, cells[i].len);
        }
    }
    if (!ok) {
        core_free(body.data);
        core_free(cells);
        core_free(text_line);
        return NULL;
    }
    if (!body.data) {
        body.data = core_alloc(1);
        if (!body.data) {
            core_free(cells);
            core_free(text_line);
            return NULL;
        }
        body.data[0] = '\0';
        body.len = 0;
    }

    size_t pre = windowed ? 3 : 0;
    size_t suf = truncated_right ? 3 : 0;
    char *snippet = core_alloc(pre + body.len + suf + 1);
    if (snippet) {
        size_t off = 0;
        if (pre != 0) {
            memcpy(snippet, "\xE2\x80\xA6", 3);
            off = 3;
        }
        memcpy(snippet + off, body.data, body.len);
        off += body.len;
        if (suf != 0) {
            memcpy(snippet + off, "\xE2\x80\xA6", 3);
            off += 3;
        }
        snippet[off] = '\0';
    }
    core_free(body.data);
    core_free(text_line);

    if (!snippet) { core_free(cells); return NULL; }

    /* Underline the whole span, not just its first character. The span is
     * clamped to this line and to the visible window. */
    size_t line_start = span.start;
    while (line_start > 0 && src[line_start - 1] != '\n') line_start--;
    size_t span_end = span.end > span.start ? span.end : span.start + 1;
    size_t off_start = span.start - line_start;
    size_t off_end = span_end > line_start ? span_end - line_start : llen;
    if (off_end > llen) off_end = llen;
    size_t caret_width = 0;
    for (size_t i = 0; i < ncells; i++) {
        if (cells[i].off >= off_start && cells[i].off < off_end)
            caret_width += cells[i].width;
    }
    core_free(cells);
    if (caret_width == 0) caret_width = 1;
    if (windowed && caret_col + caret_width > CORE_WINDOW)
        caret_width = caret_col < CORE_WINDOW ? CORE_WINDOW - caret_col : 1;

    char *caret = core_alloc(caret_col + caret_width + 1);
    if (!caret) {
        core_free(snippet);
        return NULL;
    }
    memset(caret, ' ', caret_col);
    memset(caret + caret_col, '^', caret_width);
    caret[caret_col + caret_width] = '\0';

    core_located *at = core_alloc(sizeof(*at));
    if (!at) {
        core_free(caret);
        core_free(snippet);
        return NULL;
    }
    at->line = line;
    at->col = col;
    at->snippet = snippet;
    at->caret = caret;
    at->hint = core_get_hint(message);
    at->help = NULL;
    at->windowed = windowed;
    at->has_related = false;
    at->related.line = 0;
    at->related.col = 0;
    at->related.snippet = NULL;
    at->related.caret = NULL;
    at->related.label = NULL;
    at->has_fix = false;
    at->fix_start = 0;
    at->fix_end = 0;
    at->fix_text = NULL;
    return at;
}

bool core_located_add_related(core_located *at, const char *src, size_t srclen,
                              core_span span, const char *label) {
    if (at == NULL || at->has_related) return false;
    core_located *tmp = core_locate(src, srclen, span, "");
    if (tmp == NULL) return false;
    at->related.line = tmp->line;
    at->related.col = tmp->col;
    at->related.snippet = tmp->snippet;
    at->related.caret = tmp->caret;
    tmp->snippet = NULL;
    tmp->caret = NULL;
    if (label != NULL) {
        size_t n = strlen(label);
        at->related.label = core_alloc(n + 1);
        if (at->related.label == NULL) {
            core_located_free(tmp);
            return false;
        }
        memcpy(at->related.label, label, n + 1);
    }
    at->has_related = true;
    core_located_free(tmp);
    return true;
}

void core_located_free(core_located *at) {
    if (!at) return;
    core_free(at->snippet);
    core_free(at->caret);
    core_free(at->help);
    core_free(at->related.snippet);
    core_free(at->related.caret);
    core_free(at->related.label);
    core_free(at->fix_text);
    core_free(at);
}

/* ------------------------------------------------------------------------- */
/* Formatting                                                                 */
/* ------------------------------------------------------------------------- */

char *core_format_block(const char *path, const char *message,
                        const core_located *at) {
    return core_format_block_kind(path, "error", message, at);
}

char *core_format_block_kind(const char *path, const char *severity,
                             const char *message, const core_located *at) {
    if (!path || !message || !at) return NULL;
    if (severity == NULL) severity = "error";

    size_t width = u32_digits(at->line);
    if (at->has_related) {
        size_t related_width = u32_digits(at->related.line);
        if (related_width > width) width = related_width;
    }
    dbuf b = {0};
    bool ok = true;

    ok = ok && db_puts(&b, path);
    ok = ok && db_putc(&b, ':');
    ok = ok && db_u32(&b, at->line);
    ok = ok && db_putc(&b, ':');
    ok = ok && db_u32(&b, at->col);
    ok = ok && db_puts(&b, ": ");
    ok = ok && db_puts(&b, severity);
    ok = ok && db_puts(&b, ": ");
    ok = ok && db_puts(&b, message);
    ok = ok && db_putc(&b, '\n');

    if (at->has_related) {
        ok = ok && db_spaces(&b, width - u32_digits(at->related.line));
        ok = ok && db_u32(&b, at->related.line);
        ok = ok && db_puts(&b, " | ");
        ok = ok && db_puts(&b, at->related.snippet);
        ok = ok && db_putc(&b, '\n');

        ok = ok && db_spaces(&b, width);
        ok = ok && db_puts(&b, " | ");
        ok = ok && db_puts(&b, at->related.caret);
        if (at->related.label != NULL) {
            ok = ok && db_putc(&b, ' ');
            ok = ok && db_puts(&b, at->related.label);
        }
        ok = ok && db_putc(&b, '\n');
    }

    ok = ok && db_spaces(&b, width - u32_digits(at->line));
    ok = ok && db_u32(&b, at->line);
    ok = ok && db_puts(&b, " | ");
    ok = ok && db_puts(&b, at->snippet);
    ok = ok && db_putc(&b, '\n');

    ok = ok && db_spaces(&b, width);
    ok = ok && db_puts(&b, " | ");
    ok = ok && db_puts(&b, at->caret);
    ok = ok && db_putc(&b, '\n');

    if (at->hint) {
        ok = ok && db_spaces(&b, width + 1);
        ok = ok && db_puts(&b, "= note: ");
        ok = ok && db_puts(&b, at->hint);
        ok = ok && db_putc(&b, '\n');
    }

    if (at->help) {
        ok = ok && db_spaces(&b, width + 1);
        ok = ok && db_puts(&b, "= help: ");
        ok = ok && db_puts(&b, at->help);
        ok = ok && db_putc(&b, '\n');
    }

    if (!ok) {
        core_free(b.data);
        return NULL;
    }
    if (!b.data) {
        b.data = core_alloc(1);
        if (b.data) b.data[0] = '\0';
    }
    return b.data;
}

core_json_value *core_diagnostics_json(const char *path, const char *message,
                                       const core_located *at) {
    return core_diagnostics_json_kind(path, "error", message, at);
}

core_json_value *core_diagnostics_json_kind(const char *path,
                                            const char *severity,
                                            const char *message,
                                            const core_located *at) {
    if (!at) return NULL;

    /* The caret is ASCII spaces plus '^'; the reported column is the start
     * of the span, independent of how wide the underline is. */
    uint64_t caret_col = at->col > 0 ? (uint64_t)(at->col - 1) : 0;

    const char *keys[12] = {"path",   "line",     "column", "message",
                            "excerpt", "caret",   "windowed", "hint",
                            "help",   "fix",      "related", "severity"};
    core_json_value *vals[12] = {0};

    vals[0] = core_json_string(path ? path : "");
    vals[1] = core_json_uint(at->line);
    vals[2] = core_json_uint(at->col);
    vals[3] = core_json_string(message ? message : "");
    vals[4] = core_json_string(at->snippet);
    vals[5] = core_json_uint(caret_col);
    vals[6] = core_json_bool(at->windowed);
    vals[7] = at->hint ? core_json_string(at->hint) : core_json_null();
    vals[8] = at->help ? core_json_string(at->help) : core_json_null();

    if (at->has_fix) {
        const char *fix_keys[3] = {"start", "end", "replacement"};
        core_json_value *fix_vals[3] = {
            core_json_uint(at->fix_start),
            core_json_uint(at->fix_end),
            core_json_string(at->fix_text ? at->fix_text : "")
        };
        vals[9] = core_json_object(fix_keys, fix_vals, 3);
        if (vals[9] == NULL) {
            for (size_t i = 0; i < 3; i++) core_json_free(fix_vals[i]);
        }
    } else {
        vals[9] = core_json_null();
    }

    if (at->has_related) {
        const char *rel_keys[3] = {"line", "column", "label"};
        core_json_value *rel_vals[3] = {
            core_json_uint(at->related.line),
            core_json_uint(at->related.col),
            at->related.label ? core_json_string(at->related.label)
                              : core_json_null()
        };
        vals[10] = core_json_object(rel_keys, rel_vals, 3);
        if (vals[10] == NULL) {
            for (size_t i = 0; i < 3; i++) core_json_free(rel_vals[i]);
        }
    } else {
        vals[10] = core_json_null();
    }
    vals[11] = core_json_string(severity ? severity : "error");

    for (size_t i = 0; i < 12; i++) {
        if (!vals[i]) {
            for (size_t j = 0; j < 12; j++) {
                core_json_free(vals[j]);
            }
            return NULL;
        }
    }

    core_json_value *doc = core_json_object(keys, vals, 12);
    if (!doc) {
        for (size_t i = 0; i < 12; i++) {
            core_json_free(vals[i]);
        }
    }
    return doc;
}
