# Streams Implementation Reference

Terse reference for the streams subsystem. For narrative tutorial, see
[docs/streams.md](../../../../docs/streams.md).

For file map and coding invariants, see [AGENTS.md](AGENTS.md).

## Classification Matrix

| Axis             | Internal                                      | Standard                            |
| ---------------- | --------------------------------------------- | ----------------------------------- |
| Spec conformance | Non-standard (kj-backed)                      | WHATWG Streams                      |
| Data types       | Byte-only (TypedArray/ArrayBuffer)            | Byte or Value (any JS value)        |
| Queue model      | No queue; single pending read                 | Dual queues (data + pending reads)  |
| Async model      | kj::Promise / kj event loop                   | JS Promise / microtasks             |
| Isolate lock     | Data flows outside lock                       | Data flows inside lock              |
| Backpressure     | Implicit (kj flow control)                    | Explicit (highwater mark + size fn) |
| Reader types     | Default + BYOB                                | Default + BYOB (byte streams only)  |
| Readable ctrl    | `ReadableStreamInternalController`            | `ReadableStreamJsController`        |
| Writable ctrl    | `WritableStreamInternalController`            | `WritableStreamJsController`        |
| Readable backing | `ReadableStreamSource` (kj::AsyncInputStream) | JS pull/cancel algorithms           |
| Writable backing | `WritableStreamSink` (kj::AsyncOutputStream)  | JS write/abort/close algorithms     |
| Creation         | `request.body`, internal APIs                 | `new ReadableStream({...})`         |

Note: the `ReadableStream`/`WritableStream` APIs provide no way to inspect whether a
stream is byte-oriented or value-oriented at runtime.

Internal value-stream factories (`fromPull` / `fromWrite`) share controller setup with
the public constructors, but do not depend on the flag exposing those constructors.
Their legacy setup stays private to the legacy stream classes and the unified abstractions.
Their TypeScript setup uses private bootstrap factories with branded source and sink records.

Owner teardown uses `JsWritableStream::forceClose()` for value streams. It joins an
already queued close and waits for pending writes before releasing the underlying
connection. A closed-or-closing state query alone does not establish that writes
have drained. Teardown preserves the stored write error in every compatibility mode.
Public `writer.close()` still rejects repeated close requests.

## Standard ReadableStream

### Queue Mechanics

Two queues: **data queue** (chunks waiting to be read) and **pending read queue**
(unfulfilled read requests).

Four algorithms: **start** (init), **pull** (request data), **cancel** (abort),
**size** (backpressure calculation).

Highwater mark rules:

- Pull is invoked when data queue size < highwater mark
- Pull pushes data in; if a pending read exists, it is fulfilled immediately
- If no pending read, data goes to the queue
- If enqueued data exceeds what the first pending read needs, excess goes to queue;
  remaining pending reads drain against queued data

```
        +----------------+
        | pull algorithm | <------------------------------------------+
        +----------------+                                            |
                |                                                     |
                v                                                     |
        +---------------+                                             |
        | enqueue(data) |                                             |
        +---------------+                                             |
                |                                                     |
                v                                                     |
      +--------------------+       +-------------------+              |
      | has a pending read | ----> | has data in queue |              |
      +--------------------+  yes  +-------------------+              |
                |                     |      no|                      |
              no|                     |        v                      |
                v                     |  +----------------------+     |
       +-------------------+    yes   |  | fulfill pending read |     |
       | add data to queue | <--------+  +----------------------+     |
       +-------------------+                    |                     |
                       |                        |                     |
                       |                        v                     |
                       |    +-----------------------------+     no    |
                       +--> | is queue at highwater mark? | -----------
                            +-----------------------------+
                                      yes |
                                          v
                                        (done)
```

On `reader.read()`:

- Queue has data -> fulfill immediately; if queue drops below HWM, call pull
- Queue empty -> add to pending read queue; if below HWM, call pull

