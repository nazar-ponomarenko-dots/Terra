/* Recursion is bounded by the runtime depth guard, so ordinary recursive
 * functions work while runaway recursion panics instead of crashing (see
 * stack_depth_panic.t). */
fn fact(n: int) -> int {
    if (n <= 1) {
        return 1;
    }
    return n * fact(n - 1);
}

fn fib(n: int) -> int {
    if (n < 2) {
        return n;
    }
    return fib(n - 1) + fib(n - 2);
}

fn main() {
    put(fact(10));
    put(fib(10));
}
