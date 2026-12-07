// A class may hold a reference to another class declared later, and methods
// may be called before their definition appears in the generated C.
class Holder {
    box: Box;

    fn init(b: Box) {
        self.box = b;
    }

    fn reveal() {
        put("Value: ");
        put(self.box.value);
        put("Doubled: ");
        put(self.box.doubled);
    }
}

class Box {
    value: int;

    fn init(v: int) {
        self.value = v;
    }

    fn doubled() -> int {
        return self.value * 2;
    }
}

let b = Box.init(21);
let h = Holder.init(b);
h.reveal;
