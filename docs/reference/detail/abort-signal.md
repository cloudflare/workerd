# AbortSignal internals: cancellation hooks and the cross-request model

This document describes how `api::AbortSignal` (`src/workerd/api/basics.h`) delivers aborts
to native (C++) consumers, and which primitive to use when hooking work to a signal. It is
aimed at runtime code; the JS-visible behavior follows the WHATWG DOM spec.

## State model

An `AbortSignal` is a plain JS-heap object. Its abort state — `maybeAbortException` (a
`kj::Exception` derived from the abort reason) and `reason` (the JS value) — requires no
`IoContext` to create or read. Consequently:

- `new AbortController()`, `AbortSignal.abort()`, and objects that allocate signals (e.g.
  `WritableStream`, `request.signal`) work at global scope, during module evaluation.
- A single signal may be created in one request, observed in another, and aborted from a
  third (or from outside any request). JS-visible effects of an abort (state, events) happen
  synchronously in whichever context triggers it.

What *does* involve I/O — cancelling KJ promises, notifying RPC peers — is handled through
per-registration cells bound to the registering request, described below. The cells, the RPC
clones and a received signal's subscription are held by the signal's `AbortSignalHandle`
(`src/workerd/api/abort-signal-handle.h`), which the signal makes the first time it needs one: a
signal that only JavaScript uses has none.

## Choosing a primitive

| You have...                                                    | Use                                     |
| -------------------------------------------------------------- | ---------------------------------------- |
| A `kj::Promise` to cancel on abort                               | `signal->wrap(js, promise)`               |
| A KJ-side object needing promise wrapping + a cancel callback | `signal->newCanceler(js)` + `AbortableImpl` |
| A native callback to run on abort, in your request's context  | `signal->addAbortAction(js, fn)`          |
| A JS-heap reaction (no IoContext involvement)                 | `signal->addAbortAlgorithm(js, fn)`       |

All four are no-ops (or immediate, see below) for `NEVER_ABORTS` signals, and all native
variants require an active `IoContext` at registration time.

### `wrap(js, promise)`

Returns a promise that rejects with a `kj::Exception` derived from the abort reason when the
signal aborts. If the signal is already aborted, the returned promise rejects immediately the
same way — indistinguishable from an abort arriving right after wrapping. Callers that want
to surface the JS reason with value identity (e.g. `fetch`) should pre-check `getAborted()`
and use `getReason()` themselves.

### `newCanceler(js)`

Returns `Cancellation{canceler, registration}`:

- `canceler` is a solely-owned `ReleasingCanceler` (`src/workerd/util/canceler.h`): wrap I/O
  promises through it, register `ReleasingCanceler::Listener`s for cancel callbacks. Its
  destructor *releases* (never cancels) still-wrapped promises; a `Listener` registered
  after cancellation fires immediately.
- `registration` keeps the canceler hooked to the signal. **Destroy the registration before
  the canceler** (declare it after the canceler member): the signal reaches the canceler by
  reference, valid only while the registration exists.

### `addAbortAction(js, fn)`

Registers `fn(js, exception)` to run at most once when the signal aborts, always under the
isolate lock, always in the IoContext current at registration time:

- Abort triggered in that context: `fn` runs synchronously during the abort.
- Abort triggered elsewhere (another request, or no request): delivery is deferred into the
  owning context via `IoCrossContextExecutor::tryExecute` and runs on its next turn (for an idle
  actor, its next event). The deferred task re-takes the registration slot on arrival, so a
  consumer that went away in the meantime turns the delivery into a guaranteed no-op.
- Owning context destroyed before delivery: the delivery is dropped — everything the action
  wanted to touch dies with the context.
- Owning context belongs to an idle actor whose onHibernate event starts before delivery: the
  event drops the delivery. The event precedes the actor's shutdown, and the embedder hands that
  actor instance no later event, so the context runs no JavaScript after the onHibernate handler,
  though it lives on until the shutdown (see `Worker::Actor::runOnHibernate()`). Later requests
  start a new instance, with a new context.

