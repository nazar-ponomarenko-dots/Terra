#include "engine/frontend/ast.h"
#include "engine/sema/sema.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/* Parse and run sema; return true on success. Suppress stderr for error cases. */
static bool sema_ok(const char *src) {
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<test>");
    if (p == NULL) return false;
    bool ok = tess_sema_check(p, src, n, "<test>");
    tess_program_free(p);
    return ok;
}

static bool sema_err(const char *src) {
    /* Redirect stderr to /dev/null while checking expected-error cases so the
     * test output stays clean. */
    FILE *orig = stderr;
    FILE *null = fopen("/dev/null", "w");
    if (null) stderr = null;

    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<test>");
    bool ok = true;
    if (p != NULL) {
        ok = !tess_sema_check(p, src, n, "<test>");
        tess_program_free(p);
    }

    if (null) { fclose(null); stderr = orig; }
    return ok;
}

static bool sema_verify_ok(const char *src) {
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<test>");
    if (p == NULL) return false;
    bool ok = tess_sema_check_mode(p, src, n, "<test>", false, true, 0);
    tess_program_free(p);
    return ok;
}

static bool sema_verify_err(const char *src) {
    FILE *orig = stderr;
    FILE *null = fopen("/dev/null", "w");
    if (null) stderr = null;
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<test>");
    bool ok = true;
    if (p != NULL) {
        ok = !tess_sema_check_mode(p, src, n, "<test>", false, true, 0);
        tess_program_free(p);
    }
    if (null) { fclose(null); stderr = orig; }
    return ok;
}

static bool sema_safe_ok(const char *src) {
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<test>");
    if (p == NULL) return false;
    bool ok = tess_sema_check_mode(p, src, n, "<test>", true, false, 0);
    tess_program_free(p);
    return ok;
}

static bool sema_warn_ok(const char *src) {
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<test>");
    if (p == NULL) return false;
    bool ok = tess_sema_check_mode(p, src, n, "<test>", false, false, 1);
    tess_program_free(p);
    return ok;
}

static bool sema_warn_denied(const char *src) {
    FILE *orig = stderr;
    FILE *null = fopen("/dev/null", "w");
    if (null) stderr = null;
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<test>");
    bool ok = false;
    if (p != NULL) {
        ok = !tess_sema_check_mode(p, src, n, "<test>", false, false, 2);
        tess_program_free(p);
    }
    if (null) { fclose(null); stderr = orig; }
    return ok;
}

static bool sema_path_denied(const char *src, const char *path) {
    FILE *orig = stderr;
    FILE *null = fopen("/dev/null", "w");
    if (null) stderr = null;
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, path);
    bool denied = false;
    if (p != NULL) {
        denied = !tess_sema_check_mode(p, src, n, path, false, false, 2);
        tess_program_free(p);
    }
    if (null) { fclose(null); stderr = orig; }
    return denied;
}

/* ---- passing cases ---- */

static void test_hello(void) {
    check(sema_ok("put(\"hello\");"), "hello world passes sema");
}

static void test_assign_then_use(void) {
    check(sema_ok("x = 42;\nput(x);"), "assign-to-declare then use");
}

static void test_even_odd(void) {
    const char *src = "num = 2;\nput(!(num%2) ? \"Even\" : \"Odd\");\n";
    check(sema_ok(src), "even_odd passes sema");
}

static void test_class(void) {
    const char *src =
        "Counter {\n"
        "    n: int;\n"
        "    inc { n = n + 1; }\n"
        "    val: int { return n; }\n"
        "}\n"
        "c = Counter.new;\n"
        "c.inc;\n"
        "put(c.val);\n";
    check(sema_ok(src), "class with method passes sema");
}

static void test_method_params(void) {
    const char *src =
        "Greeter {\n"
        "    greet(name: str) { put(name); }\n"
        "}\n"
        "g = Greeter.new;\n"
        "g.greet(\"world\");\n";
    check(sema_ok(src), "method parameters visible in body");
}

