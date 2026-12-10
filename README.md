![logo](logo.png)
# Terra - a Tesseract dialect and compiler
a fork based on https://github.com/TheTesseractProject/tract

> *Terra* is a dialect of the Tesseract language and a compiler for it.
> Some parts may not comply with Tesseract standards yet.

> [!WARNING]
> This project is currently under active development. Features and documentation may change frequently. At the moment the language is not ready for full-fledged work, it is a prototype.

```tesseract
class TesseractClass {
    a: int;
    b: str;

    fn hi() {
        put("Hello there!");
    }
}

let instance = TesseractClass.new;
instance.hi();
```

```txt
output:
Hello there!
```


## 🚀 Features

- **Fast Compilation**: Optimized for speed and efficiency
- **Cross-platform C99 output**: Linux, macOS, and Windows
- **Modern C**: Written in C23 with best practices
- **Error Handling**: Comprehensive error reporting

## 🗺️ Mini roadmap

> Terra is a prototype; the language and generated output may change. The
> project restarted its versioning at **0.1**, so all earlier work is now
> numbered as the 0.0.x series. Current stage:
> **0.1 — standard library and safe runtime (complete)**. Next: 0.2.

Preferred syntax uses explicit `class` and `fn` declarations, `->` for
function return types, and conditions without mandatory parentheses. The
older class shorthand, `:` return types, and parenthesized conditions still
parse for compatibility. Semicolons are required in `.t` files; `.tf` files
(the future dialect) also accept a newline as the statement terminator.
In `--safe` builds, raw pointer operations, native C calls, and inline assembly
must appear inside an explicit `unsafe { ... }` block. These blocks mark code
that the compiler cannot prove safe; they do not add runtime checks. A function
or method containing an unsafe block also requires its callers to call it from
an `unsafe` block.
Slices derived from raw pointers, FFI calls, or unsafe functions also remain
inside the unsafe boundary when they are indexed, sliced, or passed onward.
Use `secure_zero(bytes)` for a `slice[u8]` when secret bytes must be erased;
the generated runtime uses volatile stores and a compiler memory barrier
([example](examples/memory/secure_zero.t)).

Heap objects are reference counted (`weak(x)`, `strong(w)` and `collect()` are
builtins) and a process-lifetime arena plus automatic cycle collection reclaims
what is left; see [MEMORY_MODEL.md](MEMORY_MODEL.md).

```tesseract
fn max(a: int, b: int) -> int {
    if a > b {
        return a;
    } else {
        return b;
    }
}
```

| Version | Milestone | Status |
|---------|-----------|--------|
| 0.0.1 | Lexer, parser, sema, first C99 codegen | ✅ |
| 0.0.2 | Diagnostics and test foundation | ✅ |
| 0.0.3 | Production C99 backend, modular engine | ✅ |
| 0.0.4 | Native C interop (`import`, `extern fn`, `link`, `--compile`), `fn main`, `for` loops, systems types: arrays, slices, pointers, C-layout `struct`/`union`, `asm` | ✅ |
| 0.1 | Standard library: string methods, validated `math`, `--safe` arithmetic/indexing, binary/hex literals, split/join, checked parsing | ✅ complete |
| 0.2 | Broader standard library, collections, and package manager | 🏗️ next |
| 0.3 | Concurrency and parallelism | 🔵 planned |
| 0.4 | Advanced type system | 🔵 planned |
| 0.5 | Tooling: LSP, formatter, debugger | 🔵 planned |
| 1.0 | Stability and production readiness | 🔵 planned |
| 2.0 | Ecosystem: ML, edge and quantum experiments | 🔮 future |

What works now: `put`/`print`/`len`/`str`/`int`/`float`/`assert`/`input`,
`parallel for`/`parallel {}` (OpenMP), `atomic[T]`, `channel[T]`,
`spawn`/`wait`, `async`/`await`, and the reference-counting builtins
`weak`/`strong`/`collect`,
Python-style string methods (including `split` and `join`), checked string
parsing via `int_from_str`/`float_from_str`, native interop via
`import "header.h"` with
automatic prototype parsing (functions become callable without `extern fn`,
see [auto_import.t](examples/interop/auto_import.t), [c_import.t](examples/interop/c_import.t)
and [c_file.t](examples/interop/c_file.t)), and freestanding objects via
`--freestanding`.
File-based Tesseract module imports remain unsupported; executable builds are
POSIX-only, while C source generation works on all supported platforms.

Small scoped tasks: [road.txt](road.txt) · full plan: [ROADMAP.md](ROADMAP.md).

Examples are grouped by task: `basics/`, `types/`, `stdlib/`, `memory/`,
`safety/`, `interop/`, `apps/`, the `future/` dialect (`.tf`) and the numbered
`tutorial/` lessons.

## 📋 Requirements

### Build Dependencies
- **CMake** 3.16 or higher
- **C Compiler**: Clang 18 or higher (recommended) or GCC 15 or higher
- **Build System**: Ninja (recommended) or Make

### Runtime Dependencies
- **POSIX system** for `--compile` (C source generation works everywhere)
- **Math library** (linked automatically)

## 🛠️ Building

### Quick Start (Recommended)
```bash
# Clone the repository
git clone https://github.com/nazar-ponomarenko-dots/Terra
cd Terra
```

```bash
# Build with Clang and Ninja (recommended)
export CC=clang && export CXX=clang++
cmake -S . -B build -G Ninja
cmake --build build
```

```bash
# Build with GCC
export CC=gcc && export CXX=g++
cmake -S . -B build -G Ninja
cmake --build build
```

