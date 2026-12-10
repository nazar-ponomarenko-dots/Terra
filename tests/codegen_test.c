#include "engine/compiler/c99_codegen.h"
#include "engine/frontend/ast.h"
#include "engine/sema/sema.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static tess_program *parse(const char *name, const char *src) {
    tess_program *program = tess_parse(src, strlen(src), name);
    if (program == NULL) {
        fprintf(stderr, "FAIL: could not parse %s\n", name);
        failures++;
    }
    return program;
}

static void test_basic_generation(void) {
    const char *src = "put(\"Hello!\");\n";
    tess_program *program = parse("basic.t", src);
    check(program != NULL, "basic program parses");
    if (program == NULL) return;

    check(tess_sema_check(program, src, strlen(src), "basic.t"), "basic program passes sema");

    char *code = c99_codegen_generate(program);
    check(code != NULL, "code generation succeeds");
    if (code != NULL) {
        check(strstr(code, "int main") != NULL, "generated code has main");
        check(strstr(code, "put_len(\"Hello!\", 6)") != NULL,
              "put(string literal) maps to length-aware put_len");
        check(strstr(code, "void put_len(const char* s, size_t n)") != NULL,
              "put_len runtime helper is emitted");
        check(code[0] != '\0', "generated code is not empty");
        free(code);
    }

    tess_program_free(program);
}

static void test_put_string_variable(void) {
    const char *src = "let s = \"Hi\";\nput(s);\n";
    tess_program *program = parse("putvar.t", src);
    check(program != NULL, "string-variable program parses");
    if (program == NULL) return;

    check(tess_sema_check(program, src, strlen(src), "putvar.t"), "string-variable program passes sema");

    char *code = c99_codegen_generate(program);
    check(code != NULL, "code generation succeeds for string variable");
    if (code != NULL) {
        check(strstr(code, "put_str") != NULL,
              "put(string variable) maps to put_str");
        free(code);
    }

    tess_program_free(program);
}

static void test_string_methods(void) {
    const char *src =
        "let s = \"  Hi  \";\n"
        "put(s.trim());\n"
        "put(s.trim().upper());\n"
        "put(s.contains(\"H\"));\n"
        "put(s.find(\"H\"));\n";
    tess_program *program = parse("strmeth.t", src);
    check(program != NULL, "string-method program parses");
    if (program == NULL) return;

    check(tess_sema_check(program, src, strlen(src), "strmeth.t"),
          "string-method program passes sema");

    char *code = c99_codegen_generate(program);
    check(code != NULL, "string-method code generation succeeds");
    if (code != NULL) {
        check(strstr(code, "terra_str_trim(") != NULL,
              "trim dispatches to terra_str_trim");
        check(strstr(code, "terra_str_upper(") != NULL,
              "upper dispatches to terra_str_upper");
        check(strstr(code, "terra_str_contains(") != NULL,
              "contains dispatches to terra_str_contains");
        check(strstr(code, "char* terra_str_upper(const char* s)") != NULL,
              "string method helpers are emitted");
        free(code);
    }

    tess_program_free(program);
}

static void test_safe_mode(void) {
    const char *src = "let a = 2;\nput(a + 3);\n"
                      "let shifted = a << 4;\nput(shifted >> 1);\n"
                      "let nums = [1, 2];\nput(nums[0]);\n";
    tess_program *program = parse("safe.t", src);
    check(program != NULL, "safe-mode program parses");
    if (program == NULL) return;

    check(tess_sema_check(program, src, strlen(src), "safe.t"), "safe-mode program passes sema");

    char *code = c99_codegen_generate_mode(program, false, true);
    check(code != NULL, "safe-mode code generation succeeds");
    if (code != NULL) {
        check(strstr(code, "terra_checked_add(a, 3)") != NULL,
              "safe mode wraps integer addition in a checked helper");
        check(strstr(code, "terra_checked_shl(a, terra_checked_shift_count(") != NULL,
              "safe mode wraps left shift in a checked helper");
        check(strstr(code, "terra_checked_shr(shifted, terra_checked_shift_count(") != NULL,
              "safe mode wraps right shift in a checked helper");
        check(strstr(code, "terra_check_index") != NULL,
              "safe mode bounds-checks array indexing");
        check(strstr(code, "void terra_panic(const char* msg)") != NULL,
              "safe mode emits the panic helper");
        check(strstr(code, "abort()") != NULL,
              "panic terminates the program instead of returning");
        free(code);
    }

    tess_program_free(program);
}

