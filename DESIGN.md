# Terra Design Direction

Terra aims for source code that is easy to scan, safe by default, and useful
for general application development. These are design goals, not claims about
the current prototype.

## Purpose

Terra is a readable systems language: C's reach, Python's ease, Rust's and
Zig's honesty about safety, with fewer concepts to learn.

It is for:

- beginners learning systems programming without starting from C's footguns;
- Python users who need native calls, real memory or a compiled binary
  without Rust's ownership wall;
- teachers who want safety to be visible and explainable;
- anyone writing small native tools that touch libc or a C library;
- people who simply want a language that reads well.

Why it exists: Python is easy but not systems-level, C is systems-level but
unsafe and legacy-heavy, Rust and Zig are both but demand a lot up front.
Terra takes C's capabilities, Python's ergonomics and Rust/Zig's honesty,
while keeping the number of mandatory concepts low. Safety is a checked
subset (`--safe`, `--verify`, explicit `unsafe`), not a type-system proof
burden. It is also meant to teach: the concepts it shows transfer to C, Rust
and Go.

What Terra does not try to be: a replacement for C++ or Rust in large
projects, a compiler-speed benchmark, or an ecosystem in its first years.
The niche is narrow and honest: the first systems language you can stay with.

## Readability

- Prefer explicit declarations: `class`, `fn`, and `let`.
- Use `->` for a function return type. Parentheses around `if` and `while`
  conditions are the preferred spelling; the bare form keeps parsing.
- Keep one conventional spelling for each operation. Older spellings remain
  accepted while the language is experimental, but new examples should use the
  preferred form.
- Keep blocks explicit with braces. Semicolons terminate statements; in the
  future dialect (`.tf`) a newline terminates them too, Go-style. The full
  dialect keeps requiring the semicolon.

Preferred example:

```tesseract
class Counter {
    value: i32;

    fn increment() -> i32 {
        self.value = self.value + 1;
        return self.value;
    }
}

fn main() {
    let counter = Counter.new;
    if counter.value == 0 {
        put(counter.increment());
    }
}
```

## Teaching

Terra should also be a good first systems language: a textbook that teaches
C-level ideas without C's ceremony, and a language a learner can keep using
after the lesson. The goal is progressive disclosure - each stage adds one
concept while everything learned earlier keeps working:

| Stage | Concepts | C idea it teaches |
|---|---|---|
| 1 | values, `put`, arithmetic | expressions and types |
| 2 | `if`, `while`, `for`, `match` | control flow |
| 3 | `fn`, parameters, returns | functions and the stack |
| 4 | `record`, `class`, `self` | data and methods |
| 5 | `array[T, N]`, `slice[T]`, `len` | arrays, length, decay to pointers |
| 6 | `*T`, `&x`, `null`, `unsafe` | pointers and addressing |
| 7 | `import "stdio.h"`, `extern fn`, `link` | linking and the C ABI |
| 8 | `--safe`, `--verify`, `--json` | debugging and tooling |

The numbered lessons in `examples/tutorial/` follow this ladder and are part
of the test suite, so they cannot rot. A feature earns its place only if it
either teaches a concept or makes a real program possible; a teaching
language that cannot do real work is a toy.

## Safety

Safety must come from enforceable language and compiler guarantees, not from
labels such as “safe” or assumptions about parsing. The intended order is:

1. Make generated code evaluate each source expression exactly once and avoid
   undefined behavior in arithmetic, conversions, indexing, and layout.
2. Define initialization, value ownership, and lifetimes before adding managed
   collections or concurrency. Terra now has reference counting with weak
   references, an automatic cycle collector and an optional affine ownership
   checker; the complete ownership model is still being finished
   ([MEMORY_MODEL.md](MEMORY_MODEL.md)).
3. Keep native C calls, raw pointers, and inline assembly as explicit unsafe
   boundaries with documented obligations. In `--safe` mode, these operations
   must be placed in an `unsafe { ... }` block, and callers of functions or
   methods that contain such blocks must also opt into `unsafe`.
4. Make recoverable failures explicit in types; keep fatal panics distinct.
5. Verify these properties across compilers and targets with automated builds,
   sanitizers, and generated-code checks.

The current `--safe` option checks selected integer operations and sequence
indices. It does not provide complete memory safety: unsafe blocks, lifetime
errors, and all generated-code undefined behavior are not yet covered. C
interoperation and freestanding output remain target-specific escape hatches.

The chosen direction for closing the memory-safety gap is documented in
[MEMORY_MODEL.md](MEMORY_MODEL.md): automatic reference counting for shared
heap objects with deterministic destruction, weak references for cycles, an
optional cycle collector, escape/lifetime analysis, and an optional strict
ownership mode. The goal is the simplicity of a garbage-collected language
with the guarantees that matter from Rust, without mandatory annotations.

## Current implementation shape

The prototype uses a lexer and parser to build an AST, a semantic analysis
pass, then a C code generator. It is not yet a verified IR pipeline. The
compiler is written in C, and generated programs use C99-compatible code plus
platform-specific runtime or toolchain features where needed.

Terra is not yet suitable for writing arbitrary software without relying on C
or the host platform: Tesseract module imports, a complete standard library,
managed collections, package management, and a complete ownership model are
still missing. Roadmap priorities should close these foundational gaps before
promising production readiness.
