/* Functions and recursion in the future dialect. */
fact(n: int) -> int {
    if n <= 1 {
        return 1
    }
    return n * fact(n - 1)
}

main() {
    put(fact(5))
}
