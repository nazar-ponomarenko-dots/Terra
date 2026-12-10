# Terra Memory Model

Status: **direction chosen; M1, M2, M3 (prototype) and M4 implemented.** The generated
runtime has a process-lifetime region arena and automatic reference counting:
counted allocations with a per-object finalizer, retain on aliasing and field
stores, release on overwrite and at every scope exit, and ownership transfer
on `return`. `weak`/`strong` references and an explicit trial-deletion cycle
collector (`collect()`) are available. Memory is not returned to the OS before
exit; the strict ownership mode is still proposed.
Terra has no tracing garbage collector, so this document is the single place
to check later work against.

## Goal

Give programmers the simplicity of a garbage-collected language while keeping
the guarantees that matter from Rust:

- no use-after-free and no double free;
- no leaks of unreachable memory;
- deterministic destruction (resources are released at a known point);
- no mandatory ownership annotations or lifetime syntax.

The working title for the direction is **"GC simplicity, Rust guarantees"**.

## What "no leaks" can honestly mean

A tracing GC already guarantees that *unreachable* memory is reclaimed. What it
does not prevent is *logical* leaks: objects that are still reachable through a
cache, a global, a subscription or a cycle, but are no longer needed. No memory
model can prove that an object is "no longer needed" in general; it can only
prove reachability.

So the guarantee Terra aims for is:

> Every heap object that becomes unreachable is eventually reclaimed, its
> finalizer runs **deterministically** at the last release, and the storage is
> returned at the latest when the program exits.

Today the storage itself is returned at exit (the region arena owns it); early
reuse is the remaining step. Logical retention remains a program-design issue,
as it does in every language. This limitation is stated on purpose instead of
being hidden behind the word "safe".

## Decision summary

| # | Decision |
|---|----------|
| D1 | **Values first.** `record` stays a value type with no hidden allocation. |
| D2 | **ARC for shared heap objects.** Reference counting is inserted by the compiler for `class` instances and other heap values; no annotations are required from the user. |
| D3 | **Deterministic finalization.** The generated `deinit` runs exactly once, when the last owning reference is released. |
| D4 | **`weak` for cycles.** A weak reference does not keep an object alive; `strong(w)` borrows through it and returns null once the object was finalized. The documented rule is one owning reference per cyclic graph, all back-edges weak. |
| D5 | **Automatic cycle collection.** A trial-deletion collector (Bacon–Rajan style) runs when the object registry grows past a threshold, on `collect()`, and at program exit. |
| D6 | **Escape and lifetime analysis.** Objects that do not escape their function live on the stack; retain/release pairs that analysis proves unnecessary are elided. A prototype implements the stack placement (M3). |
| D7 | **Optional strict mode.** `--strict-ownership` enforces affine/borrow rules for users who want static proofs. It is never required for ordinary programs. |
| D8 | **Errors vs panics.** Recoverable failures should use `Result<T, E>` (not implemented yet); panics stay fatal and non-recoverable. Out-of-memory in `--safe` stays a panic. |

The direction deliberately reuses the three candidates already listed in
[ROADMAP.md](ROADMAP.md): generational references, linear/affine ownership and
ARC. ARC becomes the default runtime model, while affine ownership survives as
the optional strict mode.

## Guarantees

| Property | Default mode | With cycle collector | Strict mode |
|---|---|---|---|
| Use-after-free | prevented | prevented | prevented statically |
| Double free | prevented | prevented | prevented statically |
| Unreachable acyclic memory | finalized at last release | finalized at last release | rejected statically |
| Unreachable cycles | collected automatically | collected automatically | rejected statically |
| Storage reuse | at program exit | at program exit | at program exit |
| Logical leaks (still reachable) | possible | possible | possible |
| FFI-allocated memory | caller's responsibility | caller's responsibility | caller's responsibility |
| Finalization point | last release | last release, or collector pass | last use |
| Runtime pauses | none | short, periodic collector passes | none |
| User annotations | none | none | ownership/borrow annotations |

`unsafe` blocks remain the escape hatch that can invalidate these guarantees;
the same is true of everything reachable through C FFI.

## Language mapping

- **`record`** is copied by value. No reference count is involved. Records may
  contain owning references; copying a record retains each field, dropping it
  releases each field.
- **`class` instances** are heap objects with a `TerraRCHeader` in front:
  count, state, finalizer, children traversal, collector scratch and registry
  links. `ClassName.new` allocates; the result is an owning reference.