static void test_hex_binary_shift_codegen(void) {
    const char *src =
        "put(0xFF);\n"
        "put(1 << 10);\n"
        "let m = 0b1100 & 0x0F;\n"
        "put(m);\n";
    tess_program *program = parse("bits.t", src);
    check(program != NULL, "bit-ops program parses");
    if (program == NULL) return;

    check(tess_sema_check(program, src, strlen(src), "bits.t"),
          "bit-ops program passes sema");

    char *code = c99_codegen_generate(program);
    check(code != NULL, "bit-ops code generation succeeds");
    if (code != NULL) {
        check(strstr(code, "<< 10") != NULL, "shift left reaches generated C");
        check(strstr(code, "255") != NULL, "hex literal 0xFF reaches generated C");
        check(strstr(code, "& 15") != NULL,
              "hex literal 0x0F reaches generated C");
        free(code);
    }

    tess_program_free(program);
}

static void test_large_generation(void) {
    /* Enough top-level assignments to push the generated C past the old
     * fixed 64 KiB output buffer. Parsing only: the point is buffer growth. */
    const size_t lines = 5000;
    size_t cap = lines * 32 + 64;
    char *src = malloc(cap);
    check(src != NULL, "large source buffer allocated");
    if (src == NULL) return;

    size_t used = 0;
    for (size_t i = 0; i < lines; i++) {
        used += (size_t)snprintf(src + used, cap - used, "v%zu = %zu;\n", i, i);
    }
    src[used] = '\0';

    tess_program *program = parse("large.t", src);
    check(program != NULL, "large program parses");
    if (program != NULL) {
        char *code = c99_codegen_generate(program);
        check(code != NULL, "large code generation succeeds");
        if (code != NULL) {
            check(strlen(code) > 65536,
                  "large generated code exceeds the old 64 KiB buffer");
            size_t n = strlen(code);
            check(n > 0 && code[n - 1] == '\n',
                  "large generated code is NUL-terminated and complete");
            free(code);
        }
        tess_program_free(program);
    }

    free(src);
}

static void test_builtins(void) {
    const char *src =
        "x = 1.5;\n"
        "put(x);\n"
        "put(len(\"hello\"));\n"
        "put(str(42));\n"
        "put(int(3.9));\n"
        "put(float(7));\n"
        "assert(1 == 1);\n";
    tess_program *program = parse("builtins.t", src);
    check(program != NULL, "builtins program parses");
    if (program == NULL) return;

    check(tess_sema_check(program, src, strlen(src), "builtins.t"),
          "builtins program passes sema");

    char *code = c99_codegen_generate(program);
    check(code != NULL, "builtins code generation succeeds");
    if (code != NULL) {
        check(strstr(code, "put_float") != NULL, "put(float) maps to put_float");
        check(strstr(code, "static inline void put_float") != NULL,
              "put_float is defined in the runtime");
        check(strstr(code, "terra_len") != NULL, "len maps to terra_len");
        check(strstr(code, "terra_str_int") != NULL, "str(int) maps to terra_str_int");
        check(strstr(code, "terra_int_from_float") != NULL,
              "int(float) maps to terra_int_from_float");
        check(strstr(code, "terra_float_from_int") != NULL,
              "float(int) maps to terra_float_from_int");
        check(strstr(code, "terra_assert") != NULL, "assert maps to terra_assert");
        free(code);
    }
    tess_program_free(program);
}

static void test_string_escaping(void) {
    const char *src = "put(\"a\\\"b\\\\c\\n\\t\");\n";
    tess_program *program = parse("escape.t", src);
    check(program != NULL, "escaping program parses");
    if (program == NULL) return;

    char *code = c99_codegen_generate(program);
    check(code != NULL, "escaping code generation succeeds");
    if (code != NULL) {
        check(strstr(code, "\\\"") != NULL, "quote is escaped");
        check(strstr(code, "\\\\") != NULL, "backslash is escaped");
        check(strstr(code, "\\n") != NULL, "newline is escaped");
        check(strstr(code, "\\t") != NULL, "tab is escaped");
        free(code);
    }
    tess_program_free(program);
}