Dropping the returned handle (safe from any thread) guarantees `fn` never runs again, so
`fn` may capture plain references whose lifetime the holder ties to the handle. Every native
registration path funnels through it, so it is also where those paths arm the RPC abort
subscription for deserialized signals. Listeners and re-serialization arm it too (see "Signals
received over RPC").

`ExecProcess`'s kill-on-abort is the canonical direct consumer.

### `addAbortAlgorithm(js, fn)`

The DOM spec's "add an algorithm to signal's abort algorithms", for reactions whose state
lives entirely on the JS heap. Runs under the isolate lock in *whichever* context triggers
the abort, before the `abort` event is dispatched; never runs for synthetic
`dispatchEvent('abort')` calls. The handle holds only a `jsg::WeakRef` to the signal and must
be dropped under the isolate lock. Capture JS-heap objects weakly (`JSG_THIS_WEAK`) unless
the signal genuinely should keep them alive: algorithms are owned and GC-visited by the
signal, so a strong capture makes a long-lived signal retain the captured object.

`addEventListener`'s `{signal}` option is the canonical consumer.

## Abort sequence

`triggerAbort` maps 1:1 onto the spec's "signal abort":

1. Record the abort reason (and exception) on this signal.
2. Record it on every not-yet-aborted dependent signal (`AbortSignal.any()` results), before
   any events fire anywhere.
3. Run this signal's abort steps: abort algorithms (FIFO, then emptied) → native
   registrations (routed per owner as above) → RPC clones (reason serialized once) → fire
   the `abort` event → drop all listeners.
4. Run each collected dependent's abort steps, unlinking it from any remaining sources.

What a listener's exception does depends on the `spec_compliant_dispatch_exceptions` compat
flag. Under it, as the spec requires, the exception is reported, the remaining listeners and
steps still run, and `abort()` does not throw. Without it, the first listener exception ends
the dispatch and propagates out of `abort()`: the listeners are still dropped, but the
dependents' abort steps don't run, although step 2 has already marked them aborted.

## Lifetime and reclamation

Native and RPC registrations are `kj::Arc`'d cells: an immutable
`IoCrossContextExecutor` plus a mutex-guarded slot holding the context-bound payload. The
consumer-side RAII handle clears the slot from any thread; because handles are attached to
request-owned objects (the wrapped promise, the `AbortableImpl`, ...), IoContext teardown
reclaims payloads automatically without touching the signal. Empty or defunct-context cells
are swept on the next registration, bounding a long-lived signal's footprint by its live
registrations (asserted by `crossRequestRegistrationChurn` in
`src/workerd/api/tests/abortsignal-test.js` via `getNativeRegistrationCountForTest()`).

Cells hold no JS-heap references and need no GC visitation; abort algorithms do, and are
visited by the signal.

Deferred deliveries of one abort share a single copy of its exception, and its RPC clones
share one serialized reason. Deliveries can wait in an idle actor's queue until its next
event, so each copy counts as external memory until its last delivery is done (asserted in
`src/workerd/api/abort-signal-test.c++`).

## Signals received over RPC

`AbortSignal` is a DOM/Fetch API with no standard RPC specification. Under `enable_abortsignal_rpc`
(on by default for compatibility dates from 2027-01-12; `disable_abortsignal_rpc` turns it off),
passing one over JS RPC creates a linked clone on the receiver (in either direction, nested in
values/`Request`s, or across hops) with standard local abort semantics, structured-cloned reasons
(falling back to a fresh `DataCloneError` so `abort()` never throws), no session-lifetime
extension, post-call delivery for actors, and no implicit abort on sender disconnect.

The `DataCloneError` fallback covers aborts sent over an existing link. A signal that is already
aborted when it is serialized carries its reason inline, written by the call's own serializer, so
the reason follows the rules for any other RPC argument: a function or `RpcTarget` arrives as a
stub, and a value RPC can't send, such as a Symbol, fails the call with a `DataCloneError`.

A deserialized signal's pending abort reason arrives through a mutex-guarded, atomically
refcounted box (`ExternalPusherImpl::PendingAbortReasonBox`) written by the receiving
request's RPC machinery and readable from any context — so `getAborted()`/`getReason()`
answer correctly even for signals that crossed request boundaries before the abort was
processed. Deserializing a pending reason caches it on the signal's handle so repeated reads of
`signal.reason` and `throwIfAborted()` preserve object identity. Actually *reacting* to the
abort (running `triggerAbort`) requires the subscription armed via `subscribeToRpcAbort()`,
which happens automatically when an `abort` listener, `onabort` handler, or any native
registration is added, or when the signal is re-serialized for another RPC (so its new clone
receives the abort). While an `awaitIo()` delivery is armed on an unaborted signal,
`PendingAbortReasonBox::deliveryPending` hides the box from synchronous polling until the
callback enters the receiving context (respecting its input gate, such as an actor's
`blockConcurrencyWhile()` critical section) and runs `triggerAbort()`. That prevents JS from
observing `signal.aborted === true` before registered listeners and abort algorithms run.
Only the receiving request's context can arm the subscription — the underlying promise belongs
to that context — so arming requested from any other context is routed there through the
signal's `IoCrossContextExecutor` and takes effect on that context's next turn (for an idle
actor, its next event); the signal queues at most one such request. If the receiving IoContext
is destroyed, or its idle actor's onHibernate event starts, first, the routing is dropped and
any armed continuation's RAII `DeliveryGuard` clears `deliveryPending` from any thread: no
delivery is possible anymore, and polling resumes seeing any abort the peer delivered into the
box (while a signal whose trigger capability is dropped without an abort never aborts).
Registrations made after that point observe a delivered abort through the already-aborted
pre-checks instead.

A received signal that is re-serialized (echoed back as a result, or forwarded to another call)
relays its abort to the new clone through the receiving context: its subscription delivers the
abort there, and its own trigger for the new clone belongs to that context too. So the relay
lasts as long as the receiving IoContext does. For an actor, that is the actor's lifetime, and an
abort sent long after the call still reaches the echoed or forwarded clone. For a stateless
request, it ends with the request: once a stateless callee has returned and its request has
ended, its echoed or forwarded clones no longer follow later aborts, though they still report an
abort the callee received before that. Keeping the relay after the request would mean holding
trigger capabilities outside any IoContext.

### Session membranes

Serializing a signal calls `ExternalPusher.pushAbortSignal()` on the receiver, returning a
`signal` capability (embedded in the serialized payload so the receiver recognizes it via
`abortSignalSet.getLocalServer()`) and an `AbortTrigger` capability (kept by the sender to deliver
a later abort). Every JS RPC membrane (`CompletionMembrane`, `RevokerMembrane`, and
`AttachmentMembrane`) passes `redirectPushAbortSignal()` (`src/workerd/io/external-pusher.h`):

- `trigger` crosses unwrapped, so holding it never keeps a session open and ending a session does
  not revoke it.
- `signal` is wrapped in `DetachedMembraneWrapper`, sharing the membrane's lazily allocated
  `rootPolicy()` so Cap'n Proto still unwraps it on the way back in without holding a reference to
  the session membrane.