- **`let b = a`** is a reference copy with a retain. There is no move inference
  yet; the strict ownership mode rejects the later use of `a` instead.
- **`self`** inside a method is a borrow of the object, not an owning
  reference; it never changes the count except through field assignments.
- **Slices** are non-owning views. A slice must not outlive its owner; the
  prototype escape analysis and the strict ownership mode check the cases they
  can prove.
- **Strings** are arena-allocated character buffers (`const char*`), not
  reference-counted. Class fields of array or slice type do take part in
  counting when their elements are class references.

## Runtime sketch

The generated runtime grows a small reference-counting layer:

```c
typedef struct TerraRCHeader {
    size_t count;
    size_t state;                        /* alive / dead */
    void (*deinit)(void*);
    size_t magic;
    void (*children)(void*, void (*)(void*));
    size_t trial, mark;                  /* collector scratch */
    struct TerraRCHeader *next, *prev;    /* registry links */
} TerraRCHeader;

void* terra_rc_alloc(size_t bytes, void (*deinit)(void*),
                     void (*children)(void*, void (*)(void*)));
void* terra_rc_retain(void* obj);       /* count + 1 */
void  terra_rc_release(void* obj);      /* count - 1; deinit at 0 */
void* terra_weak_borrow(void* weak);    /* NULL if already finalized */
void  terra_collect_cycles(void);       /* trial-deletion cycle collection */
```

`terra_safe_calloc` keeps its size-overflow and OOM checks and becomes the
checked path to `terra_rc_alloc` under `--safe`.

Thread-safety: a single-threaded build uses plain counters; the concurrent
design (atomics or actor confinement) is in [CONCURRENCY.md](CONCURRENCY.md).

## Implementation stages

- **M0.** Heap objects are allocated and never freed. No guarantees.
- **M1: region baseline (implemented).** Every Terra-owned heap allocation
  (class instances and runtime strings) is served by a process-lifetime arena
  in the generated runtime (`terra_alloc` / `terra_calloc`) and released in one
  pass at program exit, registered with `atexit`. There are no annotations, no
  early free and therefore no dangling Terra reference. Foreign memory from C
  interop stays outside the arena. Trade-off: a long-running program retains
  memory until exit. Acceptance: LSan clean on every example (checked by the
  `e2e_*_leakcheck` tests on Linux).
- **M2: ARC and `weak` (done).** A header (`count`, `state`, `deinit`,
  `magic`, `children`, collector scratch and registry links) precedes each
  counted allocation (`terra_rc_alloc`, `terra_rc_calloc`, `terra_rc_retain`,
  `terra_rc_release`). The generator tracks which locals own a reference: it
  retains borrowed aliases and field or element stores, releases the previous
  value on overwrite (after the new one is stored, so `x = x;` is safe),
  releases at every block, branch and loop-body exit, and transfers ownership
  on `return`. Every class gets a generated finalizer that releases its
  class-typed fields, and it runs exactly once when the count reaches zero.
  `weak(x)` creates a non-owning reference; `strong(w)` borrows through it,
  returning null after finalization, and the destination retains the value if
  it takes ownership. Storage itself is not reclaimed early
  (the region arena owns it until exit), so a stale uncounted pointer can
  never dangle. Records that contain class references got generated
  retain/release/traverse helpers: copies into locals and class or record
  fields, returns and scope exits are counted, including records nested in
  records. Fixed-array and slice fields of classes are released by the class
  finalizer and traversed by the collector. Known gaps: records copied inside
  arrays or slices, and fixed arrays of class references declared as locals
  (their elements are not released at scope exit). Storage is still not
  reclaimed early: the arena owns it until exit, so a stale uncounted pointer
  can never dangle. Reclaiming early needs a language-level weak type and
  complete container ownership first. Acceptance: LSan/Valgrind clean on every
  example (done), acyclic graphs finalized before exit (done).
- **M3: escape analysis (prototype).** A conservative AST analysis decides
  whether a class local can leave its block. It only allows the object to be
  used through itself (member access, indexing); storing it, passing it to a
  call, returning it, taking its address, slicing it, or observing it weakly
  counts as an escape, and unknown constructs count as escapes. Non-escaping
  `Class.new` / `Class.init(...)` declarations are placed in a stack slot that
  shares one aggregate with the RC header (so the payload keeps its effective
  type). A runtime check at scope exit aborts with "stack object escaped its
  scope" if the count is not one, so a wrong analysis fails closed instead of
  leaving a dangling stack pointer. Method receivers always escape, so the
  optimization is currently limited to objects used only through their fields.
