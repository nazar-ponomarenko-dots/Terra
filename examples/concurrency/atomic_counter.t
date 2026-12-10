fn main() {
    let total: atomic[int];
    total.store(0);
    unsafe {
        parallel for i in 0..1000 {
            total.fetch_add(1);
        }
    }
    put(total.load());
}
