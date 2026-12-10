fn main() {
    let total: atomic[int];
    total.store(0);
    unsafe {
        parallel {
            { total.fetch_add(10); }
            { total.fetch_add(20); }
            { total.fetch_add(30); }
        }
    }
    put(total.load());
}
