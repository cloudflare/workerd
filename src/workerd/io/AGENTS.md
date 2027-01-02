# src/workerd/io/

## OVERVIEW

I/O lifecycle, per-request context, worker/isolate management, actor storage, consistency gates, and compatibility flags.

## KEY CLASSES

| Class                                       | File                   | Role                                                                                        |
| ------------------------------------------- | ---------------------- | ------------------------------------------------------------------------------------------- |
| `IoContext`                                 | `io-context.{h,c++}`   | Per-request god object; thread-local via `IoContext::current()`                             |
| `IoContext::IncomingRequest`                | `io-context.h`         | Tracks one inbound request for metrics/tracing; actors have many per IoContext              |
| `Worker`                                    | `worker.{h,c++}`       | Ref-counted worker instance; owns Script + Isolate refs                                     |
| `Worker::Isolate`                           | `worker.h:337`         | V8 isolate wrapper; shared across workers with same config                                  |
| `Worker::Script`                            | `worker.h:250`         | Compiled script bound to an Isolate                                                         |
| `Worker::Lock`                              | `worker.h:677`         | Synchronous V8 isolate lock (must hold to touch JS heap)                                    |
| `Worker::AsyncLock`                         | `worker.h:799`         | Fair async queue for acquiring `Worker::Lock`                                               |
| `Worker::Actor`                             | `worker.h:819`         | Durable Object instance; owns gates + cache + hibernation state                             |
| `ActorCache`                                | `actor-cache.{h,c++}`  | LRU write-back cache over RPC storage; `ActorCacheOps` base                                 |
| `ActorSqlite`                               | `actor-sqlite.{h,c++}` | SQLite-backed `ActorCacheOps` implementation                                                |
| `ActorSqliteBase`                           | `actor-sqlite-base.h`  | What `ActorSqlite` does around its database: alarm handlers, `sync()`, shutdown             |
| `ActorCommitter`                            | `actor-committer.h`    | Makes SQLite commits durable, and schedules the alarm around them                           |
| `InputGate` / `OutputGate`                  | `io-gate.{h,c++}`      | Consistency primitives for DO concurrent request handling                                   |
| `IoOwn<T>` / `IoPtr<T>` / `ReverseIoOwn<T>` | `io-own.{h,c++}`       | Cross-heap smart pointers preventing KJ↔JS ref leaks                                       |

## WHERE TO LOOK

| Task                            | File(s)                                                                           |
| ------------------------------- | --------------------------------------------------------------------------------- |
| Promise bridging KJ↔JS         | `io-context.h` — `awaitIo()`, `awaitJs()`                                         |
| Request lifecycle / subrequests | `io-context.{h,c++}`, `worker-entrypoint.{h,c++}`                                 |
| `IoContext` from Rust           | `io-context/` — `IoContextRef<'s>` under the lock; `IoContext` without it; `IoContextWeakRef` after it. Read [`io-context/AGENTS.md`](io-context/AGENTS.md) first |
| Events delivered from Rust      | `entrypoint/` — the `entrypoint` crate; `WorkerEntrypoint` hands it an `Invocation` |
| `Worker::Actor` from Rust       | `worker-actor/` — the `worker_actor` crate; the actor's alarm calls, and `IoContext::getActor()` as the `IoContextActor` trait |
| Channels from Rust              | `io-channels/` — the one binding of `IoChannelFactory`'s channel classes          |
| Actor storage ops               | `actor-cache.h` (`ActorCacheOps`), `actor-sqlite.h`, `actor-storage.capnp`        |
| DO gate semantics               | `io-gate.{h,c++}` — `InputGate::CriticalSection`, `OutputGate::lockWhile()`       |
| Worker/isolate creation         | `worker.{h,c++}`, `worker-modules.{h,c++}`                                        |
| Metrics/logging hooks           | `observer.h` — `RequestObserver`, `IsolateObserver`, `ActorObserver`              |
| Tracing                         | `trace.{h,c++,capnp}`, `trace-stream.{h,c++}`, `tracer.{h,c++}`                   |
| Resource limits                 | `limit-enforcer.h` (abstract interface)                                           |
| Timer scheduling                | `io-context.c++` (`TimeoutManagerImpl`), `timer-queue.{h,c++}`, `io-timers.{h,c++}`                         |
| Hibernatable WebSockets         | `hibernation-manager.{h,c++}`                                                     |
| Virtual file system (`node:fs`) | `worker-fs.{h,c++}` — `Directory`, `File`, and `FsBacking` for where new files live |
| Cap'n Proto schemas             | `worker-interface.capnp`, `actor-storage.capnp`, `container.capnp`, `trace.capnp` |

## CONVENTIONS

