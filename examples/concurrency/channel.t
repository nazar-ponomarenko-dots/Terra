fn producer(ch: channel[int]) {
    for i in 0..100 {
        ch.send(i);
    }
}
fn main() {
    let ch: channel[int];
    let t = spawn(producer, ch);
    let sum = 0;
    for i in 0..100 {
        sum += ch.recv();
    }
    wait(t);
    put(sum);
}
