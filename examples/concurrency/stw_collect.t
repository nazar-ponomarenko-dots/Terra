class Shared { value: atomic[int]; }
fn worker(s: Shared) {
    let i = 0;
    while (i < 200000) {
        s.value.fetch_add(1);
        i += 1;
    }
}
fn main() {
    let s = Shared.new;
    s.value.store(0);
    let t = spawn(worker, s);
    let rounds = 0;
    while (rounds < 200) {
        collect();
        rounds += 1;
    }
    wait(t);
    put(s.value.load());
}
