/* --safe must reject negation of INT64_MIN. */
let x = -9223372036854775807 - 1;
put(-x);
