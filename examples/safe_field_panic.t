/* --safe must bounds-check array fields, not just local arrays. */
struct Box {
    xs: array[int, 3];
}

let box = Box { xs: [1, 2, 3] };
let i = 9;
put(box.xs[i]);
