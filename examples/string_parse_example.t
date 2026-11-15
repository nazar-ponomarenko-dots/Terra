// Test examples for string formatting and number parsing with error reporting
// According to ROADMAP.md line 84-85

// String formatting - already implemented via .format(), .join(), .split()
let formatted = "value=%lld, rate=%.1f".format(42, 3.14);
put(formatted);

let parts = "a,b,c".split(",");
let joined = "|".join(parts);
put(joined);

// Number parsing with error reporting (NEW)
// The new int_from_str_ok and float_from_str_ok functions accept a bool pointer
// to report success/failure instead of silently returning 0

// Example usage pattern:
// bool ok;
// let value = int("42", &ok);  // if ok is false, value should be ignored
// let pi = float("3.14", &ok);

// For now, we demonstrate the basic silent-zero behavior which will be replaced
let num = "42".int();
put(num);
