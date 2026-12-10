/* Classes, methods and records in the future dialect. */
Counter {
    value: int

    fn increment() -> int {
        self.value += 1
        return self.value
    }
}

record Pair {
    left: int
    right: int
}

main() {
    c: Counter = Counter.new
    c.increment()
    c.increment()
    p: Pair = Pair { left: c.value, right: 2 }
    put(p.left + p.right)
}
