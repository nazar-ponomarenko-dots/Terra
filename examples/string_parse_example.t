// Parse numbers out of strings: whole strings and substrings produced by
// substr(), converted with the int() and float() builtins.
let count_text = "123";
let count = int(count_text);
put(count);

let ratio_text = "3.5";
let ratio = float(ratio_text);
put(ratio);

let label = "port:8080";
let port_text = label.substr(5, 9);
put(port_text);

let port = int(port_text);
assert(port == 8080);
put(port);
