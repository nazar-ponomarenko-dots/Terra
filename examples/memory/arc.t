/* Reference counting: a weak reference observes finalization, and the cycle
 * collector reclaims an unreachable cycle that plain counting cannot. */
class Node {
    peer: Node;
}

fn main() {
    let a = Node.new;
    let b = Node.new;
    a.peer = b;
    b.peer = a;
    let w = weak(a);
    a = null;
    b = null;
    collect();
    let s = strong(w);
    let alive = s != null;
    if (alive) {
        put("arc leaked");
    } else {
        put("arc ok");
    }
}
