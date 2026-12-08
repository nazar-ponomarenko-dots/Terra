// Lesson 05: arrays and slices.
//
// `array[T, N]` is a fixed-size array. A slice is a view `{pointer, length}`
// into existing storage: `fixed[1:3]` does not copy the elements.

fn sum(xs: slice[int]) -> int {
    total = 0;
    for x in xs {
        total += x;
    }
    return total;
}

fn main() {
    let fixed: array[int, 4] = [1, 2, 3, 4];

    put(len(fixed));
    put(fixed[2]);

    let view: slice[int] = fixed[1:3];
    put(len(view));
    put(sum(fixed[0:]));

    put("tutorial 05 passed");
}