- Isolate-level JSG compatibility settings belong in `configureJsgIsolate()` in `features.h`, shared by workers and the Rust JSG test harness. Call it on a fresh isolate before creating contexts or resource templates; it does not resolve compatibility dates or flag implications.
- `IoContext::current()` — ambient thread-local access; only valid inside a request
- `awaitIo(js, kjPromise, func)` bridges KJ→JS; `func` runs under V8 lock. `awaitIo(js, kjPromise)` for identity
- `awaitJs(js, jsPromise)` bridges JS→KJ
- `addObject(kj::Own<T>)` returns `IoOwn<T>` — the **only** safe way to store KJ I/O objects reachable from JS heap
- `promise.then(js, ioctx.addFunctor(func))` runs a continuation only in its own request. Rust's counterpart is `IoContextRef::then()` / `catch()` / `then_or_catch()` in the `io-context` crate; use them rather than `v8::Local<v8::Promise>::then()` for reactions that must run in the request that registered them
- Cross-context actions (`IoCrossContextExecutor::tryExecute()`, `DeleteQueue::scheduleAction()`) can wait in the owning IoContext's queue, keeping what they capture alive: coalesce actions holding just a weak reference, and count native copies of JS data as external memory. See `scheduleAction()` in `io-own.h`.
- Two-phase locking: `Worker::AsyncLock` (fair queue) → `Worker::Lock` (V8 isolate lock)
- `ActorCacheOps` methods return `kj::OneOf<Result, kj::Promise<Result>>` — sync when cached, async otherwise
- `OutputGate::lockWhile(promise)` blocks outgoing responses until the promise resolves
- `OutputGate::lockWhile()` and `wait()` promises can outlive the gate (`Worker::Actor` destroys the gate and its hooks before the storage layer holding `lockWhile()` promises, and callers own `wait()` promises): code running when either promise settles or is destroyed must check the gate's weak reference before touching the gate or its hooks
- `InputGate::CriticalSection` must succeed or permanently breaks the gate
- Timer callbacks serialize per input-gate scope; `IoContext::finishCriticalSection()` completes the section and merges its timer queue into the parent. Already-fired callbacks retain input-gate waiter order across adoption and can run before earlier parent deadlines that have not yet been armed.
- `TimerQueue` (`timer-queue.{h,c++}`) owns deadline ordering and timer rearming and is nonmovable because its timer task captures its address. Section records retain their critical section only while they have timers. Clock reads and cancellation never allocate section records.
- `bench-timer-clock` measures clock reads inside a critical section with blocked parent timers; lookups must not scan unrelated timer backlogs. It shares the deterministic clock and gate fixture with `io-context-timer-test`.
- `IoContext::observeTime()` advances the observable clock floor only while an input lock selects the caller's scope; internal pre-entry reads see the root scope and must not override a nested timer's clamp. Timer delivery samples the channel with the callback's own deadline and retains that observation through the V8 microtask checkpoint. Handoff tests must cover callbacks that defer their first clock read to a microtask.
- Observer classes (`RequestObserver`, `IsolateObserver`, etc.) have no-op defaults; all methods optional
- Module registry selection: **always** use `isNewModuleRegistryEnabled(flags)` (`features.h`), never read `getNewModuleRegistry()` directly — Python workers ignore the flag and must not end up split across the two registries

## Porting C++ to Rust

**Keep the shape, write Rust.** A port moves a component to Rust without redesigning the architecture around it in the same step: neither a line-by-line translation nor a rewrite.

- Before adding a crate, read CRATE PLACEMENT in `src/rust/AGENTS.md`: a crate for one subsystem lives beside its C++, in `src/workerd/io/<crate>/`.
- Keep the C++ boundaries: which component owns which state, which types cross between components, and where each C++ type is bound. A C++ type gets one Rust binding, in the crate matching its header (`io/io-context.h` → `io-context/`, KJ types → `src/rust/kj`), and other crates reuse it through a cxx type alias rather than shimming its methods again. `IoContext::IncomingRequest` is bound in `io-context/`, and `entrypoint/` calls those bindings. `Worker::Actor`, whose header is to be `worker-actor.h` once it moves out of `worker.h`, is bound in `worker-actor/`, and so is `IoContext::getActor()`, which returns one: it is an extension trait there, since io-context would otherwise have to bind the actor.
- Inside those boundaries, write idiomatic Rust: ownership and typestates instead of "can only be called once" runtime checks, enums for state, `Result` for failure.
- Don't build for callers that don't exist yet. Add holder types, traits or generic layers when a second user needs them.
- A port that crosses the runtime's boundary with its embedders follows the ground rules of the [Rust seam](../../../docs/reference/rust-seam.md).
- Make architectural changes in their own step. When Rust allows a better structure than the C++ one, propose it as a separate change, so that each port stays reviewable against the C++ it replaces.

## Adding a compatibility flag

When needing to add a compatibility flag, see [`adding-a-compatibility-flag.md`](../../../docs/reference/adding-a-compatibility-flag.md) for guidance.

## ANTI-PATTERNS

- **NEVER** use `awaitIoLegacy()` in new code — use `awaitIo()` with continuation
- `awaitIoImpl` parameter ordering (promise by-value, func by-ref) is **critical** for exception safety
- `abortWhen()` promises must **never** enter the V8 isolate
- Cross-request I/O object access throws by design (IoOwn prevents this)
