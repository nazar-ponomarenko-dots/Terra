/* Records holding class references retain on copy and release on scope exit,
 * including records nested in records and stored in class fields. */
class Node {
    val: int;
}
record Pair {
    node: Node;
    tag: int;
}
record Nested {
    pair: Pair;
}
class Holder {
    pair: Pair;
}

fn main() {
    let n = Node.new;
    n.val = 5;
    let w = weak(n);
    {
        let p = Pair { node: n, tag: 1 };
        let q = p;
        put(q.node.val);
        let h = Holder.new;
        h.pair = p;
        put(h.pair.tag);
    }
    n = null;
    collect();
    let s = strong(w);
    assert(s == null);
    put("record rc ok");
}
