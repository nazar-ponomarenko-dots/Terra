class Node { val: int; }
class Holder {
    fixed: array[Node, 2];
}
fn main() {
    let n = Node.new;
    n.val = 3;
    let w = weak(n);
    let h = Holder.new;
    h.fixed[0] = n;
    n = null;
    collect();
    let alive = strong(w) != null;
    assert(alive);
    h = null;
    collect();
    let gone = strong(w) == null;
    assert(gone);
    put("containers ok");
}
