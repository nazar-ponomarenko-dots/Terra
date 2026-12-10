/* Terra Future (.tf): the minimalist profile of the same language. Newlines
 * terminate statements, so no trailing semicolons are needed. */
Point {
    x: int
    y: int
}

add(a: int,
    b: int) -> int {
    return a + b
}

main() {
    p: Point = Point.new
    p.x = 1
    p.y = 2
    total: int = add(p.x, p.y)
    put(total)
}
