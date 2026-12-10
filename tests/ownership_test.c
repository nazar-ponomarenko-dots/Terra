#include "engine/frontend/ast.h"
#include "engine/sema/ownership.h"

#include <stdio.h>
#include <string.h>

/* Unit tests for the affine ownership checker (--strict-ownership). Each case
 * parses a small program and asks the checker directly; expected failures
 * keep stderr quiet. */

static int failures = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static void ownership_case(const char *src, bool expect_ok, const char *what) {
    size_t n = strlen(src);
    tess_program *p = tess_parse(src, n, "<ownership>");
    if (p == NULL) {
        check(!expect_ok, what);
        return;
    }
    FILE *orig = stderr;
    FILE *null = expect_ok ? NULL : fopen("/dev/null", "w");
    if (null) stderr = null;
    bool ok = tess_ownership_check(p, src, n, "<ownership>");
    if (null) { fclose(null); stderr = orig; }
    tess_program_free(p);
    check(ok == expect_ok, what);
}

int main(void) {
    ownership_case(
        "class N { v: int; }\n"
        "fn main() { let a = N.new; let b = a; put(b.v); }\n",
        true, "moving a value and using the new owner is accepted");

    ownership_case(
        "class N { v: int; }\n"
        "fn main() { let a = N.new; let b = a; put(a.v); }\n",
        false, "use after move is rejected");

    ownership_case(
        "class N { v: int; }\n"
        "fn f(n: N) { put(n.v); }\n"
        "fn main() { let a = N.new; f(a); put(a.v); }\n",
        true, "passing to an ordinary parameter borrows");

    ownership_case(
        "class N { v: int; }\n"
        "class H { p: N; }\n"
        "fn main() { let h = H.new; let a = N.new; h.p = a; put(a.v); }\n",
        false, "storing into a field moves the value");

    ownership_case(
        "class N { v: int; }\n"
        "fn f(a: N) {\n"
        "    if (a.v == 0) { let b = a; put(b.v); return; }\n"
        "    put(a.v);\n"
        "}\n"
        "fn main() { let n = N.new; f(n); }\n",
        true, "a move in a return-terminated branch does not poison the join");

    ownership_case(
        "class N { v: int; }\n"
        "fn main() {\n"
        "    let a = N.new;\n"
        "    if (a.v == 0) { let b = a; put(b.v); }\n"
        "    put(a.v);\n"
        "}\n",
        false, "a conditional move leaves the value maybe-moved");

    ownership_case(
        "class N { v: int; }\n"
        "fn main() { let a = N.new; let b = a; a = N.new; put(a.v); }\n",
        true, "reassignment restores ownership after a move");

    ownership_case(
        "class N { v: int; }\n"
        "record Pair { n: N; }\n"
        "fn main() { let a = N.new; let p = Pair { n: a }; put(a.v); }\n",
        false, "a record initializer takes ownership of class fields");

    ownership_case(
        "class N { v: int; }\n"
        "record Pair { n: N; }\n"
        "fn main() { let a = N.new; let p = Pair { n: a }; let q = p; put(p.n.v); }\n",
        false, "copying an owning record moves it");

    ownership_case(
        "class N { v: int; }\n"
        "class H { p: *int; }\n"
        "fn main() { let n = N.new; let q = &n.v; let h = H.new; h.p = q; }\n",
        false, "a borrow stored in a field escapes its owner");

    ownership_case(
        "class N { v: int; }\n"
        "record Wrap { p: *int; }\n"
        "class H { w: Wrap; }\n"
        "fn main() { let n = N.new; let h = H.new; h.w = Wrap { p: &n.v }; }\n",
        false, "a borrow nested in a stored record escapes");

    ownership_case(
        "class N { v: int; }\n"
        "class H { p: *int; }\n"
        "fn main() { let n = N.new; let h = H.new; unsafe { h.p = &n.v; } }\n",
        true, "unsafe suspends the borrow-escape check");

    ownership_case(
        "class N { v: int; }\n"
        "fn main() { let n = N.new; let q = &n.v; *q = 3; put(n.v); }\n",
        true, "a borrow used locally is accepted");

    ownership_case(
        "class N { v: int; }\n"
        "fn main() { let a = N.new; let w = weak(a); a = N.new; put(strong(w).v); }\n",
        true, "weak references are not owners");

    ownership_case(
        "class N { v: int; }\n"
        "fn main() { let a = N.new; while (a.v < 3) { let b = a; } put(a.v); }\n",
        false, "a move inside a loop leaves the value maybe-moved");

    if (failures != 0) {
        fprintf(stderr, "%d ownership test(s) failed\n", failures);
        return 1;
    }
    printf("ownership tests passed\n");
    return 0;
}
