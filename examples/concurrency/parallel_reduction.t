fn main() {
    let total = 0;
    unsafe {
        parallel for i in 0..1000 reduction(+: total) {
            total += i;
        }
    }
    put(total);
}
