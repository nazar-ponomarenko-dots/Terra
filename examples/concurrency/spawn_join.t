class Counter { value: atomic[int]; }
fn worker(c: Counter, times: int) {
    for i in 0..times {
        c.value.fetch_add(1);
    }
}
fn main() {
    let c = Counter.new;
    c.value.store(0);
    let t1 = spawn(worker, c, 500);
    let t2 = spawn(worker, c, 500);
    wait(t1);
    wait(t2);
    put(c.value.load());
}