```
    +---------------+
    | reader.read() |
    +---------------+
           |
           v
   +-----------------+       +------------------+       +---------------------+
   | queue has data? | ----> | add pending read | ----> | call pull algorithm |
   +-----------------+  no   +------------------+       +---------------------+
           |
       yes |
           v
    +--------------+
    | fulfill read |
    +--------------+
           |
           v
         (done)
```

**WARNING**: Source can push data even with no readers and after backpressure signal.
Queue grows unbounded. User code can enqueue via controller reference at any time,
independent of pull algorithm.

### Tee Behavior

Non-standard optimization: branches hold `kj::Rc<Entry>` shared references instead
of copying data. Backpressure to trunk based on branch with most unconsumed data.

```
   +----------------+
   | pull algorithm |
   +----------------+
           |
           v          ..........................................................
   +---------------+  .   +---------------------+      +-------------------+
   | enqueue(data) | ---> | push data to branch | ---> | has pending read? |
   +---------------+  .   +---------------------+      +-------------------+
               |      .                                no |    yes |
               |      .       +-------------------+       |  +--------------+
               |      .       | add data to queue | <-----+  | fulfill read |
               |      .       +-------------------+          +--------------+
               |      ............................................................
               |      .   +---------------------+      +-------------------+
               +--------> | push data to branch | ---> | has pending read? |
                      .   +---------------------+      +-------------------+
                      .                                no |    yes |
                      .       +-------------------+       |  +--------------+
                      .       | add data to queue | <-----+  | fulfill read |
                      .       +-------------------+          +--------------+
                      ............................................................
```

Does not completely prevent slow-branch buildup but avoids memory pileup when source
respects backpressure signals.

## Internal ReadableStream

No queue. No pull algorithm. Single pending read only (second `read()` throws).
Backed by `ReadableStreamSource` wrapping `kj::AsyncInputStream`.

Readers try `tryReadSync()` before `tryRead()`. Each read is bounded by the
requested byte count. A memory source can supply both data and EOF directly.
After 256 KiB of synchronous reads it yields before returning more data.

For whole-body reads, both stream implementations can use `tryGetBufferedBody()`
after taking ownership of the native source. The returned view covers all unread
bytes, not just a chunk. Copy the result while the source is alive, before
signaling EOF or resolving a promise. A length hint alone cannot establish EOF.
Memory sources decline the whole-body shortcut above 256 KiB. Splitting a
memory source shares the immutable backing with a separate cursor per branch.

```
    +---------------+
    | reader.read() |
    +---------------+
            |
            v
  +-------------------+      +-----------------------------------+
  | has pending read? | ---> | tryRead() on ReadableStreamSource |
  +-------------------+  no  +-----------------------------------+
        yes |
            v
        +-------+
        | error |
        +-------+
```

## Standard WritableStream

Five algorithms: **start**, **write**, **abort**, **close**, **size**.

`writer.write(data)` invokes write algorithm; promise resolves on completion.
Backpressure signals:

- `writer.desiredSize` -- space remaining before queue full
- `writer.ready` -- promise resolved when backpressure clears; replaced with
  new promise on each backpressure signal

Highwater mark is advisory. Write algorithm must accept calls regardless of
current mark value.

## Internal WritableStream

Backed by `WritableStreamSink` wrapping `kj::AsyncOutputStream`.
`write()` passes directly to sink. Behavior depends on specific sink implementation.

## IdentityTransformStream State Machine

Byte-only (`ArrayBuffer`/`TypedArray`). Single shared class implements both
`ReadableStreamSource` and `WritableStreamSink`.

Compat flag: when enabled, `new TransformStream()` creates Standard TransformStream.
When disabled, `new TransformStream()` aliases `new IdentityTransformStream()`.