static void test_init_class_tracking(void) {
    const char *src =
        "Point {\n"
        "    x: int;\n"
        "    init(v: int) { self.x = v; }\n"
        "    show { put(self.x); }\n"
        "}\n"
        "p = Point.init(7);\n"
        "p.show;\n";
    tess_program *program = parse("init.t", src);
    check(program != NULL, "init program parses");
    if (program == NULL) return;

    check(tess_sema_check(program, src, strlen(src), "init.t"),
          "init program passes sema");

    char *code = c99_codegen_generate(program);
    check(code != NULL, "init code generation succeeds");
    if (code != NULL) {
        check(strstr(code, "Point_show(p)") != NULL,
              "variables built with init() dispatch methods correctly");
        check(strstr(code, "UNSUPPORTED") == NULL,
              "init program has no unsupported constructs");
        free(code);
    }
    tess_program_free(program);
}

static void test_small_buffer_rejected(void) {
    const char *src = "put(\"Hello!\");\n";
    tess_program *program = parse("small.t", src);
    check(program != NULL, "small-buffer program parses");
    if (program != NULL) {
        char small[16];
        memset(small, 'x', sizeof small);
        size_t written = c99_codegen_program(program, small, sizeof small);
        check(written == 0, "undersized output buffer is rejected");
        check(small[0] == '\0', "undersized buffer is reset");
        tess_program_free(program);
    }
}

