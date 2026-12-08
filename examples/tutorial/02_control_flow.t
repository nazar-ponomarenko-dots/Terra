// Lesson 02: control flow.
//
// if/else, while, for over a range, for over a collection, and match.
// Conditions are boolean; parentheses around them are optional.

fn main() {
    let n = 5;
    if (n % 2 == 0) {
        put("even");
    } else {
        put("odd");
    }

    let i = 0;
    while (i < 3) {
        put(f"while {i}");
        i += 1;
    }

    for k in 0..3 {
        put(f"range {k}");
    }

    let words = ["a", "b"];
    for word in words {
        put(f"item {word}");
    }

    let parity = if (n % 2 == 0) { "even" } else { "odd" };
    put(parity);

    for ch in "ab" {
        put(f"char {ch}");
    }

    put(match n {
        case 0 => "zero",
        case 5 => "five",
        else => "many",
    });

    put("tutorial 02 passed");
}
