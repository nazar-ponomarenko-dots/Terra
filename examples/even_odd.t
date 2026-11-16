fn classify(n: int) {
    if (n % 2 == 0) {
        put("Even");
    } else {
        put("Odd");
    }
}

fn main() {
    classify(2);
    classify(7);
    classify(10);
    classify(13);
}
