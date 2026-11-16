// Successful string-to-number conversions with the int() and float()
// builtins; the converted values round-trip back through str().
let count = int("42");
let ratio = float("3.25");

assert(count == 42);
assert(ratio == 3.25);

put(count);
put(ratio);
put(str(count) + ":" + str(ratio));
