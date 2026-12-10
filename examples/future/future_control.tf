/* Control flow: if/else, while and a range loop, all without semicolons. */
main() {
    total = 0
    for i in 0..4 {
        total += i
    }
    if total == 6 {
        put("control ok")
    } else {
        put("control bad")
    }
    n = 0
    while n < 3 {
        n += 1
    }
    put(n)
}