| Current State | Event     | Next State    | Action                                |
| ------------- | --------- | ------------- | ------------------------------------- |
| Idle          | `write()` | Write Pending | Hold data; return pending promise     |
| Idle          | `read()`  | Read Pending  | Return pending promise                |
| Read Pending  | `write()` | Idle          | Fulfill read with data; resolve write |
| Write Pending | `read()`  | Idle          | Fulfill read with held data           |

Only one in-flight read or write at a time. `write()` promise won't resolve until
a corresponding `read()`, and vice versa.

## Standard TransformStream

Three algorithms: **start**, **transform**, **flush**.

`write()` -> transform algorithm -> `controller.enqueue(result)` -> readable side queue.
Both sides are full Standard ReadableStream/WritableStream with independent queues and
backpressure. Writes not blocked on reads unless backpressure signals queue full.
Any JS value, not byte-restricted.

## Pipe Loop Selection

Entry point: `writableController.tryPipeFrom(readable)` -- destination selects loop type.

| Readable | Writable | Loop Type | Isolate Lock | Data Restriction |
| -------- | -------- | --------- | ------------ | ---------------- |
| Internal | Internal | kj-to-kj  | Not held     | Bytes only       |
| Internal | Standard | kj-to-JS  | Held         | Bytes only       |
| Standard | Internal | JS-to-kj  | Held         | Bytes only       |
| Standard | Standard | JS-to-JS  | Held         | Any value        |

```
         +---------------------------+
         | readable.pipeTo(writable) |
         +---------------------------+
                       |
                       v
   +------------------------------------------+
   | writableController.tryPipeFrom(readable) |
   +------------------------------------------+
                       |
                       v
           +-----------------------+       +-----------------------+
           | is internal writable? | ----> | is internal readable? |
           +-----------------------+  yes  +-----------------------+
                       |                      no |         yes |
                    no |                         |             |
                       v                    +----+     +---------------+
           +-----------------------+        |          | kj-to-kj pipe |
           | is internal readable? |        |          |      loop     |
           +-----------------------+        |          +---------------+
            no  |           yes |           |
                |               |           |
                v               |           |
         +---------------+      |           v
         | JS-to-JS pipe |      |   +---------------+
         |      loop     |      |   | JS-to-kj pipe |
         +---------------+      |   |     loop      |
                                v   +---------------+
                        +---------------+
                        | kj-to-JS pipe |
                        |     loop      |
                        +---------------+
```

### kj-to-kj

Fully optimized. kj pipes `AsyncInputStream` to `AsyncOutputStream` via kj event loop.
No JS involvement. Data never enters JS heap.

### kj-to-JS / JS-to-kj

Bridges kj::Promise and JS Promise. Entire flow under isolate lock. Data restricted
to bytes (Standard streams may be value-oriented but API provides no way to inspect,
so byte-only is enforced at the bridge).

### JS-to-JS

Pure JS promise chaining under isolate lock. Equivalent to:
`for await (const chunk of reader) { await writer.write(chunk); }`

## Standard-to-Internal Bridge

APIs like `new Response(standardReadable)` were built for Internal streams and use
kj async I/O. Standard ReadableStreams support consumption via the `ReadableStreamSource`
adapter API (same API Internal streams use).

When `pumpTo()` is called on the adapter:

1. Acquires isolate lock
2. Runs read->write promise loop
3. Ends when data exhausted or stream errors
4. If the pump promise is dropped first (e.g. client disconnect), cancels the stream
   (undefined reason) from a waitUntil task, so the source's cancel algorithm runs

## RPC stream length

Readable-stream RPC descriptors carry the remaining identity-byte length separately
from the preferred wire encoding and the pushed byte stream's encoded length. The
receiver installs this metadata on its system stream before constructing either
stream implementation, so length queries do not depend on the push resolving.
Absent metadata preserves the underlying transport's length behavior; known zero
is distinct from unknown, and the metadata retains the full `UInt64` range.