static void test_forward_ref(void) {
    /* Class used before its definition in the source order */
    const char *src =
        "x = Animal.new;\n"
        "Animal { name: str; }\n";
    check(sema_ok(src), "forward class reference passes sema");
}

static void test_nested_scope(void) {
    const char *src =
        "i = 0;\n"
        "while (i < 10) {\n"
        "    i = i + 1;\n"
        "}\n"
        "put(i);\n";
    check(sema_ok(src), "while loop with outer variable passes");
}

static void test_if_else(void) {
    const char *src =
        "x = 5;\n"
        "if (x > 0) { put(\"pos\"); } else { put(\"non-pos\"); }\n";
    check(sema_ok(src), "if-else passes sema");
}

static void test_builtins(void) {
    check(sema_ok("x = str(42);"),    "str() builtin passes");
    check(sema_ok("x = int(\"3\");"), "int() builtin passes");
    check(sema_ok("x = len(\"hi\");"),"len() builtin passes");
    check(sema_ok("assert(1);"),      "assert() builtin passes");
    check(sema_ok("x = input();"),    "input() builtin passes");
}

static void test_builtin_argument_types(void) {
    check(sema_err("put([1, 2]);\n"),
          "printing an array literal is rejected");
    check(sema_err("let a = [1, 2];\nput(a);\n"),
          "printing an array variable is rejected");
    check(sema_err("struct P { x: int; }\nlet p = P { x: 1 };\nput(p);\n"),
          "printing a struct value is rejected");
    check(sema_err("C { x: int; }\nlet c = C.new;\nput(c);\n"),
          "printing a class instance is rejected");
    check(sema_err("let x = 1;\nput(str(&x));\n"),
          "str(pointer) is rejected");
    check(sema_err("put(len(1));\n"),
          "len(integer) is rejected");
    check(sema_err("assert(\"x\");\n"),
          "assert(string) is rejected");
    check(sema_ok("put(null);\n"), "printing null passes");
    check(sema_ok("let a = [1, 2];\nput(len(a));\n"),
          "len(array) passes");
    check(sema_ok("let s = \"hi\";\nput(len(s));\n"),
          "len(string) passes");
}

static void test_array_values(void) {
    check(sema_err("let a: int[3] = [1, 2, 3];\nlet b = a;\n"),
          "copying a fixed-size array is rejected");
    check(sema_err("let a: int[3] = [1, 2, 3];\na = [4, 5, 6];\n"),
          "reassigning a fixed-size array is rejected");
    check(sema_ok("let a: int[3] = [1, 2, 3];\na[0] = 9;\n"),
          "assigning a fixed-size array element passes");
    check(sema_ok("let a: int[0b11] = [1, 2, 3];\n"),
          "binary array length passes");
    check(sema_err("let a: int[0] = [1];\n"),
          "zero length array is rejected");
    check(sema_err("let a: int[99999999999999999999] = [1];\n"),
          "overflowing array length is rejected");
}

static void test_type_name_collisions(void) {
    check(sema_err("Foo { x: int; }\nfn Foo() {}\n"),
          "function named like a class is rejected");
    check(sema_err("struct Foo { x: int; }\nFoo { y: int; }\n"),
          "class named like a struct is rejected");
}

static void test_slice_fields(void) {
    check(sema_ok("S { data: slice[int]; }\n"
                  "let a = [1, 2, 3];\n"
                  "let s = S.new;\n"
                  "s.data = a[0:2];\n"
                  "put(s.data[1]);\n"
                  "put(len(s.data));\n"),
          "indexing and len() on a slice field pass");
}

static void test_module(void) {
    check(sema_ok("w = @math.sqrt;\n"), "@module expr passes sema");
}

/* ---- error cases ---- */

static void test_undefined_var(void) {
    check(sema_err("put(x);"), "undefined variable is rejected");
}

static void test_bad_lvalue(void) {
    check(sema_err("1 + 2 = 5;\n"), "non-lvalue assignment is rejected");
    check(sema_err("put(\"x\") = 5;\n"), "call result assignment is rejected");
}

