/* Escape analysis: objects that never leave their block live in a stack
 * slot, while an object stored into a field stays on the heap. */
class Point {
    x: int;
    y: int;
}

class Holder {
    p: Point;
}

fn main() {
    let p = Point.new;
    p.x = 3;
    p.y = 4;
    put(p.x + p.y);

    let h = Holder.new;
    let q = Point.new;
    q.x = 5;
    h.p = q;
    put(h.p.x);

    put("stack ok");
}
