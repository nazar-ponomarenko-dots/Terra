// Lesson 08: the safety ladder.
//
// The same file builds normally and with --safe. --safe adds runtime checks
// around arithmetic and indexing; --verify can prove some checks statically;
// `unsafe { }` is the explicit boundary where you take responsibility.

fn main() {
    let values: array[int, 3] = [10, 20, 30];
    for i in 0..3 {
        put(values[i]);
    }

    let secret: array[u8, 4] = [1, 2, 3, 4];
    secure_zero(secret[0:]);
    unsafe {
        let p: *u8 = &secret[0];
        put(*p);
    }

    put("tutorial 08 passed");
}
