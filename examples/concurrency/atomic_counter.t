fn main() {
    let guard: atomic[int];
    guard.store(0);
    let expected = 0;
    assert(guard.compare_exchange(expected, 1));
    assert(guard.load() == 1);

    let total: atomic[int];
    total.store(0);
    unsafe {
        parallel for i in 0..1000 {
            total.fetch_add(1);
        }
    }
    put(total.load());
}