static void test_functions_and_c99_scopes(void) {
    const char *src =
        "fn add(a: int, b: int): int { return a + b; }\n"
        "x = add(2, 3);\n"
        "if (true) { y = 8; put(y); }\n"
        "y = 9;\n"
        "put(y);\n";
    tess_program *program = parse("functions.t", src);
    check(program != NULL, "function program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "functions.t"),
          "function program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "function program generates");
    if (code != NULL) {
        check(strstr(code, "__auto_type") == NULL,
              "generator emits standard C declarations");
        check(strstr(code, "static int64_t add(int64_t a, int64_t b);") != NULL,
              "function prototype is emitted before use");
        check(strstr(code, "int64_t x = add(2, 3);") != NULL,
              "function result is assigned with an explicit C type");
        free(code);
    }
    tess_program_free(program);
}

static void test_class_return_types(void) {
    const char *src =
        "Node { val: int; get: Node { return Node.new; } }\n"
        "fn make(): Node { return Node.new; }\n"
        "let n = Node.new;\n"
        "let m = n.get();\n"
        "put(m.val);\n"
        "let q = make();\n"
        "put(q.val);\n";
    tess_program *program = parse("retclass.t", src);
    check(program != NULL, "class-return program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "retclass.t"),
          "class-return program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "class-return program generates");
    if (code != NULL) {
        check(strstr(code, "Node* Node_get(Node* self)") != NULL,
              "method returning a class emits a pointer receiver result");
        check(strstr(code, "static Node* make(void)") != NULL,
              "function returning a class emits a pointer result");
        check(strstr(code, "Node* m = Node_get(n);") != NULL,
              "class-valued call result is declared as a pointer");
        free(code);
    }
    tess_program_free(program);
}

static void test_slice_field_codegen(void) {
    const char *src =
        "S { data: slice[int]; }\n"
        "let a = [1, 2, 3];\n"
        "let s = S.new;\n"
        "s.data = a[0:2];\n"
        "put(s.data[1]);\n"
        "put(len(s.data));\n";
    tess_program *program = parse("slicefield.t", src);
    check(program != NULL, "slice-field program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "slicefield.t"),
          "slice-field program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "slice-field program generates");
    if (code != NULL) {
        check(strstr(code, "((s)->data).data") != NULL,
              "slice field indexing reads through the field data pointer");
        check(strstr(code, "((s)->data).len") != NULL,
              "slice field len() reads the field length");
        free(code);
    }
    tess_program_free(program);
}

static void test_string_array_codegen(void) {
    const char *src =
        "let a = [\"x\", \"y\"];\n"
        "put(a[1]);\n"
        "put(len(a));\n";
    tess_program *program = parse("strarray.t", src);
    check(program != NULL, "string-array program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "strarray.t"),
          "string-array program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "string-array program generates");
    if (code != NULL) {
        check(strstr(code, "const char* a[2]") != NULL,
              "string array literal declares const char* elements");
        check(strstr(code, "put_str((a)[1])") != NULL,
              "string array indexing dispatches to put_str");
        free(code);
    }
    tess_program_free(program);
}

static void test_fixed_array_call_codegen(void) {
    const char *src =
        "fn sum(xs: int[3]): int { return xs[0] + xs[1] + xs[2]; }\n"
        "put(sum([1, 2, 3]));\n"
        "let a: int[3] = [4, 5, 6];\n"
        "put(sum(a));\n";
    tess_program *program = parse("arrparam.t", src);
    check(program != NULL, "fixed-array parameter program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "arrparam.t"),
          "fixed-array parameter program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "fixed-array parameter program generates");
    if (code != NULL) {
        check(strstr(code, "int64_t xs[3]") != NULL,
              "int array parameter uses the same element type as literals");
        check(strstr(code, "((int64_t[]){1, 2, 3})") != NULL,
              "array literal argument matches the parameter element type");
        free(code);
    }
    tess_program_free(program);
}

static void test_binary_array_length_codegen(void) {
    const char *src = "let a: int[0b11] = [1, 2, 3];\nput(a[2]);\n";
    tess_program *program = parse("binlen.t", src);
    check(program != NULL, "binary array-length program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "binlen.t"),
          "binary array-length program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "binary array-length program generates");
    if (code != NULL) {
        check(strstr(code, "a[3]") != NULL,
              "binary array length is normalized to decimal");
        check(strstr(code, "0b") == NULL,
              "binary prefix never leaks into generated C");
        free(code);
    }
    tess_program_free(program);
}

static void test_safe_bounds_codegen(void) {
    const char *src =
        "let s = \"abc\";\n"
        "let i = 10;\n"
        "put(s[i]);\n"
        "put([1, 2, 3][i]);\n"
        "struct R { xs: int[3]; }\n"
        "let r = R { xs: [1, 2, 3] };\n"
        "put(r.xs[i]);\n"
        "let a = [1, 2, 3];\n"
        "let b = a[0:i];\n"
        "put(len(b));\n";
    tess_program *program = parse("safebounds.t", src);
    check(program != NULL, "safe-bounds program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "safebounds.t"),
          "safe-bounds program passes sema");
    char *code = c99_codegen_generate_mode(program, false, true);
    check(code != NULL, "safe-bounds program generates");
    if (code != NULL) {
        check(strstr(code, "strlen(s)") != NULL,
              "safe string indexing bounds-checks with strlen");
        check(strstr(code, "), 3)") != NULL,
              "safe array-literal indexing uses the literal length");
        check(strstr(code, "sizeof((r).xs)") != NULL,
              "safe struct array-field indexing checks the field length");
        check(strstr(code, "terra_check_slice") != NULL,
              "safe slicing checks start, end, and length");
        free(code);
    }
    tess_program_free(program);
}

static void test_safe_negation_codegen(void) {
    const char *src =
        "let x = -9223372036854775807 - 1;\n"
        "put(-x);\n";
    tess_program *program = parse("safeneg.t", src);
    check(program != NULL, "safe-negation program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "safeneg.t"),
          "safe-negation program passes sema");
    char *code = c99_codegen_generate_mode(program, false, true);
    check(code != NULL, "safe-negation program generates");
    if (code != NULL) {
        check(strstr(code, "terra_checked_neg((long long)(x))") != NULL,
              "safe unary negation uses the checked helper");
        check(strstr(code, "long long terra_checked_neg(long long a)") != NULL,
              "the checked negation helper is emitted");
        free(code);
    }
    tess_program_free(program);
}

static void test_binary_precedence(void) {
    const char *src = "put(1 / (2 + 3));\n";
    tess_program *program = parse("precedence.t", src);
    check(program != NULL, "precedence program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "precedence.t"),
          "precedence program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "precedence program generates");
    if (code != NULL) {
        check(strstr(code, "1 / (2 + 3)") != NULL,
              "binary operands keep their grouping");
        free(code);
    }
    tess_program_free(program);
}

static void test_reference_counting_codegen(void) {
    const char *src =
        "class Node { val: int; }\n"
        "class Holder { node: Node; }\n"
        "fn main() {\n"
        "    let a = Node.new;\n"
        "    let h = Holder.new;\n"
        "    h.node = a;\n"
        "    {\n"
        "        let b = a;\n"
        "        put(b.val);\n"
        "    }\n"
        "}\n";
    tess_program *program = parse("rc.t", src);
    check(program != NULL, "reference-counting program parses");
    if (program == NULL) return;
    check(tess_sema_check(program, src, strlen(src), "rc.t"),
          "reference-counting program passes sema");
    char *code = c99_codegen_generate(program);
    check(code != NULL, "reference-counting program generates");
    if (code != NULL) {
        check(strstr(code, "Node_rc_deinit") != NULL,
              "every class gets a generated finalizer");
        check(strstr(code, "terra_rc_calloc(1, sizeof(Node)") != NULL,
              "class instances are reference-counted allocations");
        check(strstr(code, "terra_rc_retain(a)") != NULL,
              "aliasing an owned value retains it");
        check(strstr(code, "terra_rc_release(b);") != NULL,
              "a block-scoped owner is released at the end of its block");
        check(strstr(code, "terra_rc_release(__terra_old_") != NULL,
              "storing into a class field releases the old value");
        check(strstr(code, "terra_rc_retain(other)") != NULL ||
              strstr(code, "terra_rc_retain(a)") != NULL,
              "storing a borrowed value into a field retains it");
        free(code);
    }
    tess_program_free(program);
}

static void test_stack_allocation_codegen(void) {
    const char *non_escaping =
        "class Point { x: int; }\n"
        "fn main() { let p = Point.new; p.x = 1; put(p.x); }\n";
    tess_program *program = parse("stack1.t", non_escaping);
    check(program != NULL, "non-escaping program parses");
    if (program != NULL) {
        check(tess_sema_check(program, non_escaping, strlen(non_escaping),
                              "stack1.t"),
              "non-escaping program passes sema");
        char *code = c99_codegen_generate(program);
        check(code != NULL, "non-escaping program generates");
        if (code != NULL) {
            check(strstr(code, "__terra_stack_") != NULL,
                  "a non-escaping object uses stack storage");
            check(strstr(code, "escaped its scope") != NULL,
                  "stack storage is guarded by a runtime escape check");
            check(strstr(code, "terra_rc_calloc(1, sizeof(Point)") == NULL,
                  "a non-escaping object is not heap allocated");
            free(code);
        }
        tess_program_free(program);
    }

    const char *escaping =
        "class Point { x: int; }\n"
        "class Holder { p: Point; }\n"
        "fn main() {\n"
        "    let h = Holder.new;\n"
        "    let p = Point.new;\n"
        "    h.p = p;\n"
        "    put(h.p.x);\n"
        "}\n";
    program = parse("stack2.t", escaping);
    check(program != NULL, "escaping program parses");
    if (program != NULL) {
        check(tess_sema_check(program, escaping, strlen(escaping),
                              "stack2.t"),
              "escaping program passes sema");
        char *code = c99_codegen_generate(program);
        check(code != NULL, "escaping program generates");
        if (code != NULL) {
            check(strstr(code, "terra_rc_calloc(1, sizeof(Point)") != NULL,
                  "an object stored into a field stays on the heap");
            free(code);
        }
        tess_program_free(program);
    }

    const char *weak_use =
        "class Point { x: int; }\n"
        "fn main() {\n"
        "    let p = Point.new;\n"
        "    let w = weak(p);\n"
        "    p.x = 1;\n"
        "    put(strong(w).x);\n"
        "}\n";
    program = parse("stack3.t", weak_use);
    check(program != NULL, "weak-use program parses");
    if (program != NULL) {
        check(tess_sema_check(program, weak_use, strlen(weak_use),
                              "stack3.t"),
              "weak-use program passes sema");
        char *code = c99_codegen_generate(program);
        check(code != NULL, "weak-use program generates");
        if (code != NULL) {
            check(strstr(code, "terra_rc_calloc(1, sizeof(Point)") != NULL,
                  "an object observed weakly stays on the heap");
            free(code);
        }
        tess_program_free(program);
    }
}

static void test_record_layout_assertions(void) {
    const char *src =
        "struct P { x: i32; y: int; }\n"
        "let p = P { x: 1, y: 2 };\n"
        "put(p.y);\n";
    tess_program *program = parse("layout.t", src);
    check(program != NULL, "record-layout program parses");
    if (program != NULL) {
        check(tess_sema_check(program, src, strlen(src), "layout.t"),
              "record-layout program passes sema");
        char *code = c99_codegen_generate(program);
        check(code != NULL, "record-layout program generates");
        if (code != NULL) {
            check(strstr(code, "struct terra_layout_probe_") != NULL,
                  "record layout emits an alignment probe");
            check(strstr(code, "terra_align_") != NULL,
                  "record layout asserts field alignment");
            check(strstr(code, "terra_order_") != NULL,
                  "record layout asserts field order and non-overlap");
            free(code);
        }
        tess_program_free(program);
    }

    const char *usrc =
        "union Register { bits: u32; bytes: array[u8, 4]; }\n"
        "let r = Register { bits: 1 };\n"
        "put(r.bits);\n";
    program = parse("unionlayout.t", usrc);
    check(program != NULL, "union-layout program parses");
    if (program != NULL) {
        check(tess_sema_check(program, usrc, strlen(usrc), "unionlayout.t"),
              "union-layout program passes sema");
        char *code = c99_codegen_generate(program);
        check(code != NULL, "union-layout program generates");
        if (code != NULL) {
            check(strstr(code, "terra_union_layout_") != NULL,
                  "union layout asserts members start at offset zero");
            free(code);
        }
        tess_program_free(program);
    }
}

static void test_parallel_for_codegen(void) {
    const char *src =
        "fn main() {\n"
        "    let a: array[int, 4] = [0, 0, 0, 0];\n"
        "    parallel for (i = 0; i < 4; i += 1) { a[i] = i; }\n"
        "}\n";
    tess_program *program = parse("parallel.t", src);
    check(program != NULL, "parallel program parses");
    if (program != NULL) {
        check(tess_sema_check(program, src, strlen(src), "parallel.t"),
              "parallel program passes sema");
        char *code = c99_codegen_generate(program);
        check(code != NULL, "parallel program generates");
        if (code != NULL) {
            check(strstr(code, "#pragma omp parallel for") != NULL,
                  "parallel for emits an OpenMP pragma");
            check(strstr(code, "#ifdef _OPENMP") != NULL,
                  "the OpenMP pragma is guarded so serial builds still work");
            check(strstr(code, "for (int64_t i = 0; i < 4; i += 1)") != NULL,
                  "the parallel loop is canonical (no outer condition parens)");
            free(code);
        }
        tess_program_free(program);
    }
}

int main(void) {
    test_basic_generation();
    test_put_string_variable();
    test_string_methods();
    test_hex_binary_shift_codegen();
    test_safe_mode();
    test_large_generation();
    test_builtins();
    test_string_escaping();
    test_binary_precedence();
    test_init_class_tracking();
    test_small_buffer_rejected();
    test_functions_and_c99_scopes();
    test_class_return_types();
    test_slice_field_codegen();
    test_string_array_codegen();
    test_fixed_array_call_codegen();
    test_binary_array_length_codegen();
    test_safe_bounds_codegen();
    test_safe_negation_codegen();
    test_reference_counting_codegen();
    test_stack_allocation_codegen();
    test_parallel_for_codegen();
    test_record_layout_assertions();

    if (failures != 0) {
        fprintf(stderr, "%d codegen test(s) failed\n", failures);
        return 1;
    }
    printf("codegen tests passed\n");
    return 0;
}