static void test_arity_mismatch(void) {
    check(sema_ok("put(\"a\", \"b\");"), "put with 2 args is accepted");
    check(sema_ok("put();"),            "put with 0 args is accepted");
    check(sema_err("assert(1, 2);"),     "assert with 2 args is rejected");
}

static void test_return_outside_method(void) {
    check(sema_err("return 1;\n"), "top-level return is rejected");
}

static void test_constant_divmod_zero(void) {
    check(sema_err("put(1/0);\n"),   "integer division by zero is rejected");
    check(sema_err("put(1%0);\n"),   "integer modulo by zero is rejected");
    check(sema_err("put(1/-0);\n"),  "negated zero divisor is rejected");
    check(sema_ok("put(1/2);\n"),    "nonzero integer division passes");
    check(sema_ok("put(1.0/0.0);\n"),"float division by zero passes (IEEE)");
    check(sema_ok("d = 0;\nput(1/d);\n"),
          "division by a non-constant zero variable passes");
    check(sema_err("put((-9223372036854775807 - 1) / -1);\n"),
          "signed division overflow INT64_MIN / -1 is rejected");
    check(sema_err("put((-9223372036854775807 - 1) % -1);\n"),
          "signed modulo overflow INT64_MIN % -1 is rejected");
}

static void test_string_methods(void) {
    check(sema_ok("put(\"ab\".upper());\n"),        "str.upper passes");
    check(sema_ok("put(\"ab\".contains(\"a\"));\n"),"str.contains passes");
    check(sema_ok("put(\"ab\".at(0));\n"),          "str.at passes");
    check(sema_ok("put(\"ab\".replace(\"a\", \"b\"));\n"),
          "str.replace passes");
    check(sema_ok("let s = \"x\";\nput(s.trim().len());\n"),
          "string method chain passes");
    check(sema_ok("let t = \"x\".trim();\nput(t.upper());\n"),
          "string-typed variable keeps method dispatch");

    check(sema_err("put(\"ab\".nosuch());\n"),
          "unknown string method is rejected");
    check(sema_err("put(\"ab\".contains());\n"),
          "wrong arity on string method is rejected");
    check(sema_err("put(\"ab\".at(\"x\"));\n"),
          "non-int index on str.at is rejected");
    check(sema_err("put(\"ab\".find(5));\n"),
          "non-str needle on str.find is rejected");
}

static void test_math_module(void) {
    check(sema_ok("put(@math.sqrt(4.0));\n"), "math.sqrt passes");
    check(sema_ok("put(@math.min(1.0, 2.0));\n"), "math.min passes");
    check(sema_err("put(@math.sqr(4.0));\n"),
          "unknown math function is rejected");
}

static void test_shift_operators(void) {
    check(sema_ok("put(0xFF >> 4);\n"), "shift with hex literal passes");
    check(sema_ok("let m = 0b1100 | 0b0011;\nput(m & 0x0F);\n"),
          "bitwise mix of binary literals passes");
    check(sema_ok("put(1 << 10);\n"), "shift left passes");

    check(sema_err("put(1.5 << 2);\n"),
          "shift of float is rejected");
    check(sema_err("put(\"a\" >> 1);\n"),
          "shift of string is rejected");
    check(sema_err("put(1 << 64);\n"),
          "constant shift count >= 64 is rejected");
    check(sema_err("put(1 << -1);\n"),
          "negative constant shift count is rejected");
    check(sema_ok("put(1 << 62);\n"),
          "in-range constant shift count passes");
}

static void test_duplicate_class(void) {
    check(sema_err("A { x: int; }\nA { y: str; }\n"),
          "duplicate class name is rejected");
}

static void test_unknown_member(void) {
    const char *src =
        "Dog { name: str; }\n"
        "d = Dog.new;\n"
        "put(d.bark);\n";    /* 'bark' not declared */
    check(sema_err(src), "unknown member on instance is rejected");

    const char *src2 =
        "Cat { name: str; }\n"
        "Cat.bark;\n";   /* 'bark' not declared, accessed on the class symbol */
    check(sema_err(src2), "unknown member on class name is rejected");

    const char *src3 =
        "Bird { name: str; }\n"
        "b = Bird.new;\n"
        "b.bark();\n";
    check(sema_err(src3), "unknown method call is rejected");
}

