// A tour of the agreed syntax: classes, records, arrays, pointers, ranges,
// foreach, match, f-strings and unsafe functions.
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
        self.value = self.value + 1;
        return self.value;
    }
}

fn describe(n: int) -> str {
    return match n {
        case 0 => "zero",
        case 1 => "one",
        else => "many",
    };
}

unsafe fn read(p: *int) -> int {
    return *p;
}

fn main() {
    let counter = Counter.init(10);
    counter.bump();
    put(f"counter = {counter.value}");

    let numbers: array[int, 4] = [1, 2, 3, 4];
    total = 0;
    for n in numbers {
        total = total + n;
    }
    for i in 0..=3 {
        total = total + i;
    }
    put(f"total = {total}");

    for n in 0..3 {
        put(describe(n));
    }

    let p = Point { x: 7, y: 8 };
    unsafe {
        put(read(&p.x));
    }
    put("tour done");
}
