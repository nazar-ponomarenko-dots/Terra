fn producer(ch: channel[int]) {
    for i in 0..100 {
        ch.send(i);
    }
    ch.close();
}
fn main() {
    let ch: channel[int] = channel(2); /* bounded: senders block when full */
    let t = spawn(producer, ch);
    let sum = 0;
    for i in 0..100 {
        sum += ch.recv();
    }
    wait(t);
    put(sum);
}
