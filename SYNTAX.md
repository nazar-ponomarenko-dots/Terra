# Terra Syntax

> **Status: design draft for the 0.2 syntax refactor.** This document records
> the syntax agreed during design review. It describes the *target* syntax,
> not everything the current compiler accepts. Still-supported old forms are
> listed in [Compatibility](#compatibility). When this document and the
> compiler disagree, the compiler is the prototype and this document is the
> plan.

## Design principles

1. **Readability first.** Every construct is judged by how quickly a beginner
   can read it. Cleverness that needs explanation loses to a boring form that
   reads itself.
2. **C power, Python ease.** The language should be able to do what C does
   (pointers, C ABI, inline assembly, freestanding output) while day-to-day
   code reads like Python.
3. **Explicit where it removes ambiguity, terse where the meaning is
   obvious.** `class Box`, `fn` on methods, `@math.sqrt`, `Box.new`,
   `unsafe { }` are explicit. `x = 5`, `for i in 0..n`, `int(s)`,
   `f"{name}"` are terse.
4. **One rule per concept.** Named parameters, fields and `let` annotations
   all use `name: type`. A method is a function, so it starts with `fn`.
5. **No C++ ceremony.** No `::`, no `<<` for I/O, no operator overloading
   disguised as a shift. `put(a, b, c)` is a function call.
6. **Precision on demand.** `x = 5` infers the type; `let x: int = 5` gives
   exact control when the program needs it.
7. **Familiar words.** `null`, `self`, `else if`, `//` comments are chosen
   because most readers already know them.
8. **Do not break existing programs during the prototype.** New forms are
   preferred; old forms keep parsing until the formatter and the language
   specification make removal safe.

## Dialects

The file extension selects a dialect profile. Both profiles share one
grammar, one type system and one code generator; only style diagnostics
differ:

| Extension | Dialect | Profile |
|---|---|---|
| `.t`, `.tes`, `.tt` | Terra | full syntax; explicit `let`, `fn`, `class` are the documented style |
| `.tf` | Terra future | the minimalist syntax is native; `let`, `fn`, `class` still parse but are warned about |

The future dialect (`Tesseract Future`) is for the shortest explicit form:

```t
Point {
    x: int
    y: int
}

add(a: int, b: int) -> int {
    return a + b
}

main() {
    p: Point = Point.new
    p.x = 1
    p.y = 2
    total: int = add(p.x, p.y)
    put(total)
}
```

In `.tf` files a newline ends a statement, so the semicolons can be dropped
(they stay optional). The rule is Go-style: a newline terminates the statement
when the last token is an identifier, literal, `)`, `]`, `}`, `return`, `break`
or `continue`, except inside `(...)` and `[...]`. Multi-line calls and
parameter lists therefore work unchanged, while a multi-line `{ ... }`
initializer still needs its commas, and `else` must stay on the same line as
the closing `}`.

Semantics never differ between dialects - a `.tf` program means exactly the
same as the equivalent `.t` program. `--deny-warnings` turns the style
warnings into errors, and `--no-warnings` silences them.

## Program shape

A program is a sequence of statements. Top-level statements are allowed, so
small scripts stay small:

```t
put("Hello, Tesseract!");
```

An explicit entry point is optional:

```t
fn main() {
    put("Hello, Tesseract!");
}
```

```t
fn main() -> int {
    // ...
    return 0;
}
```

- Statements end with `;`.
- `fn main()` is used when a program is an application; `fn main() -> int`
  is used when the exit code matters.
- Top-level script statements are kept for examples, tests and quick tools.

## Declarations and types

### Variables

```t
x = 5;              // declare, type inferred (default style)
let x = 5;          // explicit declaration, type inferred
let x: int = 5;     // explicit declaration, exact type
const LIMIT = 3;    // immutable binding
x = 6;              // assignment
```

`x = 5` is the everyday form. `let` exists for readers who want the
declaration to be visible at a glance, and `let x: T` exists when the exact
type matters (C ABI widths, slices, pointers, records). `const` declares a
name that cannot be reassigned; a top-level `const` must have a constant
initializer because it becomes a file-scope declaration.

### Types

```t
int            // default integer (64-bit)
float          // default floating point (64-bit, like Python)
f64            // explicit 64-bit float (== float)
f32            // 32-bit float (C `float`)
str            // string
bool           // boolean
i8  i16  i32  i64
u8  u16  u32  u64
c_int  c_uint  c_long  c_ulong  // C ABI widths, plus their friends
slice[i32]     // slice: pointer + length
atomic[i32]    // atomic integer cell (sequential consistency)
array[i32, 3]  // fixed-size array (normalized to i32[3] internally)
*i32           // pointer to i32
volatile i32   // volatile-qualified value
```

The C-style spellings `i32[3]` and `i32*` remain accepted for compatibility,
but new code uses the prefix/`array` forms.

### Functions

```t
fn add(a: int, b: int) -> int {
    return a + b;
}
```

- Parameters are `name: type`.
- The return type follows `->`.
- `-> void` may be omitted.
- External C functions use the same shape with `extern`:

```t
extern fn printf(format: str, ...) -> i32;
```

## Statements and control flow

### `if`

```t
if (n % 2 == 0) {
    put("Even");
} else if (n < 0) {
    put("Negative");
} else {
    put("Odd");
}
```

Parentheses around the condition are the preferred form. The unparenthesized
form `if n % 2 == 0 { ... }` keeps parsing.

`if` is also an expression (see [Ternary and if-expression](#ternary-and-if-expression)).

### `while`

```t
while (i < 10) {
    i = i + 1;
}
```

### `for`

```t
for i in 0..10 { }        // 0, 1, ..., 9
for i in 0..=n { }        // 0, 1, ..., n
for x in items { }       // iterate over an array, slice or string
```

- `..` is exclusive of the upper bound.
- `..=` is inclusive.
- The C-style header `for (init; cond; step) { }` remains accepted for
  compatibility.
- Iterating a string yields one-character strings, byte by byte.

### `async` and `await`

```t
async fn compute(n: int) -> int {
    return n * n;
}

fn main() {
    let task = compute(7);   // starts the task on a thread
    let value = await task;  // waits and yields the result
    put(value);
}
```

- `async fn` declares a task function; calling it starts the task and returns
  a handle.
- `await handle` waits for the task and evaluates to its result. For a
  function without a return type it is used as a statement
  (`await announce("done");`).
- Awaiting a task twice panics. `wait(handle)` is for `spawn` handles,
  `await` for tasks.
- Tasks run on real threads; there is no event-loop scheduler yet.

### `parallel for`

```t
parallel for i in 0..n {
    out[i] = work(i);
}

parallel for (i = 0; i < n; i += 1) {
    out[i] = work(i);
}

parallel for i in 0..n reduction(+: total) {
    total += i;
}
```

- Lowers to `#pragma omp parallel for` (guarded by `#ifdef _OPENMP`), so the
  program still builds and runs serially without `-fopenmp`.
- `terra --compile` adds `-fopenmp` automatically when the generated code uses
  it.
- The loop must be canonical for OpenMP: an integer induction variable, a
  loop-invariant bound and a constant step. `break` and `continue` are not
  allowed inside a parallel loop.
- Iterations run concurrently: writing the same variable from several
  iterations is a data race. Each iteration must touch its own data.
- In `--safe` a parallel loop is an unchecked boundary and must be inside
  `unsafe { ... }`.
- `reduction(+: total, count)` (operators `+ - * & | ^`) gives every thread a
  private copy and combines them at the end, so accumulation needs no atomic
  and no manual synchronization. The variables must be declared outside the
  loop and be numeric.
- `parallel { ... }` is a parallel region: every direct statement in the
  block is an OpenMP section (`#pragma omp parallel sections`) and runs
  concurrently. Sections run in the same function, so they share the
  surrounding variables; use `atomic[T]` or reductions for shared writes.
- `parallel` is contextual: it is only special directly before `for` or `{`,
  so it remains usable as an ordinary identifier.

```t
parallel {
    { read_and_process(0); }
    { read_and_process(1); }
}
```

### `match`

```t
let result = match op {
    case "+" => add(a, b),
    case "-" => sub(a, b),
    else => 0,
};
```

- `match` is an expression and can be assigned or returned.
- `case` introduces each arm; `=>` separates the pattern from the body.
- Arms are comma-separated.
- There is no fallthrough and no `break`.
- `else` is required unless the arms are exhaustive over an enum (once
  enums exist).

The current implementation lowers `match` to a chain of ternaries, so the
matched value is evaluated once per arm. Bind it to a variable first when it
has side effects.

### `break`, `continue`, `return`

```t
while (running) {
    if (done) { break; }
    if (skip) { continue; }
}
return value;
```

## Expressions

### Literals

```t
42
0xFF
0b1010
3.14
"text"
r"raw \ text"          // no escapes; ends at the next quote
f"interpolated {name}"
true
false
null
[1, 2, 3]
Point { x: 1, y: 2 }
```

### Operators

```t
!a  -a  ~a          // unary
a * b  a / b  a % b
a + b  a - b
a << b  a >> b
a & b
a ^ b
a | b
a == b  a != b  a < b  a <= b  a > b  a >= b
a && b  a || b
&x                  // address of
*p                  // dereference
a[i]                // index
a[start:end]        // slice
[0.0; 4]            // repeat literal: four zeros
x += 1;  x -= 1;  x *= 2;  x /= 2;  x %= 2;   // compound assignment
```

Compound assignment is part of the syntax. Semantics: the target is
evaluated **exactly once**, even when it is an index or member expression with
side effects (`a[next()] += 1` calls `next()` once). In `--safe` the operation
lowers to the checked arithmetic helpers, so overflow and division by zero
panic; `+=` on strings concatenates. In a `for` step (`for (...; ...; i += 1)`)
it is desugared to `i = i + 1`; keep side-effecting targets out of that
position.

### Ternary and if-expression

Both forms are supported:

```t
let m = cond ? a : b;
let m = if cond { a } else { b };
```

`?:` is compact for a one-line choice; `if ... { } else { }` scales to
`else if` and reads like the statement form.

### String interpolation

```t
f"Привет, {name}! Сумма от 1 до {n} равна {sum}."
```

- An `f` prefix marks an interpolated string.
- `{expr}` inserts a value; numbers are converted automatically.
- `{{` and `}}` are literal braces (proposed detail).
- Plain `"..."` strings are unchanged, and `+` concatenation still works.

### Calls and builtins

```t
put("value: ", x, "\n");    // variadic output
int(text);                 // conversion
float(text);
input();                   // read a line
len(items);
str(x);
assert(cond);
```

`put` accepts any number of arguments and prints them in order. The checked
parsers `int_from_str`/`float_from_str` remain available when failure must be
reported instead of panicking.

Atomic values use sequentially consistent operations:

```t
let counter: atomic[int];

counter.store(0);         // seq_cst store
counter.fetch_add(1);     // seq_cst read-modify-write; returns the old value
put(counter.load());      // seq_cst load
put(counter.exchange(5));  // swap; returns the old value
counter.fetch_sub(1);
let expected = 0;
if (counter.compare_exchange(expected, 10)) {
    put("swapped");
}
```

- `atomic[T]` is an integer (or boolean) cell lowered to the GCC/Clang
  `__atomic_*` builtins.
- Supported methods: `load()`, `store(v)`, `exchange(v)`, `fetch_add(v)`,
  `fetch_sub(v)` and `compare_exchange(expected, desired)`. The expected
  value must be a variable: it is updated when the exchange fails, exactly
  like C's `__atomic_compare_exchange_n`.
- There is no direct synchronized access to the cell except through these
  methods; treat `atomic[T]` as opaque.
- Combined with `parallel for`, this is the supported way to share a counter
  between threads (see [CONCURRENCY.md](CONCURRENCY.md)).

Channels move values between threads:

```t
fn producer(ch: channel[int]) {
    for i in 0..100 {
        ch.send(i);
    }
}

fn main() {
    let ch: channel[int];   // creates the channel
    let t = spawn(producer, ch);
    let sum = 0;
    for i in 0..100 {
        sum += ch.recv();   // blocks until a value arrives
    }
    wait(t);
    put(sum);
}
```

- `channel[T]` is a synchronized FIFO; `send(v)` enqueues and `recv()`
  dequeues, blocking while empty.
- `let ch: channel[T];` creates an unbounded channel; `channel(n)` creates one
  with capacity `n`, where `send` blocks while the queue is full.
- `ch.close()` wakes every waiter: later `send` calls and `recv` on an empty
  channel panic.
- The channel lives until program exit.
- Class references cannot be sent through a channel yet (the runtime cannot
  transfer their ownership); plain values, strings and records without class
  fields are fine.

Threads are started from a named top-level function:

```t
fn worker(c: Counter, times: int) {
    for i in 0..times {
        c.value.fetch_add(1);
    }
}

fn main() {
    let c = Counter.new;
    c.value.store(0);
    let t1 = spawn(worker, c, 500);
    let t2 = spawn(worker, c, 500);
    wait(t1);
    wait(t2);
    put(c.value.load());
}
```

- `spawn(fn, args...)` runs `fn(args...)` on a new thread and returns a handle.
- `wait(handle)` joins it.
- Arguments are borrowed: a class argument is retained for the thread and released after the worker returns, so the caller keeps its own reference.
- There are no closures yet: the worker must be a top-level function, and its return value is discarded.
- `--compile` links with `-pthread` automatically when threads are used.

Memory helpers for reference-counted objects:

```t
let w = weak(a);     // non-owning reference; does not keep `a` alive
let s = strong(w);   // borrow through the weak ref; null once finalized
collect();           // reclaim unreachable reference cycles
```

See [MEMORY_MODEL.md](MEMORY_MODEL.md) for what is guaranteed.

## Objects

### `class`

```t
class Box {
    value: int;

    fn doubled() -> int {
        return self.value * 2;
    }
}

let b = Box.new;      // create a zeroed instance
let c = Box.init(21); // create and run the constructor
```

- `class` declares a reference type.
- `self` is the receiver.
- `.new` creates an instance; `init(...)` is the constructor method.
- Methods are declared with `fn`, exactly like free functions.

### `record`

```t
record Point {
    x: i32;
    y: i32;
}

let p = Point { x: 1, y: 2 };
```

`record` declares a value type with no hidden allocation. Record literals use
`Name { field: value }`.

### `struct` and `union`

`struct` and `union` keep their C meaning and C layout for interoperation:

```t
struct Device {
    value: volatile i32;
}

union Register {
    bits: u32;
    bytes: u8[4];
}
```

### C ABI layout assumptions

The compiler never computes record layout itself: it defers to the target C
compiler and assumes the ordinary C ABI rules:

- fields are laid out in declaration order, each naturally aligned, with no
  overlap inside a struct;
- a struct may have tail padding, so `sizeof(record)` can exceed the end of its
  last field;
- every member of a union starts at offset 0 and the union's size is the
  largest member (rounded up to the union's alignment);
- `volatile` fields keep their qualifier and their place in the layout.

Because these are assumptions about someone else's compiler, generated C now
carries compile-time assertions for every record: each field's offset must be
a multiple of its natural alignment, struct fields must not overlap and must
keep declaration order, and union members must sit at offset 0. A target that
breaks them fails to compile instead of silently disagreeing with Terra.

Terra does not add packing attributes, and explicit padding fields are not
generated: padding bytes are only a concern for bytewise comparison or
serialization, which the language does not support yet.

## Modules, imports and C interop

```t
import math;              // explicit Terra module import (optional for builtins)
@math.sqrt(16.0);         // module member

@stdio.printf("hi\n");    // @name.member imports name.h lazily
@gtk.gtk_init(...);       // ... or name/name.h, given the include path

import "stdio.h" as stdio; // explicit C header
extern fn printf(format: str, ...) -> i32;

link "gtk-3";             // link a native library
```

- `@name.member` explicitly means "member of a library/module". If `name` is
  not a known module, the compiler looks for `name.h` then `name/name.h` in
  the include path and imports it on first use, so `@stdio.printf(...)` needs
  no import line at all. Include directories come from the system defaults,
  `TERRA_INCLUDE_PATH`, or `--cflags`.
- Quoted imports are C headers; their prototypes are auto-imported.
- `link "lib";` passes the library to the C linker in `--compile` mode.

## Unsafe and system programming

```t
unsafe {
    let p: *i32 = &values[0];
    *(p + 1) = 7;
    asm volatile("nop");
}

unsafe fn raw_copy(dst: *u8, src: *u8, n: int) {
    // ...
}
```

A file that is native code from top to bottom can opt in once instead of
wrapping every call:

```t
unsafe;

import "stdio.h";

fn main() {
    printf("no per-call unsafe block\n");
}
```

`unsafe;` must be the first statement; it makes the whole file an unsafe
boundary, exactly like wrapping it in `unsafe { }`.

In `--safe` builds, raw pointer operations, native C calls and inline
assembly must appear inside `unsafe { ... }`. Callers of an `unsafe fn` (or of
a function containing an unsafe block) must also opt in. Unsafe blocks mark
what the compiler cannot prove; they do not add runtime checks.

## Comments

```t
// line comment

/* block comment */

/// documentation comment
```

## Style conventions

- 4-space indentation, no tabs.
- `snake_case` for functions and variables.
- `CamelCase` for types.
- `UPPER_CASE` for constants and macros.
- Braces on the same line as the construct.
- One statement per line.

## Compatibility

| Concept | Preferred | Still parsed |
|---|---|---|
| Function declaration | `fn f(a: int) -> int { }` | `f(a: int): int { }` |
| Method declaration | `fn m() { }` | `m() { }` |
| Class declaration | `class C { }` | `C { }` |
| `if` condition | `if (cond) { }` | `if cond { }` |
| `for` loop | `for i in 0..n { }` | `for (init; cond; step) { }` |
| Pointer type | `*T` | `T*` |
| Array type | `array[T, N]` | `T[N]` (normalized internally) |
| Return type | `-> T` | `: T` |

The ternary `?:` is not legacy: it is a supported alternative to the
`if`-expression.

## Implementation status

Audited by running each form through `terra --check` and by scanning every
file in `examples/` (56 files) and the unit tests. Legend: ✅ implemented,
⚠️ only a legacy form is implemented, ❌ not implemented.

| Feature | Status | Notes |
|---|---|---|
| `;` statement terminator | ✅ | optional in `.tf`, where a newline terminates |
| Top-level statements | ✅ | |
| `fn main()` / `fn main() -> int` | ✅ | `main` must take no parameters |
| `x = 5` declaration | ✅ | |
| `let x = 5`, `let x: T = 5` | ✅ | |
| `let x: T;` without initializer | ✅ | zero-initialized in C |
| Primitives, `slice[T]`, `volatile T` | ✅ | |
| `array[T, N]` | ✅ | normalizes to the internal `T[N]` form |
| `*T` | ✅ | normalizes to the internal `T*` form |
| `fn f(...) -> T` | ✅ | |
| `f(...): T` | ⚠️ | legacy return-type form still parses |
| `extern fn` | ✅ | |
| `if (cond)`, `else if` | ✅ | parenthesized and bare conditions both parse |
| `while (cond)` | ✅ | |
| `for i in a..b`, `for x in items` | ✅ | ranges lower to a C-style loop; foreach is native |
| `match` | ✅ | lowers to a ternary chain; the scrutinee is re-evaluated per arm |
| `break`, `continue`, `return` | ✅ | |
| `?:` | ✅ | |
| `if` expression | ✅ | each branch holds one expression |
| `f"..."` interpolation | ✅ | `{expr}`, `{{` and `}}` |
| Variadic `put(a, b, c)` | ✅ | each argument prints on its own line |
| `int()`, `float()`, `input()`, `len()`, `str()`, `assert()` | ✅ | |
| `&x`, `*p`, `a[i]`, `a[1:3]` | ✅ | |
| `class C { }` | ✅ | bare `C { }` also parses |
| `fn` methods | ✅ | bare methods also parse |
| `self` | ✅ | |
| `Box.new`, `Box.init(...)` | ✅ | |
| `record` keyword | ✅ | parsed like `struct`, without C-layout promises |
| `struct` / `union` | ✅ | |
| `Point { x: 1 }` literal | ✅ | |
| `import math;` | ⚠️ | only the built-in `math` module; file modules unsupported |
| `@math.sqrt` | ✅ | |
| `import "stdio.h" as stdio` | ✅ | |
| `link "lib"` | ✅ | |
| `unsafe { }` | ✅ | |
| `unsafe fn` | ✅ | the body and the call sites are unchecked boundaries |
| `asm volatile("...")` | ✅ | |
| `//`, `/* */`, `///` | ✅ | `///` is lexed as a line comment |
| `x += 1` and friends | ✅ | checked helpers in `--safe` |
| `const NAME = value` | ✅ | immutable; top-level constants are file-scope |
| `[value; count]` | ✅ | count must be an integer literal |
| `f32` | ✅ | `float` stays 64-bit |
| `unsafe;` file opt-in | ✅ | must be the first statement |
| `@name.member` lazy C import | ✅ | tries `name.h`, then `name/name.h` |
| `parallel for` | ✅ | OpenMP lowering with optional `reduction(...)` |
| `parallel { ... }` | ✅ | OpenMP sections |
| `atomic[T]` | ✅ | load, store, exchange, fetch_add/sub, compare_exchange |
| `channel[T]` | ✅ | blocking send/recv, unbounded queue |
| `spawn` / `wait` | ✅ | pthread-based, borrowed arguments |
| `async fn` / `await` | ✅ | worker pool with task helping |

### Examples

All examples in `examples/` now use the preferred forms; none of them relies
on a legacy spelling. `syntax_tour.t` exercises the whole set at once
(records, classes with `fn` methods, `array[T, N]`, `*T`, range and foreach
loops, `match`, f-strings, `unsafe fn`) and is part of the e2e suite in both
normal and `--safe` modes.

`interop/gtk.t` is the only example that does not pass `--safe` on its own: it
calls native C functions outside an `unsafe` block and needs GTK headers to
build, so it is not part of the e2e suite.

The unit tests embed legacy syntax too (bare classes, `: T` returns, `T*`,
`T[N]`, C-style `for`): roughly 29 such snippets in `tests/frontend_test.c`,
22 in `tests/sema_test.c`, 27 in `tests/codegen_test.c`.

## Decision log

| # | Question | Decision |
|---|---|---|
| 1 | Function keyword | `fn` |
| 2 | Parameter syntax | `name: type` |
| 3 | Return type | `-> T` |
| 4 | Variable declaration | `x = 5` by default; `let x: T = 5` for exact types |
| 5 | Semicolons | Required in `.t`; optional in `.tf` (a newline terminates) |
| 6 | `if` parentheses | Preferred |
| 7 | `else if` vs `elif` | `else if` |
| 8 | `for` loops | `for i in 0..n`, `for x in items` |
| 9 | Class keyword | `class` |
| 10 | Methods | Declared with `fn` |
| 11 | Blocks | Braces |
| 12 | Module access | `@math.sqrt` |
| 13 | Output | Variadic `put(a, b, c)` |
| 14 | String interpolation | `f"...{expr}..."` |
| 15 | Input | `input()` |
| 16 | String to number | `int(s)`, `float(s)` |
| 17 | Ranges | `..` exclusive, `..=` inclusive |
| 18 | Object creation | `Box.new`, `Box.init(...)` |
| 19 | Receiver | `self` |
| 20 | Conditional expression | Both `?:` and `if ... { } else { }` |
| 21 | `match` | Hybrid: `case` + `=>`, comma arms, expression, no fallthrough |
| 22 | Comments | `//`, `/* */`, `///` |
| 23 | Slice type | `slice[T]` |
| 24 | Array type | `array[T, N]` (pending final confirmation) |
| 25 | Pointer type | `*T` |
| 26 | Record literal | `Point { x: 1 }` |
| 27 | Value record keyword | `record`; `struct` stays for C layout |
| 28 | Unsafe | `unsafe { }` block and `unsafe fn` |
| 29 | C function declaration | `extern fn` |
| 30 | Null pointer | `null` |
| 31 | Terra module import | `import math;` then `@math.sqrt(...)` |
| 32 | Entry point | `fn main()` by default; `fn main() -> int` optional |
| 33 | Compound assignment | `+= -= *= /= %=`, checked in `--safe` |
| 34 | Constants | `const NAME = value`; immutable, top-level needs a constant initializer |
| 35 | Repeat literal | `[value; count]` |
| 36 | Default float | `float` is 64-bit; `f32` is the 32-bit C float |
| 37 | File-wide unsafe | `unsafe;` as the first statement of the file |
| 38 | String iteration | one-character strings, byte by byte |
| 39 | Raw strings | `r"..."`, no escapes, ends at the next quote |
| 40 | Lazy C modules | `@name.member` imports `name.h` or `name/name.h` on first use |

## Open questions

- **Array type**: `array[i32, 3]` (consistent with `slice[i32]`) versus
  `[i32; 3]` (shortest) versus the current `i32[3]`. Decision 24 is pending.
- **`let` mutability**: does `let` mean immutable (Rust) or just "explicit
  declaration" (JavaScript)? Today `let sum = 0;` can be reassigned.
- **Typo safety**: `x = 5` declares when `x` does not exist. Should an
  assignment to an unknown name inside a function declare a variable, or be
  an error that asks for `let`?
- **Shadowing rules**: may a nested block redeclare an outer name?
- **`enum` declaration**: needed before `match` exhaustiveness is meaningful.
- **Generics**: `class Box[T] { }` or nothing for now?
- **Error handling**: `Result`-style values, exceptions, or panics only?
- **Module system**: file layout, visibility, package manifests.
- **Null safety**: are pointers nullable by default; is there an optional type?
- **`asm` syntax**: keep `asm volatile("...")` or move to a block form.
- **`put` vs `print`**: both exist today; decide whether one is canonical.
- **String escapes and raw strings**: `\n`, `\t`, `r"..."`, multiline strings.
- **`match` arm bodies**: when an arm needs several statements, is the body a
  block `{ }` that returns its last expression?
