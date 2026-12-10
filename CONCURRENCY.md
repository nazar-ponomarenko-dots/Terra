# Terra Concurrency Model

Status: **design, not implemented.** There is no thread or atomics support in
the language yet. This document defines the direction so that later work does
not invent incompatible rules. It is referenced from [ROADMAP.md](ROADMAP.md).

## The problem

C99 has no memory model for threads. Without one, the compiler and CPU may
reorder ordinary loads and stores, and `volatile` does **not** provide
synchronization: it only forbids some optimizations around that object, it
does not order accesses or make them atomic. Any shared mutable value must be
accessed through atomics with an explicit ordering, or not shared at all.

## Rules

1. **No data races.** Two threads must never access the same non-atomic
   location when at least one write. This is enforced by types, not by
   convention: the only way to share mutable state is through `atomic[T]`.
2. **`atomic[T]` is a type.** Operations: `load`, `store`, `exchange`,
   `compare_exchange`, `fetch_add`/`fetch_sub` for integer `T`. The default
   ordering is **sequentially consistent**; weaker orderings (`acquire`,
   `release`, `relaxed`) are only available inside `unsafe`, where the
   programmer takes responsibility for the happens-before argument.
3. **Immutable sharing is free.** A value that is never written after it is
   shared needs no atomics. Classes are reference types, so "never written"
   must be checked, not assumed: the default is that shared class instances
   are mutable and therefore must not cross threads without `atomic` fields or
   an ownership move.
4. **Ownership crosses threads by move.** `spawn` takes its closure by move:
   the captured values have exactly one owner, in the new thread. The parent
   may no longer use them (the strict ownership mode already rejects that).
   Reference counts must become atomic when an object can cross a thread;
   the single-threaded build keeps plain counters for speed.
5. **No borrowed pointers cross threads.** A reference into another thread's
   stack or owned object is rejected. Slices shared with a thread must be
   moved or copied into an owned buffer first.
6. **Region memory is not freed early**, so an object released on another
   thread cannot dangle. Its finalizer runs on the last release, whichever
   thread that is; finalizers must therefore not touch thread-local state.

## Sketch

```t
let counter = atomic[int] { 0 };
let worker = spawn fn() {
    counter.fetch_add(1);
};
worker.join();
put(counter.load());
```

Channels are the recommended default for communication:

```t
let (tx, rx) = channel[int]();
spawn fn() { tx.send(42); };
put(rx.recv());
```

Raw pointer and atomic-intrinsic work stays inside `unsafe`, exactly like FFI
and inline assembly.

## Runtime notes

- The stack-depth guard (`terra_stack_depth`) is per thread once threads
  exist; a `_Thread_local` counter or an explicit thread context replaces the
  current global.
- `--safe` rejects sharing a mutable class instance without atomics.
- The cycle collector must pause the world or be per-thread with a handshake
  before it walks the object registry.

## Stages

1. `atomic[T]` type and the six operations, seq-cst only, single-threaded
   semantics first.
2. `spawn`/`join` with a pthread-based runtime and move-only captures.
3. Channels.
4. Atomics-aware reference counting and a stop-the-world handshake for the
   cycle collector.
5. Race testing: the sanitizer matrix already runs ThreadSanitizer on the
   compiler; example programs will join it once threads exist.