The system source decrements its identity count after decoded reads and copies the
remaining count independently to tee branches. This is sender-provided metadata,
not an exact-total check in the system source: an overrun drops the count, and EOF
sets a retained count to zero even if the source ended short. The TypeScript native
conduit separately enforces its `expectedLength` contract on reads through
that conduit; native pumps bypass it.

Optimized pumps use the underlying transport's length and preserve its length and
EOF checks. They may bypass decoded reads, including for compressed passthrough: they
consume the source's identity count and report zero only after successful
completion, without verifying the advertised decoded length. Identity metadata is
never used as a compressed-byte length. Disturbed and locked streams remain
ineligible for RPC transfer.

## Safety Pattern Catalog

### Pattern: State Machine (`StateMachine<>`)

- **When**: All stream controllers
- **What**: Terminal states (`Closed`, `Errored`) prevent double-close/double-error.
  `PendingStates<>` defers transitions during operations. `ActiveState<>` marks
  operational state.
- **Where**: `util/state-machine.h`

### Pattern: Deferred State Transitions

- **When**: Calling code that may invoke JS callbacks during a read/write operation
- **Why**: JS callbacks can trigger close/error mid-operation; state must not change
  until operation completes
- **How**: `scopedOperation()` returns an RAII guard that increments the operation
  counter and decrements it when destroyed, applying any pending transition when the
  counter hits 0. Call `end()` explicitly only when the caller needs to know whether a
  transition was applied. The guard keeps the counter balanced on exceptions and on
  termination, so prefer it to manual `beginOperation()`/`endOperation()` calls.
- **Entry point**: `deferControllerStateChange()` in `standard.c++`

```cpp
auto operation = controller.state.scopedOperation();
auto result = readCallback();  // May trigger JS that calls close()
if (operation.end()) {         // Apply pending state if counter == 0
  // Notify the lock about the applied transition.
}
```

### Pattern: Consumer Snapshot

- **When**: Iterating over consumers when loop body may trigger JavaScript
- **Why**: JS callbacks during iteration can add/remove consumers, invalidating iterators
- **How**: Copy before iterating

```cpp
auto consumers = ready.consumers.snapshot();
for (auto consumer: consumers) {
    consumer->push(js, entry->clone(js));  // May trigger JS that modifies consumers
}
```

### Pattern: WeakRef for User-Held Handles

- **When**: Handles user code may hold longer than underlying object (`ByobRequest`)
- **How**: Check liveness before use

```cpp
impl.controller->runIfAlive(
    [](ReadableByteStreamController& controller) { controller.maybeByobRequest = kj::none; });
```

### Pattern: Weak Owner Link

- **When**: A controller or controller implementation needs to reach back to its owning
  stream (`ReadableStreamController::setOwnerRef()`, `WritableImpl::tryGetOwner()`)
- **Why**: The owner holds the controller, so a strong back-reference can create a GC
  tracing cycle or keep the stream alive only through its own controller. A raw
  back-reference can also outlive the owner when async cleanup crosses ownership
  boundaries, or dangle mid-call if teardown callbacks drop the last reference and run GC.
- **How**: `ReadableStreamJsController` and `WritableStreamJsController` (owned directly
  by the stream via `kj::Own<...Controller>`) store a `kj::Weak` owner back-link and
  promote it to a strong `jsg::Ref` via `tryAddOwnerRef()` (skipping condemned wrappers)
  across operations that can enter JavaScript. Separate JSG controller objects that can
  outlive the stream (`WritableImpl` in `WritableStreamDefaultController`) store
  `jsg::WeakRef<WritableStream>` and promote via `tryAddRef(js)` for the duration of each
  owner call.

```cpp
ReadableStream::ReadableStream(kj::Own<ReadableStreamController> controller)
    : controller(kj::mv(controller)) {
  getController().setOwnerRef(addWeakToThis());
}

jsg::Ref<ReadableStream> ReadableStreamJsController::addRef() {
  return owner.assertLive().addRef();
}
```

