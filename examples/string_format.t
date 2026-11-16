// Build a formatted report string from text and numeric values using the
// supported string methods, str() conversion, concatenation and repeat().
let name = "Tesseract";
let version = 1;
let ratio = 0.25;

let line = "name=" + name + ", version=" + str(version) +
           ", ratio=" + str(ratio);
put(line);

let separator = "-".repeat(3);
let header = "[" + name.upper() + "]";
put(header + separator + "v" + str(version));

let padded = ">" + " " .repeat(4) + "<";
put(padded);
