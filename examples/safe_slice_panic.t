/* --safe must validate slice start/end against the source length. */
let a = [1, 2, 3];
let i = 9;
let s = a[0:i];
put(len(s));