### Pattern: `Rc<Entry>` for Shared Queue Data

- **When**: Queue entries shared across teed stream consumers
- **Why**: Prevents use-after-free when one branch consumes before another
- **How**: `kj::Rc<Entry>` reference counting; `entry->clone(js)` per consumer

```cpp
class Entry: public kj::Refcounted {
    kj::Rc<Entry> clone(jsg::Lock& js);
};
```

### Pattern: Lambda Capture Re-check

- **When**: Lambdas attached to promise continuations that may execute after lock release
- **Why**: Referenced objects may be destroyed between capture and execution
- **How**: Re-acquire references inside lambda; check lock state before use
- **Rule**: NEVER capture raw references that may become dangling. Use `addRef()` or
  re-acquire.

```cpp
auto onSuccess = [this, ref = addRef(), ...](...) mutable {
    auto maybePipeLock = lock.tryGetPipe();
    if (maybePipeLock == kj::none) return js.resolvedPromise();
    auto& pipeLock = KJ_REQUIRE_NONNULL(maybePipeLock);
    // Now safe to use pipeLock
};
```

### Pattern: Pipe-Lock Lifetime

- **When**: A `ReadableStream` is piped to a `WritableStream` (`pipeTo`/`pipeThrough`),
  putting the source's lock state machine into `PipeLocked`
- **Why**: The destination's pipe machinery holds a `kj::Ptr<PipeController>` that points
  into the source's `PipeLocked` lock state. `kj::Ptr` tracks liveness (asserting in
  debug builds): the `PipeLocked` state must not be destroyed while any pointer to its
  `PipeController` remains.
- **Rule**: The source stays `PipeLocked` until the destination's pipe machinery tears
  the pipe down, including while the source's cancel algorithm is invoked. The pipe
  promise may stay pending after that, waiting on the cancel's promise. ONLY the
  destination's pipe machinery may release the lock, and only via
  `ReadableStreamController::releasePipeLock()` _after_ dropping every
  `kj::Ptr<PipeController>` it holds. No `PipeController` operation releases the lock.
  The source's `doClose`, `doError`, `onClose`, and `onError` signal the loop, which
  releases the lock itself.
- **Teardown**: `Pipe::releaseSource()` and `WritableLockImpl::PipeLocked::releaseSource()`
  drop the pointer before releasing the lock. In the internal write loop's asynchronous
  completion handlers and in `drain()`, `Pipe::takeSource()` moves the pointer and a
  reference to the readable into a local so the loop can pop the pipe before releasing
  the lock or settling the promise. `Pipe::checkSignal()` can cancel the source while
  the pipe is still queued. It checks a weak reference after cancellation because the
  cancel callback can re-enter the destination and drain the queue.
- **Keep-alive**: The holder of the `kj::Ptr` also holds a GC-visited
  `jsg::Ref<ReadableStream>` to the source (declared _before_ the `kj::Ptr` so the Ptr
  is destroyed first), guaranteeing the `PipeController` outlives the pointer even if
  user code drops the source stream mid-pipe.

### Pattern: StateListener Self-Destruction Guard

- **When**: Consumer state listener callbacks (`onConsumerClose`, etc.)
- **Why**: Callback may destroy `this` via `owner.doClose()`
- **Rule**: NEVER access `this` after calling methods that may destroy the listener

```cpp
void onConsumerClose(jsg::Lock& js) override {
    KJ_IF_SOME(s, state) {
        s.owner.doClose(js);  // May destroy *this!
    }
    // DO NOT ACCESS *this AFTER THIS POINT
}
```

### Pattern: Weak-ref'd Pipe State

- **When**: Internal stream pipe operations with async continuations
- **How**: `Pipe::State` holds a weak ref to `Pipe`. Rather than holding bare
  references to `Pipe` in the queue, ensures continuations remain safe if the
  pipe is somehow destroyed while operations are pending.

