/* Regression coverage for class-returning calls, slice fields, string
 * arrays, fixed-size array parameters, and binary array lengths. */
class Node {
    val: int;
    fn get() -> Node {
        return Node.new;
    }
}

class S {
    data: slice[int];
}

fn make(v: int) -> Node {
    let n = Node.new;
    n.val = v;
    return n;
}

fn sum(xs: array[int, 3]) -> int {
    return xs[0] + xs[1] + xs[2];
}

fn main() {
    let a = [1, 2, 3];
    let view = S.new;
    view.data = a[0:2];

    let n = make(40);
    let m = n.get();
    m.val = 2;

    let words = ["ab", "cd"];
    let digits: array[int, 0b11] = [7, 8, 9];

    put(sum(digits) + len(view.data) + n.val + m.val + len(words));
}