```bash
# Run the application
./bin/terra --help
```

### Clean Build
```bash
rm -rf bin/ build/
```

## 🎯 Usage

### Basic Commands

```bash
# Show help
./bin/terra --help

# Show version
./bin/terra --version

# Translate a file to C (writes ./output by default)
./bin/terra input.tt

# Translate with a custom output path
./bin/terra input.tt -o output.c

# Only parse and type-check
./bin/terra --check input.tt

# Write the generated C to stdout
./bin/terra input.tt --stdout

```

> Terra emits standard C99 source that builds with GCC or Clang, e.g.
> `cc output.c -o program`. Inline assembly (`asm(...)`) additionally requires
> GNU assembler syntax.

### Command Line Options

| Option | Long Option | Description |
|--------|-------------|-------------|
| `-h` | `--help` | Show help information |
| `-v`, `-V` | `--version` | Show version and build information |
| `-b` | `--build` | Compile the specified file (path may also be positional) |
| `-o` | `--output` | Output path; `-` means stdout (`--output=path` also works) |
| `-c` | `--check` | Parse and type-check only, do not generate C |
| | `--stdout` | Write generated C to standard output |
| | `--compile` | Compile generated C into an executable |
| | `--cc <path>` | Select compiler for `--compile` |
| | `--target <triple>` | Cross-compile with the selected C compiler (needs a sysroot) |
| | `--freestanding` | Emit a freestanding relocatable object (`.o`) |
| | `--safe` | Check integer arithmetic and known sequence bounds; raw pointers, C FFI, and `asm` remain unchecked |
| | `--verify` | Run the static interval analysis and report operations that can only fail (out-of-bounds index, division by zero, shift count, guaranteed integer overflow) |
| | `--strict-ownership` | Check affine ownership: a class value has one owner, assignment moves it, and use after move is an error |
| | `--fix` | Apply the first suggested source fix and exit |
| | `--explain <code>` | Print a longer explanation for a diagnostic code (for example `--explain E1001`) |
| | `--json` | Emit diagnostics as machine-readable JSON on stderr |
| | `--deny-warnings` | Treat warnings as errors |
| | `--no-warnings` | Silence warnings |
| | `--deny <lints>` | Promote the listed lints to errors (comma-separated) |
| | `--allow <lints>` | Silence the listed lints (comma-separated) |
| | `--why` | Explain each diagnostic in full: what happened, why, and what to do |
| | `--cflags <flags>` | Extra flags for the C compiler; its `-I` paths also guide the C header scanner |
| `-q` | `--quiet` | Suppress progress messages |
| | `--` | Treat all following arguments as paths |

### Supported File Extensions

- `.tt` - Tesseract source files
- `.tf` - Tesseract Future source files (the minimalist Terra dialect)
- `.tes` - Tesseract source files (alternative)
- `.t` - Tesseract source files (alternative)

## 🧪 Development

### Testing

```bash
cmake --build build
ctest --test-dir build --output-on-failure   # everything
ctest --test-dir build -L unit               # lexer, parser, sema, codegen, ownership
ctest --test-dir build -L integration        # e2e examples, CLI, robustness, freestanding
```

Sanitizer builds are one option away (pick one):

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer
cmake -S . -B build-asan -G Ninja -DTERRA_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
# ThreadSanitizer
cmake -S . -B build-tsan -G Ninja -DTERRA_SANITIZE_THREAD=ON -DCMAKE_BUILD_TYPE=Debug
# MemorySanitizer
cmake -S . -B build-msan -G Ninja -DTERRA_SANITIZE_MEMORY=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan && ctest --test-dir build-asan --output-on-failure
```

Static analysis uses the project profile in `.clang-tidy`:

```bash
cmake -S . -B build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
clang-tidy -p build $(find src -name '*.c')
scan-build --status-bugs ninja -C build
```

`-DTERRA_STRICT_WARNINGS=ON` adds a curated warning set on top of
`-Wall -Wextra -Wpedantic` (shadowing, format checking, prototypes, casts,
VLAs, implicit fallthrough, and null dereference on Clang).

The e2e suite compiles every example in normal, `--safe`, `--verify` and
`--strict-ownership` modes, and a subset also runs the generated C under
ASan+UBSan+LSan.

### Code Style

This project follows these coding standards:
- **C23 Standard** compliance
- **4-space indentation** (no tabs)
- **Snake_case** for functions and variables
- **UPPER_CASE** for constants and macros
- **Comprehensive error handling**
- **Memory safety** practices

## 🤝 Contributing

1. Fork the repository
2. Create a feature branch (`git checkout -b feature/amazing-feature`)
3. Commit your changes (`git commit -m 'Add amazing feature'`)
4. Push to the branch (`git push origin feature/amazing-feature`)
5. Open a Pull Request

### Development Guidelines

- Follow the existing code style
- Add error handling for all new functions
- Include appropriate documentation
- Test on multiple platforms if possible

## 📄 License

This project is licensed under the terms specified in the [LICENSE](LICENSE) file.

## 🙏 Acknowledgments

- Made with ❤️ by Contributors
- Inspired by the mathematical beauty of 4D tesseracts
- Built with modern C development practices

## 📞 Support

If you encounter any issues or have questions:

1. Check the [Issues](https://github.com/nazar-ponomarenko-dots/Terra/issues) page
2. Create a new issue with detailed information
3. Include your system information and error messages

---

**Terra** - Where mathematics meets performance! 🚀
