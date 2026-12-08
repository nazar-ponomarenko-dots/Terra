// Lesson 03: functions.
//
// Functions declare parameter and return types explicitly. `main` is just a
// function with a special name.

fn add(a: int, b: int) -> int {
    return a + b;
}

fn clamp(value: int, low: int, high: int) -> int {
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

fn main() {
    put(add(2, 3));
    put(clamp(12, 0, 10));
    put("tutorial 03 passed");
}
