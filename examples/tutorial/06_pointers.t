// Lesson 06: pointers and unsafe.
//
// `*T` is a pointer to T, `&x` is the address of x, `*p` reads or writes the
// pointed-to value. Raw pointer work must sit inside `unsafe { }` in --safe.

fn main() {
    let value = 41;
    put(value);

    unsafe {
        let p: *int = &value;
        *p += 1;
    }

    put(value);
    put("tutorial 06 passed");
}
