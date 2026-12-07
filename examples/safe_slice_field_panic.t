/* --safe must bounds-check slices stored in class fields. */
class Holder {
    data: slice[int];
}

let a = [1, 2, 3];
let h = Holder.new;
h.data = a[0:2];
let i = 9;
put(h.data[i]);
