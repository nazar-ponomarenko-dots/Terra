/* Reference counting: a weak reference stops observing a value once the
 * last owner is gone. */
class Node {
    peer: Node
}

main() {
    a: Node = Node.new
    w = weak(a)
    a = Node.new
    s = strong(w)
    if s == null {
        put("weak ok")
    } else {
        put("weak bad")
    }
}