- **M4: cycle collector (done, automatic).** Trial deletion runs over the
  registry of counted objects automatically once the registry grows past a
  threshold (the threshold doubles after each pass), at explicit `collect()`,
  and at program exit. RC counts act as roots: after every internal edge is
  subtracted, an object with a positive remainder is externally referenced,
  and liveness is propagated from those. The remaining objects are unreachable
  cycles; their finalizers run once and they are unregistered. Missing edges
  can only make an object look externally referenced, so the collector never
  reclaims a live object. Class-typed fields, record fields and fixed-array or
  slice fields of classes are traversed; edges hidden in local value
  containers are not detected yet (conservative).
- **M5: strict mode (implemented subset).** Optional affine ownership
  checking on top of the same program semantics, enabled with
  `--strict-ownership`. The checker (`src/engine/sema/ownership.c`) runs after
  semantic analysis and never changes generated code.

  Affine rule: at any point a class value has at most one *owner*. Owners are
  locals, class or record fields, and array or slice elements.
  - **Move**: assigning an owned value to a new owner moves it. Sources:
    `let b = a;` (`a` becomes unusable), storing into a field or element,
    `return a;`, and passing `a` to a parameter marked as taking ownership.
  - **Borrow**: reading a field, calling a method on a receiver, passing to an
    ordinary parameter (params borrow by default), `weak(a)`, and
    `strong(w)` (the destination retains if it takes ownership).
  - **Use after move** is a compile error.
  - **Dataflow**: each variable carries a state - owned, moved, or maybe-moved.
    After `if`/`else` a variable is maybe-moved if it moved in either branch;
    inside a loop any move is treated as maybe-moved after the loop. Reading a
    maybe-moved value is an error unless it is reassigned first.
  - **No escapes of borrows**: the address of a local, or a slice of it, may
    not be stored where it outlives the local.
  - **Cycles** become impossible without `weak`: a cycle needs an owning
    back-edge, and a back-edge requires a second owner.
  Implemented: owner tracking for class locals and parameters, moves on
  assignment, field and element stores, record initializers and returns,
  borrows for receivers, ordinary parameters and `weak`, record aggregates
  that contain class references, borrow tracking for `&owner` and owner
  slices (a borrow stored in a field, returned or passed to a call is
  rejected unless it happens inside `unsafe`), use-after-move errors, and
  then/else and loop merging. Branches that end in `return` are excluded from
  the join, so their moves do not poison the fall-through path; a variable
  moved on a branch that continues is "maybe moved" after the join until it is
  reassigned.

  Acceptance: every example that passes today without aliasing still passes
  with the flag (33 of 36; the three ARC examples deliberately alias or move
  records), the aliasing examples are rejected, and accepted programs keep
  their output. Non-goals: reference lifetimes and a full Rust-style borrow
  checker; the mode proves unique ownership, not arbitrary sharing.

Each stage must keep every existing e2e example byte-for-byte identical in
output, in both normal and `--safe` modes, and add the corresponding sanitizer
job to CI (ASan, UBSan, LSan).

## Open questions

- Atomic or non-atomic counters, and the concurrency story (actor-confined
  objects would keep counters plain).
- Whether `weak` is a type modifier, a builtin wrapper or both.
- How containers store owning elements and when their `deinit` runs.
- Finalization order for objects whose `deinit` touches other objects.
- Ownership annotations for C FFI: who frees a pointer returned by an
  imported function.
- Whether the cycle collector is a build flag, a runtime option, or both.

## Alternatives considered

- **Full tracing GC.** Simplest to specify, but it gives up deterministic
  destruction and adds pauses and a runtime the project does not want by
  default. It solves cycles for free, which is why it stays as the fallback
  for the optional collector stage.
- **Generational references (Vale).** Simple ownership with runtime generation
  checks, but it pays a check on every access instead of only on copies.
- **Linear types (Austral).** Strongest static guarantees, but the annotation
  burden is exactly what this direction is trying to avoid as the default.
- **Mutable value semantics (Hylo).** Attractive long-term target, but the
  model is still young; ARC plus value types reaches most of the benefit now.
