/* Runaway recursion must be a diagnostic, not a segmentation fault. The
 * condition is runtime-dependent so the C compiler cannot reject the function
 * as trivially infinite; the depth guard stops it first. */
fn down(n: int) -> int {
    if (n > 1000000) {
        return 0;
    }
    return down(n + 1) + 1;
}

fn main() {
    put(down(0));
}
