# WritableStream, WritableStreamDefaultWriter, WritableStreamDefaultController

An informal specification of the JS-backed writable stream classes as
implemented in workerd, derived from — and kept in lockstep with — the test
suite in this directory. **The tests are the normative artifact.** Both the
C++ implementation (`src/workerd/api/streams/writable.{h,c++}` over
`standard.c++`'s `WritableImpl`/`WritableStreamJsController`) and the
TypeScript implementation (`src/per_isolate/webstreams/writable.ts`, behind
the `TS_WEB_STREAMS` autogate) are covered.

The suite COMPLEMENTS WPT (`//src/wpt:streams` runs writable-streams/
against both implementations): behaviors WPT already asserts identically on
both sides are not duplicated here. The WPT C++ expectedFailures for
writable-streams/ in `src/wpt/streams-test.ts` (aborting ×11,
bad-strategies ×2, bad-underlying-sinks ×2, constructor ×2, floating-point
×3, start ×1) seeded the ledger below; probing showed several "failures"
(the aborting.any family) come from testharness strictness while the
underlying behaviors are parity — those parity pins live in
`abort-matrix.js`.

## The startedness model (root of several divergences)

C++ invokes sink algorithms synchronously from `writer.write()`/`close()`
(without `pedantic_wpt`; with it they are deferred a microtask, which does
NOT change the outcomes below). TypeScript follows the spec's `[[started]]`
gating: no sink hook runs until the start promise has settled in a
microtask. A synchronous `write(); abort();` sequence therefore finds the
write already in flight under C++ (the sink runs; the write fulfills) but
still queued under TypeScript (the sink never runs; the write rejects with
the abort reason).

## Divergence ledger (C++ vs TypeScript)

The Flag off column is what the TypeScript implementation does with
`spec_compliant_streams` off, as the `-ts-compat` cell pins it; the
TypeScript column is the flag on. "as C++" means it reproduces the C++
column.

| # | Area | C++ | TypeScript | Flag off | Pinned in |
| --- | --- | --- | --- | --- | --- |
| 1 | invalid highWaterMark at ctor | TypeError (jsg uint64 conversion messages) | RangeError "Invalid highWaterMark" (spec) | as C++ | `highWaterMarkValidated` |
| 2 | sink.type validation | ignored (pedantic_wpt: RangeError) | RangeError "Invalid underlying sink type" (spec) | as C++ | `sinkTypeValidation` |
| 3 | argument conversion order, every sink member | sink dictionary first, every member in its own order (type, start, write, abort, close), then hwm and its ToNumber, size | strategy first (spec): hwm and its ToNumber, size; then the sink's members in lexicographic order (spec: abort, close, start, type, write) | as C++ | `argumentConversionOrder` |
| 4 | ready at construction (no backpressure) | pending after a microtask, fulfills on a later turn | fulfilled within a microtask (spec) | as C++ | `readyFulfillTiming` |
| 5 | sync start() throw | captured; stream errored, writes reject | escapes the constructor (spec) | as C++ | `newWritableStreamStartError` |
| 6 | abort() on an errored stream | rejects with the stored error | fulfills with undefined (spec) | as C++ | `newWritableStreamAbortError` |
| 6b | concurrent aborts | a fresh promise per abort() call | the same promise for both (spec); both fulfill undefined | as C++ | `concurrentAbortPromiseIdentity` |
| 7 | startedness (see above) | sync write→abort: sink runs, write fulfills; a same-turn mutation/detach/resize of the chunk's buffer after write() is NOT observed by the sink | write still queued: rejected with abort reason; the buffer change IS observed | as C++ | `writableStreamAbortWhileWriting`, `writableStreamAbortWriteClosePending`, `writableStreamPromisesResolvedInOrder`, `writableStreamCloseThrowRejectsPromises`, `abortRejectsOutstandingWriteWithReason`, buffer-lifecycle.js (`chunkMutationVisibility`, `detachAfterWriteTiming`, `resizableGrowAfterWrite`, `resizableShrinkOutOfBounds`) |
| 8 | close hook racing an immediate abort | close hook runs; close+abort reject with its error | close still queued: hook never runs, close rejects with abort reason, abort fulfills | as C++ | `writableStreamCloseThrowRejectsPromises` |
| 9 | queue totals | size() → uint64 (fractions truncate; NaN/negative/±Infinity → TypeError, also for a write after close(), which with an earlier write queued rejects the close too); desiredSize narrowed through `int` (wraps past 2^31) | double arithmetic per spec; invalid size → RangeError "Invalid chunk size", checked only on enqueue: a write after close() rejects alone and the close completes | as C++, up to 2 ** 53 | `floatingPointQueueTotals`, `writableFloatQueueTotal`, `fractionalSizeTruncation`, `invalidSizeReturnRejects`, `invalidSizeAfterCloseRejectsOnlyTheWrite` |
| 10 | signal.reason for reasonless abort() | undefined (pedantic_wpt: AbortError DOMException) | AbortError DOMException (spec) | as C++ | `abortSignalReason` |
| 11 | desiredSize while erroring | queue accounting value (pedantic_wpt: null) | null (spec) | as C++ | `desiredSizeWhileErroring` |
| 12 | non-callable size / released-writer messages | jsg dictionary / "This WritableStream writer has been released." | TS validator / "This writer has been released" | as C++ | `nonCallableSizeThrows`, `releaseLockInsideSize`, `releasedWriterMembers` |
| 13 | releaseLock() with writes still queued | cancels them: queued writes reject with the released-writer error and their chunks are dropped (a C++ deviation — the source of its WPT piping/flow-control release-then-pipe expectedFailures) | spec: release rejects only ready/closed; queued writes stay in [[writeRequests]] and drain on the sink's schedule (a new writer can relock and they still complete — WPT flow-control pins that; behind a never-settling in-flight write they wait forever on backpressure) | as C++ | `cancelWriteOnReleaseLock` |
| 14 | when a promise returned by start() starts the stream | adopts it: a write queued during start reaches the sink before the first marker chained on it | spec (Node agrees): a new promise is resolved with it, so the write reaches the sink after the second marker, whether it was fulfilled on return or later | as C++ | `startPromiseSettledInNewPromise` |
| 15 | a write from inside sink.close() whose size() throws | rejects with size()'s error | TypeError (closing): the close in flight is checked before the erroring state (spec; Node agrees); the close completes either way | as C++ | `sizeConsultedForWriteInsideSinkClose` |
| 16 | null underlyingSink (every other primitive throws TypeError, and a function is accepted with its members read, in both; spec) | accepted as no sink (a WebIDL dictionary) | TypeError 'underlyingSink must be an object' (spec: the argument is typed `object`) | as C++ | `garbageSinkValidation` |
| 17 | (no divergence) the strategy argument converts as a WebIDL dictionary: null means no strategy, a function's members are read, and every other primitive throws TypeError (messages differ) | same | same | no divergence; messages as C++ | `strategyArgumentShapes` (parity) |
| 18 | which error wins when two are possible (a primitive sink's TypeError beats a throwing strategy getter in both; every sink member converts before the type and the highWaterMark are checked, so a non-callable write, TypeError with different messages, or a throwing write getter beats an invalid type, and a non-callable write beats an invalid highWaterMark, in both; spec) | an invalid highWaterMark (TypeError, integer conversion) beats an invalid sink type, pedantic_wpt included | the sink type's RangeError ('Invalid underlying sink type') beats an invalid highWaterMark's (spec) | as C++ | `conversionErrorPrecedence` |
| 19 | close() while a close queued before an abort waits on the sink's abort(): the stream is already errored; through the writer or the released stream (once abort() settles, the queued close rejects with the abort reason and the abort fulfills, in both) | rejects with the abort reason | TypeError 'Stream is already closing': the queued close is checked before the state (spec) | as C++ | `closeWhileQueuedCloseAwaitsAbort` |
| 20 | the controller globals without `streams_enable_constructors` (the constructor throws the same Error in both) | `WritableStreamDefaultController` not exposed, nor the readable and transform controllers | all exposed, as with the flag (the readable suite's #39) | as C++ | `legacyGlobalsStillExist` |
| 21 | the writer's ready when start() succeeds under backpressure | resolved | pending until the backpressure clears (spec) | as C++ | `startSettlementSettlesReady` |
| 22 | the message of a write while the stream's close is queued or in flight | 'This ReadableStream is closed.' | 'Cannot write to a stream that is closing or closed' | as C++ | `writeWhileClosing` |
| 23 | when the close of a standard stream whose sink has no close() completes, without `pedantic_wpt` (with it, C++ completes it a microtask later, as the spec does) | at once: inside close() when the stream has started and nothing is queued or in flight, else inside the settlement of start() or of the write before it; desiredSize is then 0, and a write rejects with 'This WritableStream has been closed.' | a microtask after the close algorithm runs (spec): until then desiredSize is the highWaterMark, and a write rejects as one made while closing (#22) | as C++ | `closeWithoutSinkCloseCompletesAtOnce`, piping's `pipeIntoDestinationClosedBeforePipe` |
| 24 | when a write to a standard stream whose sink has no write() completes, without `pedantic_wpt` (with it, C++ completes it a microtask later, as the spec does) | at once: inside write() when the stream has started, which one without start() has at construction, and nothing is queued, else inside the settlement of start(); desiredSize is then the highWaterMark again. A write queued behind it completes a microtask later | a microtask after the write algorithm runs (spec): until then the write counts against desiredSize | as C++ | `writeWithoutSinkWriteCompletesAtOnce`, `queuedWritesWithoutSinkWriteComplete` |
| 25 | close() of an internal stream (identity, compression, a socket) that has already ended, by a writer acquired since | rejects with the stored error once the stream has errored, and fulfills once it has closed | rejects TypeError, as for any stream that is not writable (spec) | as C++ | `internalCloseAfterEnd` |
| 26 | an internal stream's `ready`, and what releaseLock() does to the writer's promises | resolved when a writer is acquired on an open stream, whatever the backpressure, and when the stream errors; releaseLock() leaves it as it is, and leaves a settled `closed` (of any stream) too | pending under backpressure, rejected as the stream errors, and both replaced by rejected promises at releaseLock() (spec) | as C++ | `internalReadyAcrossRelease` |
| 27 | backpressure of a writable the runtime provides without a highWaterMark (a socket's, a stream received over RPC) | none: no accounting, so `desiredSize` stays 1 and `ready` resolved | the spec's default strategy: highWaterMark 1, each chunk counting 1 | as C++ | sockets' `nativeWritableHasNoBackpressure` |
| 28 | the message of abort() and close() on a locked stream | 'This WritableStream is currently locked to a writer.' | 'Cannot abort a stream that is locked', 'Cannot close a stream that is locked' | as C++ | `lockedStreamMessages` |

Parity worth noting (probed, pinned): the whole in-flight abort matrix —
abort-before-start reason identity on ready/closed, errored-state reason
identity, sink abort suppressed after a bad-strategy error or a
pre-existing controller error (including while a write is in flight),
in-flight write finishing with rejection during abort, an abort during a
slow in-flight write leaving the write to FULFILL, both orders of
`abort()`×`controller.error()` with a fulfilling in-flight write, and the
abort-first order with a rejecting write; sink abort waits for in-flight
start/write/close
(`abort-matrix.js`, `writableStreamAbortTiming`,
`errorRaceWithCloseWritable`); sink hook getters read exactly once at
construction; a later sink write returning a rejected promise rejects
that write, a REPLACED ready, and closed with the sink's error; sink
write/close never run after a start() throw, however the failure
surfaced; ready is replaced as soon as desiredSize reaches 0; a detached
ArrayBuffer is an acceptable chunk (byteLength 0); a coercing
`{valueOf}` highWaterMark is accepted via ToNumber; the user size() runs
with an undefined receiver and one argument; reentrant `writer.write()`
from size() enqueues the inner chunk first; size() is never consulted
for doomed writes (the TS sinks' `willAcceptWrite` invariant), but is
for a write made from inside sink.close() or sink.abort(), which then
rejects (closing / the abort reason); a patched
`Object.prototype.then` getter never fires while settling writer
promises (they resolve with undefined).

## Compatibility flags

| Flag (enable date) | Pinned in main cells | Unflagged side guarded by |
| --- | --- | --- |
| `streams_enable_constructors` (2022-11-30) | yes, in both (the suite's subject; the TypeScript implementation consults it) | `writable-cpp-legacy` and `writable-ts-legacy` cells: ctor throws a flag-pointing Error; `WritableStreamDefaultController` global absent (C++; ledger #20) |
| `capture_async_api_throws` (2022-10-31) | yes | `writable-cpp-legacy-writer` and `writable-ts-legacy-writer` cells (the TypeScript implementation consults it without spec_compliant_streams): double close throws synchronously ("Cannot close a writer that is already being closed") |
| `writable_stream_spec_compliant_writer` (2026-03-24) | yes | `writable-cpp-legacy-writer` and `writable-ts-legacy-writer` cells (the TypeScript implementation consults it without spec_compliant_streams): releaseLock() inside size() does not doom the write; release leaves a resolved ready in place; a new writer's ready follows the stream's start, resolving once it has started (even under backpressure or while erroring) and pending before, until start() settles or the stream errors |
| `workers_api_getters_setters_on_prototype` (2022-01-31) | yes, in both (the TypeScript implementation consults it without `spec_compliant_streams`) | `writable-cpp-legacy` and `writable-ts-legacy` cells (`legacyAttributesAreOwnProperties`): a WritableStream's `locked` and a writer's `desiredSize`, `ready` and `closed`, in that order, are own enumerable, configurable, read-only properties, whose values change, and no prototype has them. DIVERGENCE: TypeScript makes them own accessors, where JSG's are data properties whose getter runs on every read |
| `set_tostring_tag` (pinned in both; the TypeScript implementation consults it) | yes | generic branding; identity suite legacy cells |
| `internal_writable_stream_abort_clears_queue` (2024-09-02) | NOT pinned | internal-impl only (`internal.c++`); unreachable from JS-backed WritableStream |
| `pedantic_wpt` (dateless opt-in) | `writable-cpp-pedantic` cell | flag-off sides are the C++ columns of ledger #2/#10/#11 |
| `enable_weak_ref` | yes, in every cell running the shared modules | none needed: it exposes `WeakRef`, which `gc.js` uses, and changes no streams behavior |

## Assertion catalogue

| Module | Asserts |
| --- | --- |
| `api-surface.js` | writable globals exist; controller not constructable; bare ctor works (full IDL shape is WPT's); the messages of abort() and close() on a locked stream (#28) |
| `construction.js` | ledger #1–#5, #12, #16–#18; fractional and ToNumber-coerced hwm accepted; strategy members read once each (parity) |
| `sink-algorithms.js` | ledger #14; which sink hooks run with what arguments/controller; sync+async hook errors surface on writer promises (#5, #6); size() consulted per write; hook getters read once; second-write rejection fan-out; hooks silent after start throw |
| `write-semantics.js` | chunk identity (subarrays, any JS value via Object.is); multiple pending writes; settlement ordering incl. under abort (#7); queued-write fate at releaseLock (#13); when a write to a sink without write() completes, and a long queue of them (#24) |
| `buffer-lifecycle.js` | chunks never copied/validated: already-detached AB accepted (byteLength 0); post-write() mutation, detach, resizable grow, and shrink-out-of-bounds all observed per the startedness model (#7); size() runs inside write() so queue totals are immune to later detach |
| `close-semantics.js` | close-throw promise fan-out vs abort (#7, #8); double close rejects TypeError; close() while a queued close waits on the sink's abort() (#19); a write while a close is queued or in flight (#22); a close C++ completes at once (#23) |
| `abort-semantics.js` | migrated abort lifecycle: reason propagation, signal event, persistent errored state, in-flight sequencing, outstanding-write startedness, terminal-state interactions (#7) |
| `abort-matrix.js` | probed parity matrix (see above), including controller-error races and sink-hook suppression + signal reason (#10) + concurrent-abort identity (#6b) |
| `backpressure.js` | desiredSize accounting/recovery; ready replaced at capacity; WPT floating-point scenarios and invalid sizes, incl. after close() (#9); erroring desiredSize (#11) |
| `reentrancy.js` | size()-reentrant write ordering; releaseLock inside size (#12; flag-gated, cf. legacy-writer); controller.error inside write hook; doomed-write size skip; size receiver/arity; size() consulted for a write from inside sink.close() (#15) and sink.abort() |
| `then-interceptors.js` | then-getter never fires on writer promise settlement |
| `gc.js` | pending write survives gc() with all user refs dropped (--expose-gc); a stream that has closed, been aborted or errored (by its controller, or by a rejected write) releases its underlying sink, at once when its controller errors it while start() is still pending, while an open one keeps it (WeakRef-checked; parity), with the sink algorithms already optimized (both main cells set early Maglev tier-up flags) |
| `legacy-ctor-gate.js` | fully-unflagged, C++ and TypeScript: ctor Error, the sink converting before the flag is checked (parity), + the controller global (absent in C++; ledger #20) |
| `legacy-writer.js` | pre-flag writer semantics (see Compatibility flags) |
| `data-volumes.js` | write-side volumes: 4096 × 16 B writes, single 1 MiB write, 1 MiB / 8 MiB chunked with writer.ready honored; the sink verifies the continuous prime-modulus pattern as chunks arrive |
| `pollution.js` | prototype pollution neither implementation observes: Object.prototype resolvers never reach the writer's settled ready/closed promises; omitted dictionaries read nothing from Object.prototype |
| `unhandled-rejection.js` | a writer's ready and closed promises are marked handled where they are made (on a writable stream, under backpressure, while erroring, on an errored stream; ready replaced at capacity; either replaced at release once settled): rejected with nothing looking at them, they report no unhandledrejection (parity) |
| `released-writer.js` | every member of a released writer: write(), abort() and close() reject, desiredSize throws, ready and closed reject with the release's error, all with the released-writer TypeError (#12); a second releaseLock() does nothing |
| `internal-streams.js` | an internal stream's close() once it has ended (#25); its writer's promises across releaseLock() and a new writer's ready under backpressure (#26) |
| `transfer.js` | structuredClone() rejects DataCloneError for a stream (the message diverging: C++ names the RPC-only serialization), its controller and its writer; `{ transfer }` rejects TypeError (transferable streams unimplemented) |
| `which-impl.js` | implementation + pedantic detection |