/* ---- regressions ---- */

static void test_many_variables(void) {
    /* The old fixed-size (64 entry) scope table rejected the 65th name. */
    char src[4096];
    size_t n = 0;
    for (int i = 0; i < 120; i++) {
        n += (size_t)snprintf(src + n, sizeof src - n, "v%d = %d;\n", i, i);
    }
    check(sema_ok(src), "a scope with more than 64 variables works");
}

static void test_field_assignment_types(void) {
    const char *src =
        "Box { s: str; n: int; }\n"
        "b = Box.new;\n"
        "b.s = \"ok\";\n"
        "b.n = 42;\n";
    check(sema_ok(src), "correct field assignments pass");

    const char *bad =
        "Box { s: str; }\n"
        "b = Box.new;\n"
        "b.s = 12345;\n";
    check(sema_err(bad), "assigning int to a str field is rejected");
}

static void test_method_signatures(void) {
    const char *src =
        "Calc { add(a: int, b: int) { put(a + b); } }\n"
        "c = Calc.new;\n"
        "c.add(1, 2);\n";
    check(sema_ok(src), "method call with matching arguments passes");

    check(sema_err(
        "Calc { add(a: int, b: int) { put(a + b); } }\n"
        "c = Calc.new;\n"
        "c.add(1);\n"), "method call with too few arguments is rejected");

    check(sema_err(
        "Calc { add(a: int) { put(a); } }\n"
        "c = Calc.new;\n"
        "c.add(\"x\");\n"), "method call with wrong argument type is rejected");

    check(sema_err(
        "Calc { add(a: int) { put(a); } }\n"
        "c = Calc.new;\n"
        "c.add;\n"), "parameterised method used without a call is rejected");
}

static void test_duplicate_parameter(void) {
    check(sema_err("C { m(a: int, a: int) { put(a); } }\n"),
          "duplicate parameter is rejected");
}

static void test_function_semantics(void) {
    check(sema_ok("fn add(a: int, b: int): int { return a + b; }\n"
                  "x = add(2, 3);\n"),
          "declared function call passes");
    check(sema_err("fn add(a: int): int { return a; }\n"
                   "x = add();\n"),
          "function arity mismatch is rejected");
    check(sema_err("if (true) { scoped = 1; }\nput(scoped);\n"),
          "branch-local variable does not escape its scope");
}

static void test_duplicate_field(void) {
    check(sema_err("Box { x: int; x: str; }\n"),
          "duplicate field is rejected");
}

