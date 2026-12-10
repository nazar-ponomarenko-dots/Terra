/* Async functions run as tasks on threads; `await` waits for one and yields
 * its result. A task handle is a value: awaiting it consumes it, and awaiting
 * it twice panics. `async fn` without a return type is awaited as a statement. */
async fn compute(n: int) -> int {
    let total = 0;
    for i in 0..n {
        total += i;
    }
    return total;
}

async fn announce(what: str) {
    put(what);
}

fn main() {
    let t1 = compute(10);
    let t2 = compute(100);
    let a = await t1;
    let b = await t2;
    put(a + b);
    await announce("done");
}
