/* Cycle collector coverage: unreachable cycles are reclaimed, cycles reachable
 * from a live object (directly or through a field) are not. */
class Node {
    peer: Node;
}

class Holder {
    node: Node;
}

fn main() {
    /* Unreachable self-cycle. */
    let a = Node.new;
    a.peer = a;
    let wa = weak(a);
    a = null;
    collect();
    let sa = strong(wa);
    assert(sa == null);

    /* Cycle kept alive by a field of a live holder. */
    let h = Holder.new;
    let n = Node.new;
    n.peer = n;
    h.node = n;
    n = null;
    collect();
    let wn = weak(h.node);
    let sn = strong(wn);
    assert(sn != null);
    sn = null;

    /* Dropping the holder's field makes the cycle unreachable. */
    h.node = null;
    collect();
    let sn2 = strong(wn);
    assert(sn2 == null);

    /* Three-node cycle with an external alias stays alive, then goes. */
    let x = Node.new;
    let y = Node.new;
    let z = Node.new;
    x.peer = y;
    y.peer = z;
    z.peer = x;
    let wk = weak(x);
    let keep = x;
    x = null;
    y = null;
    z = null;
    collect();
    assert(keep != null);
    let sk = strong(wk);
    assert(sk != null);
    sk = null;
    keep = null;
    collect();
    let sk2 = strong(wk);
    assert(sk2 == null);

    put("cycles ok");
}
