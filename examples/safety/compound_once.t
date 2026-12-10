class C { n: int; }
fn bump(c: C) -> int {
    c.n += 1;
    return 0;
}
fn main() {
    let a = [10, 20, 30];
    let c = C.new;
    a[bump(c)] += 5;
    put(a[0] * 10 + c.n);
}
