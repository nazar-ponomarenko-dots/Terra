// Lesson 04: data.
//
// `record` is a value type: copying it copies the data. `class` is a
// reference type: `Counter.new` allocates one object and `self` points at it.

record Point {
    x: int;
    y: int;
}

class Counter {
    value: int;

    fn init(start: int) {
        self.value = start;
    }

    fn bump() -> int {
        self.value += 1;
        return self.value;
    }
}

fn main() {
    let p = Point { x: 2, y: 3 };
    put(p.x + p.y);

    let c = Counter.init(10);
    c.bump();
    put(c.bump());

    put("tutorial 04 passed");
}
