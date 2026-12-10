/* One class object shared between threads: retain and release must be
 * atomic, or the reference count races. Run it under ThreadSanitizer to
 * check the runtime (see the e2e TSan test). */
class Node {
    val: int;
}

fn main() {
    let shared = Node.new;
    shared.val = 1;
    unsafe {
        parallel for i in 0..4 {
            let n = strong(weak(shared));
            assert(n != null);
        }
    }
    put(shared.val);
}
