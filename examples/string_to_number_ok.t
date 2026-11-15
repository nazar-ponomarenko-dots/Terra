// Test string to number conversion with error reporting
let valid_num = "42".int();
put(valid_num);

let pi_str = "3.14";
let pi = pi_str.float();
put(pi);

// Note: Currently int(float(str)) uses silent-zero behavior
// The new ok functions return (value, bool) for explicit error checking
// This example shows the current implementation

let result = "invalid".int();
put(result);  // Returns 0 on invalid input silently
