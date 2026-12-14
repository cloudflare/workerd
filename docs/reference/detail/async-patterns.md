Promise lifetime management, background tasks, cancellation, and mutex usage in workerd.

---

### Promise Patterns

**`.attach()` for lifetime management** — objects must outlive the promise that uses them:

```cpp
// Correct: stream stays alive until readAllText() completes
return stream->readAllText().attach(kj::mv(stream));

// Wrong: stream destroyed immediately, promise has dangling reference
auto promise = stream->readAllText();
return promise;  // stream is gone
```

**`.eagerlyEvaluate()` for background tasks** — without it, continuations are lazy
and may never run:

```cpp
promise = doWork().then([]() {
  KJ_LOG(INFO, "done");  // won't run unless someone .wait()s or .then()s
}).eagerlyEvaluate([](kj::Exception&& e) {
  KJ_LOG(ERROR, e);      // error handler is required
});
```

When using coroutines, `eagerlyEvaluate()` is implied and not needed to be called explicitly.

Use `kj::TaskSet` to manage many background tasks with a shared error handler.

**Cancellation** — destroying a `kj::Promise` cancels it immediately. No continuations
run, only destructors. Use `.attach(kj::defer(...))` for cleanup that must happen
on both completion and cancellation.

**Outcome-aware coroutine cleanup** — use ordinary RAII or `KJ_DEFER` when cleanup is the
same for every outcome. `try`/`catch` and `KJ_ON_SCOPE_FAILURE` handle exceptions, not
cancellation caused by destroying a suspended coroutine. When cancellation needs different
handling, inspect the current invocation:

```cpp
kj::Promise<void> run() {
  auto invocation = KJ_CO_MAGIC kj::CURRENT_INVOCATION;
  KJ_DEFER(if (invocation.isCanceling()) { recordCancellation(); });
  co_await doWork();
}
```

Obtaining `CURRENT_INVOCATION` through the `KJ_CO_MAGIC` coroutine adapter does not suspend,
and `isCanceling()` does not require an unwind-aware coroutine. To distinguish cancellation,
exception failure, and success, add a defaulted `kj::CoUnwindAware` coroutine parameter and
use `scopeOutcome()`.

For non-coroutine chains, cleanup in `.then()` or `.catch_()` alone is insufficient because
neither continuation runs when the chain is canceled. Attach cancellation-safe cleanup to
the chain itself.

**`kj::evalNow()`** — wraps synchronous code to catch exceptions as rejected promises:

```cpp
return kj::evalNow([&]() {
  // Any throw here becomes a rejected promise, not a synchronous exception
  return doSomethingThatMightThrow();
});
```

**Avoid arbitrarily deep chains that unwind recursively on destruction** — do not build
unbounded or arbitrarily deep chains that grow with queue length or backlog, whether by
chaining onto a stored `kj::Promise`/`kj::ForkedPromise` (`prev = prev.then(...)`,
`kj::joinPromises({prev.addBranch(), next}).fork()`) or by linking owned objects
(`kj::Own<Node>`/`kj::Rc<Node>`) with default destructors. Canceling or destroying a deep chain
unwinds recursively (`PromiseNode::destroy()` or chained destructors) and overflows the thread
stack (`SIGSEGV`).

Instead, store queued async work in a flat heap container (`kj::Vector`, `workerd::RingBuffer`,
map + sequence counter, or coalescing slot) drained by one coroutine loop—or in independent
`kj::TaskSet` tasks—and destroy linked object chains iteratively in a loop (`O(1)` stack space).
Whenever raising a queue or concurrency limit, verify teardown is non-recursive and test
teardown at the hard limit.

