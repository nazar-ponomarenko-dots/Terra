// Test string formatting and number parsing with error reporting
// ROADMAP.md #84-85: String formatting (`format`, `join`, `split`) completed

let result = "value=%lld, rate=%.1f, text=%s".format(42, 3.14, "ok");
put(result);

let parts = "alpha,beta,gamma".split(",");
put(parts[0]);
put("|".join(parts));

let empty = "".split(",");
put(len(empty));