### Pattern: Traced Queue Entries Leave by Move

- **When**: Taking GC-visited entries (promise resolvers, `jsg::Ref`s, `jsg::JsRef`s)
  out of a container that `visitForGc()` iterates, e.g. `drain()` on the internal
  writable controller's `queue`
- **Why**: Once traced, such a handle is weak and stays valid only while it keeps being
  traced through the container. Moving the handle itself makes it strong again
  (`jsg::Data::moveFromTraced`, `jsg::Ref`'s move constructor). Moving the _container_
  (`RingBuffer`, `std::list`) only transfers its storage and leaves every entry weak and
  unreached, so a GC before the entries are settled collects them.
- **Rule**: Move each handle out individually before the entry leaves the container, or
  hold a heap entry in a `jsg::TracedOwn` (as `Pipe` is), which makes the entry's handles
  strong when it moves. A heap entry held through a plain `kj::Own` cannot be made strong at
  all, so such an entry must stay in the container, where it is still traced, while any JS
  can run.

```cpp
while (!queue.empty()) {
  auto promise = kj::mv(queue.front().promise);  // The move makes the handle strong.
  queue.pop_front();  // Pop before settling: settlement can re-enter JS and drain or grow `queue`.
  maybeRejectPromise<void>(js, promise, reason);
}
```

Because `WritableStreamInternalController` pops the front event before settling its promise or
adjusting backpressure, `queue.empty()` can become true while the write loop is still running.
`writeLoopRunning` tracks loop ownership independently of `queue.empty()` so `ensureWriting()`
and the synchronous `write()` fast path do not start a concurrent write loop during re-entry.

On close success or failure, transition the stream and writer lock to their final states
before settling any promise. Settle the close request first, then any pending abort, then
the writer's `closed` and `ready` promises. JavaScript can observe this order through
promise reactions.

### Pattern: Generation Counter

- **When**: `writeLoop()` -- detecting queue modification during async operation
- **How**: Capture generation before async op; assert unchanged after

```cpp
auto check = [expectedGeneration = queue.currentGeneration()]() {
    KJ_ASSERT(queue.currentGeneration() == expectedGeneration);
    return queue.front();
};
```

### Pattern: Promise Resolution Ordering

- **When**: State transitions paired with promise resolution
- **Rule**: Transition state BEFORE resolving promise. Continuations must see
  consistent state.

Settlement can synchronously enter JavaScript, including through cross-request promise
warnings. Move pending requests into local ownership and remove them from the live queue
before settling them. When the consumer remains open, extract entries without moving away
the reusable ring's storage. Cancellation publishes `Closed` first; explicit release publishes
the released reader/writer and unlocked controller first, after checking release preconditions.
Keep the old lock's promises local so callbacks cannot make the outer release clear a new lock.
Destruction without a JS lock clears traced handles in place and leaves the stream locked.

BYOB responses retain their native wrapper while fan-out settles sibling reads. Recheck the
originating read's weak identity after fan-out, and copy any unaligned tail before resolving
the read. Invalidate the read's BYOB handle before settlement; a response may only settle a
request that still occupies its originating queue's front. Do not retain queue, request, or
wrapper-state references across settlement.

A native BYOB response serializes progress updates through fan-out and settlement. Nested
responses to the same request throw before transferring a buffer or publishing bytes, rather
than counting the same destination range twice. The guard clears when the native response
returns, before the wrapper updates its view and invokes `pull()`, so a follow-up response
from that callback sees the new offset and remaining minimum.

Byte responses publish their filled count and typed tail before fan-out. A reservation on the
pending read prevents overlapping enqueue from consuming its destination during fan-out, even
after the JS wrapper explicitly revokes its native handle. Byte fan-out buffers every branch
before settling any read. Draining retires entry offsets and read ownership before settlement,
reacquires consumer state afterwards, and runs again when the response releases its reservation.
Wrapper revocation does not discard accepted bytes or suppress reconciliation and pulling.
Replacement views retain the full destination capacity and previously accepted prefix, so a
short `respondWithNewView()` can be completed by subsequent responses or queued bytes.
Only a consumer's front read can receive its first native BYOB handle. Enqueue revokes an exposed
handle without replacing it; the pending read continues through queued bytes. Exposing a handle
that has not been revoked absorbs older queued bytes before accepting another response.

Closing byte consumers use the same drain in EOF mode, without consuming the close sentinel or
creating BYOB handles. Whole-element results below the minimum are delivered with `done: false`.
Legacy short typed EOF completes a read pending at close with its whole-element prefix (possibly
empty) and `done: false`. A fresh read at a fractional EOF returns an empty done view. A fractional
queued tail can still follow a read that met its minimum, and a later byte-sized read can consume
it. Response reservations delay the terminal transition until fan-out releases them, including
when no queued bytes remain. Cancellation discards partial progress before returning an empty
done view.

```cpp
void doClose(jsg::Lock& js) {
    state.transitionTo<StreamStates::Closed>();           // State changes NOW
    maybeResolvePromise(js, locked.getClosedFulfiller()); // Schedules microtask
}
```

### Pattern: Private Operation Results

- **Reference**: `AllReader` in `standard.c++`
- **Ownership**: The operation is a `jsg::Wrappable`. Every read, cancel, and completion
  continuation independently retains a GC-visited `jsg::Ref` to it; the returned promise
  settling does not imply that the underlying work has finished.
- **Completion**: `loop()` returns `jsg::Promise<void>`, not the buffered payload. Promise
  adoption can invoke JavaScript, so buffered parts and their aggregate size remain local to
  the operation and completion notifications carry no data.
- **Consumption**: `takeParts()` requires this operation's `Closed` state and rejects repeat
  consumption. It verifies that the private parts match the recorded total before transferring
  ownership. Final copying checks both each part's bounds and that the output is filled exactly.

### Pattern: Native Read Ownership

- **When**: An Internal controller starts an asynchronous native read or pipe pump
- **Why**: A pipe can release its lock and transfer or cancel its source while the read is pending
- **How**: The KJ read promise owns both a `kj::Rc<ReadableStreamSource>` and its non-sandbox
  destination buffer until completion or cancellation. JS-heap continuations do not own the
  pending read's buffer. Copy bytes into JS buffers only under the isolate lock after validating
  the destination. A retained BackingStore alone does not grant sandbox memory access.
- **Pumps**: `PipeLocked::tryPumpTo()` attaches a shared source claim to the KJ promise until
  the pump completes or is canceled. The controller can close or error and drop its own claim
  while the pump is waiting for a sink write.
- **Transfers**: Move the existing shared source claim directly when detaching a controller.
  Round-tripping it through `Own` and another `Rc` would add a recursively destroyed ownership
  layer on every transfer. `preventCancel` preserves the native read and source; ownership must
  not change that behavior. Socket handoffs (`Socket::detachStreams()`) rely on detaching with
  `IgnoreDisturbed::YES` and immediately force-canceling the source even while a read is pending.
- **Teeing**: `EncodedAsyncInputStream::tryTee()` declines while its `canceler` is non-empty so
  it never moves `inner` into `kj::newTee()` while an async read still references it, and
  `ReadableStreamInternalController::tee()` rejects when `readPending && state.is<Readable>()`.

## Cross-Request Model

Multiple requests share one isolate via green threads. When one request yields for
I/O, another may run. `SetPromiseCrossContextResolveCallback` defers promise reactions
to the correct request context.

Stream code interacts with this via:

- `ioContext.addFunctor()` -- binds continuations to correct `IoContext`
- `IoOwn<>` -- ensures objects accessed from correct context
- Promise context tagging -- all promises tagged with originating `IoContext`;
  reactions deferred if tag doesn't match current context
