# Terra Concurrency Model

Status: **implemented for the first design**. Available: `parallel for`
(with reductions), `parallel { sections }`, `atomic[T]`, `spawn`/`wait`,
channels, reference counting safe under threads with a stop-the-world
handshake, and `async`/`await` on a worker pool. Still open: an event-loop /
coroutine scheduler, bounded channels with close, and a full handshake with
OpenMP workers. This document defines the direction so that later work does
not invent incompatible rules. It is referenced from
[ROADMAP.md](ROADMAP.md).

## Data parallelism (implemented)

`parallel for` over a range or a fixed array/slice lowers to
`#pragma omp parallel for`. The pragma is guarded by `#ifdef _OPENMP`, so the
program builds and runs serially when `-fopenmp` is absent, and `terra
--compile` adds `-fopenmp` automatically when the generated code contains the
pragma.

`parallel { section; section; }` is the task-parallel counterpart: each direct
statement of the region is an OpenMP section and runs concurrently with the
others while sharing the surrounding variables (protect shared writes with
`atomic[T]`).

The loop must be canonical for OpenMP (integer induction variable,
loop-invariant bound, constant step). The body runs in several threads:
- iterations must not write shared data unless it is atomic or disjoint (each
  iteration writing its own element is the supported pattern);
- `break`/`continue` are rejected by the OpenMP compiler;
- variables declared outside the loop are shared by default, so accumulation
  into one variable is a data race;
- `--safe` treats the loop as an unchecked boundary and requires
  `unsafe { ... }`.

Reductions are supported: `parallel for ... reduction(+: total, count)` with
`+ - * & | ^` gives each thread a private copy that OpenMP combines at the
end. Scheduling clauses (`schedule(dynamic)`) and `omp` functions are future
work.

## Async (design)

Asynchronous functions need a runtime and a lowering strategy. The planned
shape:

```t
async fn fetch(url: str) -> str { ... }

fn main() {
    let task = fetch("https://example.com");
    let body = await task;
    put(body);
}
```

- `async fn` returns a task handle; `await` suspends until it finishes.
- First implementation (done): an `async fn` call enqueues a task on a pool of
  OS worker threads, so `await` waits for the task and `async` is a scheduling
  annotation, not a state machine. A worker that awaits a queued task helps by
  running queued tasks itself, which avoids the common pool starvation
  deadlock. Task handles carry a magic tag, and awaiting one twice panics.
  This does not yet give single-threaded concurrency or an event loop.
- Later: lower `async fn` to a coroutine/state machine and run many tasks on
  one thread with an event loop (epoll/kqueue), which is what scales for I/O.
- Cancellation, timeouts and error propagation are part of the task type
  (`Task[T, E]`), not of `await`.
- Async code follows the same ownership rules: a task owns its captures
  (move-only), and `await` consumes the task handle.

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

1. [x] `atomic[T]` type and operations, seq-cst only: `load`, `store`,
   `exchange`, `fetch_add`, `fetch_sub` and `compare_exchange` (the expected
   value is an lvalue, updated on failure) lower to `__atomic_*` builtins.
2. [x] `spawn(fn, args...)` / `wait(handle)` with a pthread-based runtime.
   Arguments are borrowed (class values are retained for the thread and
   released by the generated drop function). [ ] Move-only captures and
   closures: the language has no closures yet, so workers are top-level
   functions and their return values are discarded.
3. [x] Channels: `channel[T]`, created by `let ch: channel[T];` (unbounded)
   or `channel(n)` (bounded, with backpressure), with blocking `send`/`recv`,
   `close()` and a mutex/condition-variable FIFO. Class elements are rejected
   until ownership transfer is defined.
4. [x] Atomics-aware reference counting and a stop-the-world handshake.
   Programs that use threads emit atomic RC counters (CAS-based retain,
   fetch-sub release), a spinlock around the object registry and a locked
   arena. Spawned threads register with the collector, poll a safepoint flag
   at loop iterations and function entry, and park while a collection runs.
   The handshake is best effort: if a thread does not park within 100 ms
   (for example it is blocked in I/O) the pass is skipped instead of racing.
   OpenMP workers are not participants, so `collect()` must not be called
   from inside a parallel region; automatic collection stays disabled while
   threads exist.
5. [x] Race testing: ThreadSanitizer e2e variants cover a shared object
   across OpenMP threads, `spawn`/`wait`, channels and the stop-the-world
   collector (plus the compiler itself in the sanitizer build).
