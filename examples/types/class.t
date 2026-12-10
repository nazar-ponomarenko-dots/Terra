class TestClass {
    a: int;
    b: str;

    fn c() {
        put("Hello!");
    }

    fn show(prefix: str) {
        put(prefix);
        put(b);
    }
}

let t = TestClass.new;
t.b = "world";
t.c;
t.show("> ");
