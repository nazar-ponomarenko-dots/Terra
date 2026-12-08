// Lesson 01: values and arithmetic.
//
// Every value has a type. `count` is an int, `price` is a float (64-bit,
// like Python's float), `name` is a string. Integer division truncates.

fn main() {
    let count = 3;
    let price: float = 2.5;
    let name = "Terra";

    put(f"{name}: {count} x {price} = {float(count) * price}");
    put(7 / 2);   // integer division
    put(7 % 2);   // remainder
    put(7.0 / 2.0);

    put(r"raw: C:\temp\new");   // no escape processing
    let later: int;            // declared now, assigned later
    later = 42;
    put(later);

    put("tutorial 01 passed");
}