static void test_new_syntax(void) {
    check(sema_ok("let n = 5;\nput(f\"n = {n}\");\n"), "f-string passes sema");
    check(sema_ok("for i in 0..3 { put(i); }\n"), "range for passes sema");
    check(sema_ok("for i in 1..=3 { put(i); }\n"), "inclusive range for passes sema");
    check(sema_ok("let a = [1, 2];\nfor x in a { put(x); }\n"),
          "foreach over an array passes sema");
    check(sema_ok("fn total(xs: slice[int]) -> int {\n"
                  "    acc = 0;\n"
                  "    for x in xs { acc = acc + x; }\n"
                  "    return acc;\n}\n"),
          "foreach over a slice passes sema");
    check(sema_err("for x in 5 { put(x); }\n"),
          "foreach over an int is rejected");
    check(sema_ok("let r = match 2 { case 1 => \"one\", else => \"many\", };\nput(r);\n"),
          "match passes sema");
    check(sema_err("let r = match 2 { case 1 => \"one\", };\n"),
          "match without else is rejected");
    check(sema_ok("fn main() { let p: *i32 = null; "
                  "let a: array[i32, 3] = [1, 2, 3]; put(len(a)); }\n"),
          "prefix pointer and array type pass sema");
    check(sema_ok("record Point { x: i32; y: i32; }\n"
                  "let p = Point { x: 1, y: 2 };\nput(p.x);\n"),
          "record declaration passes sema");
    check(sema_ok("unsafe fn raw(p: *i32) -> i32 { return *p; }\nfn main() { }\n"),
          "unsafe fn passes sema");
    check(sema_ok("put(\"a\", 1, 2.5);\n"), "variadic put passes sema");
    check(sema_ok("fn main() { x = 1; x += 2; put(x); }\n"),
          "compound assignment passes sema");
    check(sema_err("fn main() { x += 2; }\n"),
          "compound assignment needs a declared target");
    check(sema_ok("const N = 3;\nfn main() { put(N); }\n"), "const passes sema");
    check(sema_err("fn main() { const N = 1; N = 2; }\n"),
          "reassigning a const is rejected");
    check(sema_err("const T = \"a\" + \"b\";\nfn main() { put(T); }\n"),
          "a top-level const needs a constant initializer");
    check(sema_ok("fn main() { let a: array[float, 4] = [0.0; 4]; put(a[3]); }\n"),
          "repeat literal passes sema");
    check(sema_ok("fn main() { let a: f32 = 1.5; let b: f64 = 2.5; put(a, b); }\n"),
          "f32 and f64 pass sema");
    check(sema_safe_ok("unsafe;\nfn main() { asm volatile(\"nop\"); }\n"),
          "a file-level unsafe opt-in allows asm");
    check(!sema_safe_ok("fn main() { asm volatile(\"nop\"); }\n"),
          "asm still needs unsafe in --safe");
    check(!sema_ok("put(1);\nunsafe;\nput(2);\n"),
          "unsafe; must be the first statement");
    check(sema_ok("fn main() { let m = if true { 1 } else { 2 }; put(m); }\n"),
          "if expression passes sema");
    check(sema_err("fn main() { let m = if true { 1 }; }\n"),
          "if expression needs an else");
    check(sema_ok("fn main() { for ch in \"ab\" { put(ch); } }\n"),
          "foreach over a string passes sema");
    check(sema_ok("fn main() { put(r\"C:\\temp\\new\"); }\n"),
          "raw strings pass sema");
    check(sema_ok("fn main() { let x: int; x = 5; put(x); }\n"),
          "let without a value passes sema");
    check(sema_err("fn main() { let x; }\n"),
          "let without a value needs a type");
}

static void test_verify_analysis(void) {
    check(sema_verify_ok("fn main() { let a = [1, 2, 3]; put(a[1]); }\n"),
          "verify accepts an in-bounds index");
    check(sema_verify_ok("fn main() { let a = [1, 2, 3]; "
                         "for i in 0..3 { put(a[i]); } }\n"),
          "verify proves a range-loop index in bounds");
    check(sema_verify_err("fn main() { let a = [1, 2, 3]; put(a[5]); }\n"),
          "verify rejects a constant out-of-bounds index");
    check(sema_verify_err("fn main() { let a = [1, 2, 3]; let i = -1; "
                          "put(a[i]); }\n"),
          "verify rejects a negative constant index");
    check(sema_verify_err("fn main() { let x = 10; put(1 / (x - 10)); }\n"),
          "verify rejects a guaranteed division by zero");
    check(sema_verify_ok("fn main() { let x = 10; put(1 / (x - 5)); }\n"),
          "verify accepts a non-zero divisor");
    check(sema_verify_ok("fn main() { let a = [1, 2, 3]; x = 0; "
                         "while (x < 3) { put(a[x]); x = x + 1; } }\n"),
          "verify accepts a loop index bounded by the condition");
    check(sema_verify_err("fn main() { let a = [1, 2, 3]; "
                          "let s = a[0:2]; put(s[5]); }\n"),
          "verify tracks slice lengths");
}

static void test_warnings(void) {
    const char *unused = "fn main() { let x = 1; }\n";
    check(sema_warn_ok(unused), "unused variable is only a warning");
    check(sema_warn_denied(unused), "--deny-warnings promotes it to an error");
    check(sema_warn_ok("fn main() { let x = 1; put(x); }\n"),
          "a used variable produces no warning");
    check(sema_warn_denied("fn main() { return; put(1); }\n"),
          "unreachable code is denied");
}

