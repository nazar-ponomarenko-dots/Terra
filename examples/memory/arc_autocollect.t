class Node { peer: Node; }
fn main() {
    let a = Node.new;
    let b = Node.new;
    a.peer = b;
    b.peer = a;
    let w = weak(a);
    a = null;
    b = null;
    let i = 0;
    while (i < 200) {
        let x = Node.new;
        let y = Node.new;
        x.peer = y;
        y.peer = x;
        i += 1;
    }
    let s = strong(w);
    assert(s == null);
    put("auto collect ok");
}