Historically, this pattern caused repeated stack-overflow crashes and backlog bugs:
`OutputGate::pastLocksPromise` ([workerd@86f3b950ad](https://github.com/cloudflare/workerd/commit/86f3b950ad15334a0232ed27671565af544d9214)),
`ActorSqlite::alarmLaterChain` ([workerd#6383](https://github.com/cloudflare/workerd/pull/6383)),
`HTMLRewriter` ([workerd#3758](https://github.com/cloudflare/workerd/pull/3758), [workerd#3776](https://github.com/cloudflare/workerd/pull/3776)),
`ReadableStream::tee` / `AsyncTee` ([capnproto#1308](https://github.com/capnproto/capnproto/pull/1308), [capnproto#1383](https://github.com/capnproto/capnproto/pull/1383)),
WebSocket pong writes ([capnproto#1772](https://github.com/capnproto/capnproto/pull/1772), [capnproto#2625](https://github.com/capnproto/capnproto/pull/2625)),
`InputGate::CriticalSection` ([workerd@0f48fbf4e6](https://github.com/cloudflare/workerd/commit/0f48fbf4e60d8b33a07095aab545de0f5171b600)),
and `kj::TaskSet::~TaskSet` ([capnproto#1289](https://github.com/capnproto/capnproto/pull/1289)).

---

### In-Flight I/O Buffers

An async I/O operation writes into a buffer it does not own — `tryRead()` takes a bare
`void*`. The owner must outlive the operation, and cancellation must tear the operation down
*before* freeing the buffer. Only the KJ side of the boundary does that: `.attach()`, kj
`.then()` captures, coroutine frame locals, and 3-arg `IoContext::awaitIo(js, promise, func)`
all drop the dependency first.

A continuation passed to `jsg::Promise::then()` — including via `IoContext::addFunctor()` —
does not. It lives in an opaque `Wrappable` on the V8 heap, so GC can reclaim it while the
operation is still writing, with no chance to cancel. `awaitIoLegacy()` doesn't help; it
passes an identity function, so nothing of yours ends up on the KJ side.

Keep the buffer on the KJ side and hand the continuation a value:

```cpp
// Wrong: the buffer's only owner is a JS heap object.
auto buffer = kj::heapArray<kj::byte>(size);
auto promise = stream->tryRead(buffer.begin(), atLeast, buffer.size());
return context.awaitIoLegacy(js, kj::mv(promise))
    .then(js, context.addFunctor([buffer = kj::mv(buffer)](jsg::Lock&, size_t amount) { ... }));

// Right: the kj chain owns the buffer; the continuation gets only the bytes read.
auto promise = kj::evalNow([&]() -> kj::Promise<kj::Array<kj::byte>> {
  auto buffer = kj::heapArray<kj::byte>(size);
  auto bytes = buffer.asPtr();
  return stream->tryRead(bytes.begin(), atLeast, bytes.size())
      .then([buffer = kj::mv(buffer)](size_t amount) mutable {
    return buffer.first(amount).attach(kj::mv(buffer));
  });
});
```

If the continuation must share the buffer with the in-flight operation, refcount it
(`kj::Arc`) and attach one reference to the promise. The same rule covers anything an
operation borrows, not just read destinations.

### Continuation Captures

`workerd-unsafe-continuation-capture` flags lambdas passed to async sinks
(`kj/jsg::Promise::then/catch_`, `IoContext::run/addTask/awaitIo/addFunctor`,
`kj::evalLater`, ...) that capture bare references, `[this]`, or non-owning views.
Use one of these patterns:

| Site | Capture |
|---|---|
| JSG resource | `[self = JSG_THIS]` |
| `kj::Refcounted` | `[self = addRefToThis()]` |
| IoContext, in JS-lock scope (`Worker::Lock&`/`jsg::Lock&` available) | `auto& context = IoContext::current();` inside the lambda (but see caveat below) |
| IoContext, outside JS-lock scope | `[weakRef = context.getWeakRef()]` + `KJ_ASSERT_NONNULL(weakRef->tryGet())` (alive by invariant) or `weakRef->runIfAlive(...)` (may be gone) |
| Chain feeds opaque wrapper (`oomCanceler.wrap`, `gate.lockWhile`, `.fork()`) | IILE coroutine — pass `this`/`&context` as a coroutine parameter, not a lambda capture |
| Chain is `co_await`ed / `.wait()`ed / joined from a local container or a local `kj::TaskSet` awaited via `onEmpty()` | already safe; no change |
| Chain is the `kj::Promise` the enclosing function returns, and captures that function's reference, pointer or view parameters | already safe: the KJ style guide requires callers to keep them valid until the returned promise settles. Capture pointer and view parameters by value: `[&ptr]` points at the parameter's own slot, which is gone once the function returns |
| Referent has static storage duration (a reference bound to a static, provable within the translation unit) | already safe; no change |

Do **not** strong-ref an IoContext (`kj::addRef(context)`) to satisfy the check —
chains owned transitively by the IoContext form a refcount cycle.

**`IoContext::current()` caveat.** Re-deriving the IoContext from inside the
lambda is safe only when the continuation is guaranteed to run under the same
IoContext that scheduled it. `jsg::Promise::then()` does **not** make that
guarantee in general: if the application returns a foreign promise that
resolves from a different context, the continuation can run with a different
IoContext active, and `IoContext::current()` will return the wrong one (or
throw if no context is active). Each use needs to be evaluated for this
possibility. When it can happen, capture the originating context's
`getWeakRef()` instead (or use `IoContext::addFunctor`) so the continuation
either runs under the correct context or fails loudly.

**IoContext WeakRef.** `IoContext::WeakRef` (returned by `context.getWeakRef()`)
is a refcounted, non-owning handle to an `IoContext`. The WeakRef itself is
safe to hold past the IoContext's destruction; `tryGet()` returns a `Maybe<IoContext&>`
that becomes `kj::none` once the context is gone, and `runIfAlive(func)` runs
`func` with the live `IoContext&` and returns whether it did. Use the WeakRef
pattern any time a continuation may outlive its originating context, or when
the continuation runs outside a JS-lock scope where `IoContext::current()` may
not be the right context (or may not exist at all).

For invariants the analyzer fundamentally can't see (capnp `thisCap()`,
fiber-blocked stacks, constructor-time `*this`, `CantOutliveIncomingRequest`-style
structural guarantees), add
`// NOLINTNEXTLINE(workerd-unsafe-continuation-capture)` with a one-line
justification.

---

### Mutex Patterns

`kj::MutexGuarded<T>` ties locking to access — you can't touch the data without a lock:

```cpp
// Exclusive access for modification
{
  auto lock = guarded.lockExclusive();
  lock->modify();
  // lock is released at end of scope
}

// Multiple readers ok
{
  auto shared = guarded.lockShared();
  shared->read();
  // shared lock is released at end of scope
}
```

`.wait(cond)` on a lock replaces condition variables:

```cpp
auto lock = guarded.lockExclusive();
lock.wait([](const T& val) { return val.ready; });  // releases/reacquires automatically
```

#### Correctly Holding Locks

When using `kj::MutexGuarded<T>`, ensure the lock is correctly held for the duration of any
access to the guarded data.

Do this:

```cpp
auto lock = mutexGuarded.lockExclusive();
KJ_IF_SOME(value, lock->maybeValue) {
  // Access value safely while lock is held.
}
```

Not this:

```cpp
KJ_IF_SOME(value, mutexGuarded.lockExclusive()->maybeValue) {
  // Unsafe! The lock is released before we access maybeValue.
}
```