static void test_future_dialect(void) {
    const char *explicit_src = "fn main() { let x = 1; put(x); }\n";
    check(sema_path_denied(explicit_src, "test.tf"),
          ".tf denies explicit `fn`/`let` when warnings are denied");
    check(!sema_path_denied(explicit_src, "test.t"),
          ".t does not warn about explicit `fn`/`let`");
    check(!sema_path_denied("main() { x: int = 1; put(x); }\n", "test.tf"),
          ".tf accepts typed declarations without `let`");
    check(!sema_path_denied(
              "add(a: int, b: int) -> int { return a + b; }\n"
              "put(add(1, 2));\n", "test.tf"),
          ".tf accepts a top-level function without `fn`");
}

static void test_atomic_builtins(void) {
    check(sema_ok("fn main() { let c: atomic[int]; c.store(1); put(c.load()); }\n"),
          "atomic operations are accepted");
    check(sema_ok("fn main() { let c: atomic[int]; c.fetch_add(2); c.fetch_sub(1); put(c.exchange(3)); }\n"),
          "atomic fetch/exchange are accepted");
    check(sema_err("fn main() { let c: atomic[int]; c.nope(); }\n"),
          "an unknown atomic method is rejected");
    check(sema_err("fn main() { let c: atomic[int]; c.store(); }\n"),
          "atomic arity is checked");
    check(sema_err("fn main() { let c: atomic[int]; c.load(1); }\n"),
          "atomic load takes no argument");
    check(sema_ok("fn main() { let c: atomic[int]; let e = 0; put(c.compare_exchange(e, 1)); }\n"),
          "compare_exchange with a variable is accepted");
    check(sema_err("fn main() { let c: atomic[int]; put(c.compare_exchange(0, 1)); }\n"),
          "compare_exchange rejects a literal expected value");
    check(sema_ok("fn main() { let total = 0; unsafe { parallel for i in 0..4 reduction(+: total) { total += i; } } put(total); }\n"),
          "a reduction on a parallel loop is accepted");
    check(sema_err("fn main() { let total = 0; for i in 0..4 reduction(+: total) { total += i; } }\n"),
          "a reduction outside a parallel loop is rejected");
    check(sema_err("fn main() { unsafe { parallel for i in 0..4 reduction(+: missing) { put(i); } } }\n"),
          "a reduction on an undeclared variable is rejected");
}

static void test_async(void) {
    check(sema_ok("async fn work() -> int { return 1; }\n"
                  "fn main() { let t = work(); let v = await t; put(v); }\n"),
          "async call and await are accepted");
    check(sema_ok("async fn nothing() { put(1); }\n"
                  "fn main() { await nothing(); }\n"),
          "a void task is awaited as a statement");
    check(sema_err("fn main() { let x = 1; put(await x); }\n"),
          "await on a non-task is rejected");
    check(sema_err("fn main() { await 1; }\n"),
          "await on a literal is rejected");
}

int main(void) {
    test_hello();
    test_assign_then_use();
    test_even_odd();
    test_class();
    test_method_params();
    test_forward_ref();
    test_nested_scope();
    test_if_else();
    test_builtins();
    test_builtin_argument_types();
    test_array_values();
    test_type_name_collisions();
    test_slice_fields();
    test_module();
    test_undefined_var();
    test_bad_lvalue();
    test_arity_mismatch();
    test_return_outside_method();
    test_constant_divmod_zero();
    test_string_methods();
    test_math_module();
    test_shift_operators();
    test_duplicate_class();
    test_unknown_member();
    test_duplicate_field();
    test_many_variables();
    test_field_assignment_types();
    test_method_signatures();
    test_duplicate_parameter();
    test_function_semantics();
    test_new_syntax();
    test_verify_analysis();
    test_warnings();
    test_future_dialect();
    test_atomic_builtins();
    test_async();

    if (failures != 0) {
        fprintf(stderr, "%d sema test(s) failed\n", failures);
        return 1;
    }
    puts("sema: all tests passed");
    return 0;
}
