# ReadableStream (default), ReadableStreamDefaultReader/Controller

Informal specification of the value-oriented ReadableStream as
implemented in workerd, derived from — and kept in lockstep with — this
suite. **The tests are the normative artifact.** Byte streams
(type:'bytes', BYOB) belong to the readable-byte suite; the pipeTo/
pipeThrough matrix belongs to piping/.

The suite COMPLEMENTS WPT (`//src/wpt:streams`). Probing the C++
expectedFailures showed many root-cause to a handful of construction
divergences (hwm Infinity rejection, validation order) rather than
behavioral gaps; the reentrancy family is mostly parity at finite hwm.

## Divergence ledger (C++ vs TypeScript)

| # | Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- | --- |
| 1 | null underlyingSource (every other primitive throws TypeError, and a function is accepted with its members read, in both; spec) | accepted as no source (a WebIDL dictionary) | TypeError 'underlyingSource must be an object' (spec: the argument is typed `object`) | `garbageSourceValidation` |
| 2 | ctor argument conversion order, every member of a default source (a byte source's is the readable-byte suite's #39) | the source first, every member in its own order (type, autoAllocateChunkSize, start, pull, cancel, expectedLength), then the strategy: hwm and its ToNumber, size | the strategy first (spec): hwm and its ToNumber, size; then the source's members in lexicographic order (spec: autoAllocateChunkSize, cancel, expectedLength, pull, start, type) | `argumentConversionOrder` |
| 3 | invalid hwm (-1/NaN) + Infinity | TypeError; Infinity REJECTED (integer conversion) — root cause of many WPT reentrant/errors failures | RangeError; Infinity accepted (spec) | `highWaterMarkValidated` |
| 4 | pull counts (hwm 1, enqueue-in-pull) | 1,1,3 — first read served from queue without pull, deferred pulls batch | 1,2,3 (spec: pull after start and every read) | `pullCountShape` |
| 5 | pull on reading the LAST queued chunk | no pull | pulls (spec) | `pullOnLastChunkRead` |
| 6 | sync start() throw | captured; stream errored | escapes constructor (spec) | `syncStartThrow` |
| 7 | reader.closed after releaseLock | SAME promise object, settled state kept | REPLACED with TypeError 'This reader has been released' (spec) | `closedReplacedOnReleaseAfterClose`/`...Error` |
| 8 | size() errors stream then throws/returns Infinity | enqueue swallows | enqueue rethrows / RangeError (spec) | `sizeErrorsStreamThenThrows`/`...ReturnsInfinity` |
| 9 | invalid size() return (NaN/-1) | enqueue returns normally, stream errored (ds null); DEFECT: subsequent read() spins the isolate synchronously (unpinnable) | enqueue throws RangeError 'Invalid chunk size', reads reject same (spec) | `invalidSizeReturnValue` |
| 10 | queue total-size math | integer-ish: saturates (maxSafeInt shape -2,-1,1,0), fractional sizes truncate to 0; DEFECT: reading a fractional-size chunk spins the isolate | full double-precision per spec (all four WPT shapes), a total rounded below 0 clamped to 0 at each dequeue (a branch's own total for a tee branch), a residue above 0 kept | `queue-math.js` (6 tests) |
| 11 | tee cancel composite | source cancel gets ONLY the pair-completing branch's reason; first branch's cancel promise fulfills immediately | AggregateError of every branch's reason, in the order they cancelled (identity; intentional divergence from spec's array — tee is N consumers on one queue, the last to leave cancels the source); LONE branch cancel promise PENDS until the other cancels or the source ends (closes with every other branch drained to the close, or errors; spec) — never await a lone branch cancel on an open source | `teeCancelReasonComposite`, `teeCancelReverseOrder` |
| 12 | from(string) | iterates per code unit ['h','i'] | single chunk ['hi'] (spec: throws — both diverge from spec) | `fromString` |
| 13 | async-iterator prototype | exposes constructor + next/return; class string 'ReadableStreamAsyncIterator' (writable) | next/return only; class string 'ReadableStream AsyncIterator' (non-writable; WebIDL) | `iteratorPrototypeShape` |
| 14 | read() inside size() | in-flight chunk fed DIRECTLY to the reentrant read | chunk queued; the NEXT enqueue bypasses the queue into the reentrant read (spec) — deliveries swapped | `readInsideSize` |
| 15 | adopted body stream lock after consumption | released | kept locked | `bodyIdentityAndLockCoupling` |
| 16 | when a read waiting on enqueue()/close() looks up `then` on its result (once per read in both) | after the call has returned | inside the call, as it resolves the read (spec; Node agrees) | `thenGetterTimingForWaitingRead` |
| 17 | close-twice / enqueue-after-close / size-not-function / from-return validation messages | own texts | own texts | `closeTerminality`, `sizeMustBeFunction`, `fromReturnValidationMessages` |
| 18 | error() while a close() is still pending (chunks queued) | ignored: the requested close is final, desiredSize is already 0 and the chunks drain to a clean close | desiredSize is hwm minus the queued chunks (-1) until the error, then the stream errors (spec: close() only requested the close, the state is still "readable"): chunks discarded, reads/closed reject, desiredSize null | `errorAfterCloseWithQueuedChunk` |
| 19 | controller held, stream dropped and collected | the controller does not keep its stream alive: its consumer leaves the queue, enqueue() drops the chunk silently, desiredSize stays at the high-water mark (no backpressure for a producer holding only the controller) | the controller references the stream (spec [[stream]]): enqueues count, desiredSize 4 → 0 | `controllerOnlyHeldStreamLiveness` |
| 20 | pull() after both tee branches are collected (controller held) | keeps pulling for consumers that no longer exist; DEFECT: a source that enqueues on every pull runs until the stream closes | the source is released: pull() is never called again (the parity half — enqueue drops, desiredSize at the high-water mark, close() as ever — is `teeBranchesCollected`) | `teeBranchesCollectedPullStops` |
| 21 | body consumption of a default source or a TransformStream readable that delivers more than its declared `expectedLength`, or closes short of it | returns everything (consumption ignores the declaration) | rejects with RangeError 'stream delivered more bytes than its declared expectedLength' and cancels the stream with it: a source's cancel() gets the error, and a TransformStream's writable errors with it; closing short rejects with RangeError 'stream delivered fewer bytes than its declared expectedLength', with nothing left to cancel (the declaration is the exact-total contract the byte and native sources already enforce) | `transformExpectedLengthOverflow`, `sourceExpectedLengthOverflow`, `expectedLengthUnderflow` |
| 22 | async-iterator next() interleavings where WebIDL clears the ongoing promise | every call strictly serialized: a next() from a continuation registered on an earlier next() still waits for the queued ones, and one queued behind return() reports done; after a next() rejects, later next() and return() calls reject with the same error | spec: that next() reads ahead of the queued one (n2 'c', n3 'b') and ahead of a queued return() (reads data; the return still cancels); after a next() rejects, the iterator is finished: later next() calls report done and return() resolves done, each running its steps at once (this last shape is among the WPT async-iterator.any C++ expectedFailures; the read-ahead shapes are derived from the WebIDL algorithm) | `nextFromEarlierContinuationReadsAhead`, `nextFromEarlierContinuationBeatsReturn`, `nextAfterRejectedNextIsDone`, `thenGetterPerIteratorReturn` |
| 23 | when a promise returned by start() starts the stream | adopts it: the first pull runs before the first marker chained on it | spec (Node agrees): a new promise is resolved with it, so the pull runs after the second marker, whether it was fulfilled on return or later | `startPromiseSettledInNewPromise` |
| 24 | then-getter fires on the result of an async-iterator `next()` made while another is still pending | once | twice: the `next()` settles by adopting the promise of the step it waited for (WebIDL; Node agrees) | `thenGetterPerIteratorNext` |
| 25 | async-iterator `next()`/`return()` called with a `this` that is not a stream's iterator | throws TypeError synchronously | returns a promise rejected with TypeError (WebIDL) | `iteratorMethodsRejectForeignThis` |
| 26 | then-getter fires on the result of an async-iterator `return()` on a finished iterator (its last next() reported done or rejected) | once after done (Node agrees, also after a rejection); after a rejection, `return()` rejects instead (#22) | twice: the return steps resolve with a result object of their own, and `return()` resolves the caller's promise with another (WebIDL) | `thenGetterPerIteratorReturn` |
| 27 | from(ArrayBufferView) | a typed array iterates element by element (`Uint8Array [1,2,3]` gives 1, 2, 3); a DataView is rejected (spec) | one chunk, the view itself, as for a string (#12) | `fromArrayBufferViewIsOneChunk` |
| 28 | from() iterator protocol edges | reads `value` of an async iterator's final result; a sync iterator whose value rejects (not done) is left open; the `value` of a sync return() result is not resolved; a non-callable `next` ends the stream; DEFECT: a throwing `return` getter's error escapes into the I/O context as an uncaught exception and fails the request, whether or not the cancel's promise is handled (unpinnable) | spec (WebIDL async_sequence + ECMA-262 async-from-sync): only `done` of the final result; the sync iterator is closed through return(); the return() result's value is resolved (a rejection rejects the cancel); the read rejects with TypeError; the cancel rejects | `fromIteratorProtocolEdges`, `fromCancelReturnLookup` |
| 29 | when a sync iterable's from() reads and cancels settle, relative to an async iterator whose next()/return() returns a settled promise | one tick earlier; a throwing next()/return() in the same tick | two ticks earlier, and a throwing one in the same tick: the async-from-sync continuation is reacted to directly, not through "a promise resolved with" it (the spec lands both on the same tick, and a throwing sync one two ticks later); intentional, sparing two microtasks and a Promise.prototype.then lookup per chunk | `fromSyncIterableSettlesEarly` |
| 30 | close() inside size() while chunks are still to be read (no tee: a chunk queued; tee: every branch behind the close) | the in-flight chunk is dropped (the transform suite's ledger #10 shows the same through writer.close()) | the close is only requested and the chunk is still readable: every branch reads it (spec without a tee; Node agrees there). With a tee the chunk reaches every branch or none: one already drained to the close drops it for all (parity, `closeInsideSizeTeeDrainedBranch`) | `closeInsideSizeWithQueuedChunk`, `closeInsideSizeTeeBranchesBehind` |
| 31 | (no divergence) the strategy argument converts as a WebIDL dictionary: null means no strategy, a function's members are read, and every other primitive throws TypeError (messages differ) | same | same | `strategyArgumentShapes` (parity) |
| 32 | which error wins when two are possible (a primitive source's TypeError beats a throwing strategy getter in both; every source member converts before the type and the highWaterMark are checked, so a non-callable pull, TypeError with different messages, or a throwing pull getter beats an invalid type, and a non-callable pull beats an invalid highWaterMark, in both; spec) | an invalid highWaterMark (TypeError, integer conversion) beats an invalid type and a non-callable size | an invalid type and a non-callable size (TypeError) beat an invalid highWaterMark (spec) | `conversionErrorPrecedence` |
| 33 | (no divergence) the stream tee() leaves behind (teed directly, a branch teed again, a Response body teed or cloned) is disturbed at tee(): bodyUsed is true from then on, and the Response constructor rejects the stream (the spec disturbs it at the tee's first read, so a teed byte stream such as a Response body stays undisturbed until a branch reads) | same | same | `teedStreamIntoResponse`, `bodyUsedAfterBodyTee` (parity) |
| 34 | autoAllocateChunkSize on a default source, which does not use it (both convert it and expectedLength as on a byte source, with no zero check, spec: expectedLength as a uint64, 'abc' and -1 TypeError with different messages; a fraction of autoAllocateChunkSize truncates, and 0 is accepted) | autoAllocateChunkSize as an int: -1, 'abc', NaN and Infinity accepted; 2 ** 31 and up TypeError 'Value out of range' | autoAllocateChunkSize as the spec's [EnforceRange] unsigned long long: -1, 'abc', NaN and Infinity TypeError; up to 2 ** 53 - 1 accepted | `byteMembersOnDefaultSource` |
| 35 | the Content-Length of a fork (a tee branch, a branch teed again, the copy `new Request()` makes) of a default source declaring `expectedLength`, made before any read (made after a read, the fork and its own forks go out chunked in both, and a read on one branch leaves its unread sibling as it was) | none: tee branches never carry a length, so they go out chunked | the declared length: the stream's total, all still to come | `forkBeforeReadKeepsDeclaredLength`, `forkAfterReadSendsChunked` |
| 36 | the length a default or byte source declaring `expectedLength` reports once read from, to the consumers that take a partly read stream (JS RPC, KV `put()`, R2 `put()`; `fetch()` and `Response` reject one in both) | DEFECT: its declared total, whatever has been read (`ReadableStreamJsController::tryGetLength` reports the source's `expectedLength` as is): the receiver is promised more bytes than are left, and its read fails with 'Network connection lost.' | none: RPC and KV send the rest chunked, and R2 `put()`, which needs a length, rejects with TypeError 'Provided readable stream must have a known length (request/response body or readable half of FixedLengthStream)' before sending | `readableLength` in `src/workerd/api/tests/js-rpc-streams-crossflag-test.js` (RPC; no consumer in this suite takes a partly read stream) |
| 37 | a response whose body (a default source or a TransformStream readable) declares `expectedLength` and is compressed on the way out by `Content-Encoding: gzip` | DEFECT: the uncompressed length is kept as the Content-Length (`ReadableStreamJsController::tryGetLength` ignores the encoding, which a FixedLengthStream's does not), so the compressed body falls short of it: the reader fails with 'Network connection lost.' | no length for an encoded body, as for a FixedLengthStream in both: the response goes out chunked and decodes in full | `compressedResponseDropsDeclaredLength` |
| 38 | what a default source pumped into a native sink (an outgoing request or response body) is canceled with when the destination goes away: the receiver cancels the body, or the client disconnects (both cancel the source, whether the next write fails, the sink reports the disconnect or the pump is dropped; a sink failure that carries a JavaScript error, such as an RPC receiver's cancel reason, gives the source that error in both) | the sink's exception: Error 'Network connection lost.'; undefined when the pump is dropped | DOMException AbortError "The stream's destination was disconnected.", whichever of the three comes first | `goneDestinationCancelsSource` (a failed write; the client-disconnect shapes are pinned in edgeworker's ew-tests) |

Parity worth noting (probed, pinned): pull serialization (never
re-entered); pull/async-start rejection identity; error-undefined
preserved through closed; error() twice / after a completed close are
no-ops (a close still pending is ledger #18);
desiredSize lifecycle (1 → 0 close, null error, 0 cancel) and
enqueue-skips-queue-with-pending-read; cancel-with-pending-pull; cancel
reason identity + once; locked-stream cancel rejects without running the
hook; tee error propagation identity to both branches, tee pull-per-read
shape, a branch cancel settling once the others have drained to a
requested close (no source cancel), tee backpressure following the slowest branch (a push source
stalls both branches on an idle one; the spec's per-branch queues would
not), tee after partial read; the tee-reentrancy crash regressions;
from() cancel plumbing identity through return(), and its iterator
protocol: `next` read once at from() and called without arguments, a
sync result's `done` read before `value`, method lookups as plain gets
(no Proxy `has` traps), function iterables accepted and non-string
primitives rejected, return() read once per cancel with a null return()
treated as absent; the first
async-iterator next() pulling synchronously, and a next() from the
pull() it runs reading right behind it; async-iterator
protocol interleavings (return/next no-await; the WebIDL
ongoing-promise shapes are #22); chunks held BY REFERENCE
(mutation visible, identity) + detach-while-queued observed; and the
ENTIRE integration surface except #15, #21, #35 and #37: body chunk normalization
(messages included: 'This ReadableStream did not return bytes.'), a
failing consumer cancelling the source with its error (the cancel's own
rejection then wins) and leaving the stream locked, chunks collectible
while consumption runs (the bytes are copied out), exact assembly across
odd chunk sizes,
disturbed-into-Response and locked-into-Response TypeErrors,
clone-both-read, cancel-body-then-consume 'Body has already been used',
readAll small/big/failed paths, SELF fetch round-trips (fetch body +
Request body, the workerd#5113 shapes, and a Request copied by
`new Request(request)`) with a default source's declared
`expectedLength` as the subrequest's Content-Length, and a default
source or TransformStream readable delivering less than it declared
failing the transfer with 'Network connection lost.', as a request body
and as a response body.

`pollution.js` also asserts that queued streams, native Response bodies, and
cloned bodies expose no internal bridge brands or extraction hooks through
`Reflect.ownKeys`; both implementations still deliver the original bytes.

The ts cell additionally sets the internal-testing
`expose_draining_reader` flag, installing the
`ReadableStreamDrainingReader` global — the bulk-drain conduit the C++
bridge drives to consume TypeScript streams (conduit basics in the
identity suite's draining-reader.js). No such global exists under the
C++ implementation; `draining-reader.js` asserts both sides.

## Compatibility flags

| Flag | Pinned in main cells | Unflagged side |
| --- | --- | --- |
| `streams_enable_constructors` (2022-11-30) | yes (the suite's subject) | `readable-cpp-legacy` cell: ctor and .from() throw plain Errors naming the flag; ReadableStreamDefaultController not exposed; native-backed streams (Response bodies) fully usable incl. tee() |
| `transformstream_enable_standard_constructor` | yes (tee-reentrancy drives tee through TransformStreams) | transform suite's legacy cells |
| `capture_async_api_throws`, `workers_api_getters_setters_on_prototype`, `set_tostring_tag`, `fixup-transform-stream-backpressure`, `writable_stream_spec_compliant_writer` | yes | other suites' legacy cells |
| `fetch_iterable_type_support` (2026-02-19) | yes (string-chunks.js sends an async generator as a request body) | not exercised here: iterable bodies are fetch's surface, not this suite's |
| `pedantic_wpt` (dateless opt-in) | `readable-cpp-pedantic` cell | zero observable deltas on this suite's probed surface (cpp == pedantic in every probe) |

## Module map

| Module | Coverage |
| --- | --- |
| `api-surface.js` | globals, controller not constructable, getReader modes, getReader options as a WebIDL dictionary (parity: null, a function's members, primitives rejected), locked lifecycle |
| `construction.js` | ledger #1-#3, #31, #32, #34, default hwm 1, a Proxy source, sink or strategy sees only its members' reads by name (the native-marker checks reach no trap) |
| `source-algorithms.js` | ledger #4-#6, #23, pull serialization, rejection identity, cancel-with-pending-pull |
| `controller.js` | desiredSize accounting/terminal states, error idempotence, close terminality (#17), close-drains-queue, error during a pending close (#18) |
| `reader.js` | read ordering, releaseLock, closed replacement (#7), undefined error, reader.cancel, reader swap |
| `cancel.js` | reason identity, locked-cancel, hook rejection identity, queue discard |
| `bad-strategies.js` | ledger #8, #9, size-not-function |
| `queue-math.js` | ledger #10 (WPT float shapes; a negative residue clamped at dequeue, also per tee branch, and a positive one kept, both spec and Node parity; cpp bounded observables only) |
| `tee.js` | migrated edge cases + error propagation + cancel composite (#11) + pull-per-read + slowest-branch backpressure + a branch leaving after the close, cancelled or errored through the interop hook (TS only), while the others have drained: a parked cancel settles with undefined and the source is not cancelled (parity) |
| `tee-reentrancy.js` | the three C++ push-loop crash regressions (from api/streams/streams-test.js) |
| `from.js` | 11 migrated + fromString (#12) + return validation messages + iterator protocol (next read once, done before value, gets not `has`, objects only, return() lookup; parity) + ArrayBufferView as one chunk (#27) + async-from-sync edges (#28) + sync-path schedule (#29) |
| `async-iteration.js` | 7 migrated + values() options as a WebIDL dictionary (parity) + no-await interleavings + proto shape and class string (#13) + foreign `this` (#25) + first next() pulls synchronously, next() from that pull() (parity) + ongoing-promise interleavings (#22) |
| `reentrancy.js` | enqueue/close/cancel-in-size (parity) + read-in-size (#14; guard the size() or C++ captures every later chunk) + close-in-size with chunks still to read (#30) and on a tee with a drained branch (the chunk dropped for every branch, the other branch's cancel settling; parity) |
| `buffer-lifecycle.js` | chunk by reference, detach observed |
| `integration-body.js` | readAll family, normalization (incl. detached and out-of-bounds views, DataViews included, SharedArrayBuffer-backed views, resizable-extent pinning), clone, cancel-then-consume, SELF round-trips (the declared `expectedLength` as the Content-Length) |
| `integration-body-failures.js` | consumer-side failures cancel the source with the error (every consumer; the cancel's rejection replaces it; nothing to cancel once the closing batch is in), leave the stream locked and stop pulls; `expectedLength` overflow from a TransformStream readable and a default source, and underflow from both (#21), and a TransformStream's exact delivery; a body whose receiver cancels it mid-upload, served by SELF at `/cancel-body`, cancels the source (#38) |
| `integration-body-memory.js` | body consumption copies bytes out as they arrive: chunk buffers are collectible mid-consumption (WeakRef + gc()), ~2.5 MiB of pseudo-random chunk sizes assembles exactly as bytes and as text, one chunk wider than a 1 MiB collection block and small and large chunks interleaved around the 16 KiB own-copy threshold (undeclared and declared) assemble exactly, large byte-stream chunks that are views into larger buffers (copied out rather than kept) assemble exactly, alone and among chunks spanning their buffers, a declared-length byte body is exact |
| `integration-locked-disturbed.js` | disturbed and locked rejected, body identity + lock coupling (#15), the stream tee() leaves behind into Response and bodyUsed after a body's tee() or clone() (#33) |
| `expected-length.js` | the Content-Length of forks of a default source declaring `expectedLength` (#35): a tee branch, a branch teed again and a `new Request()` copy, made before any read (the declared length in TS) and after one (chunked in both, the unread sibling unaffected); a declared length on a gzip-encoded response from a default source and a TransformStream readable, served by SELF at `/gzip` (#37); a body delivering less than it declared failing the transfer, as a request body and as a response body served by SELF at `/short` (parity) |
| `gc.js` | pending read + async iteration survive gc(); a controller held with its stream collected (ledger #19); both tee branches collected while the controller is held: enqueue() drops without retaining (WeakRef-checked, backlog included), desiredSize at the high-water mark, close() then enqueue() as ever, and pull() stops (ledger #20); one branch cancelled and the other collected, observed under TypeScript in the gc()'s own job (before finalization callbacks), and under C++ after a GC run from a task (a synchronous gc() can find the C++ branch through a stale native stack slot): the controller's queries drop the consumer themselves; one branch collected (having read none or most of the chunks) while its sibling reads on: what the sibling read is released, the rest stays queued; a closed, cancelled or errored stream releases its underlying source, and a source with only start() is released while its stream is still open (WeakRef-checked; parity); a pending read collected over by gc() rejects with the error when the held controller errors the stream (alone and on both tee branches), and resolves done when the held reader cancels, the source seeing the reason; a pending Response.text() rejects when the held controller errors its body (parity) |
| `then-interceptors.js` | one then-getter fire per read, on an ordinary result object, whether the read is answered from the queue, waits for enqueue() or close(), or finds the stream closed (a tee branch's too), and when it fires for a waiting read (ledger #16); none for a pipe's reads; per async-iterator next() (ledger #24) and return() (ledger #26); a then getter that cancels tee branches while a read result settles (during enqueue() and close(), one branch or two of three): the other branches' pending reads still resolve and their backlog still counts toward desiredSize; a then getter that releases the reader while cancel() or close() settles its reads: the next read still resolves done (parity); a self-removing patched Object.prototype.then intercepts a body consumption's result (arrayBuffer, bytes, blob, json, formData; text resolves with a string), never its internal steps, for native and queued bodies (parity) |
| `legacy-constructors.js` | the unflagged cell (see flags table) |
| `draining-reader.js` | TS only (C++ cell asserts the global's absence): a queued backlog plus the close sentinel swept in ONE batched read; a read whose size limit runs out at the last chunk (its maxSize, or chunk sizes adding up to Infinity) reaches the close all the same, reporting done and closing the stream in that call; value chunks pass through UNTOUCHED (object identity); pull-driven yields per read with EOF as a separate empty batch; expectedLength the source's declaration (undefined without one, after release, and once the stream, or before the fork the stream it was forked from, has been read from); error/cancel propagation; lock exclusivity and release |
| `data-volumes.js` | value-stream volume axes: 4096-chunk counts, a 1 MiB single string chunk, 8 MiB aggregate (128 × 64 KiB), and 1 MiB through tee on both branches — every chunk index-encoded |
| `pollution.js` | prototype pollution neither implementation observes: a patched array iterator or replaced Number global leaves bodies intact; a patched controller error() still errors the stream; omitted dictionaries read nothing from Object.prototype, nor does from() for the source and strategy it builds; @@asyncIterator shape (TS: the values() function object, per WebIDL; C++: a separate function) and for-await ignoring a patched values() |
| `unhandled-rejection.js` | a reader's closed promise is marked handled where it is made (on a readable stream, on an errored stream; replaced at release from a closed stream): rejected with nothing looking at it, it reports no unhandledrejection (parity) |
| `string-chunks.js` | string chunks in a body the runtime sends on (a fetch request body, in one batch and one chunk per pull; an async-generator request body; a response the fetch handler returns, served by SELF at `/strings`) go out as their UTF-8 encoding beside the byte chunks, lone surrogates replaced with U+FFFD and embedded NULs kept (parity; a body read in JavaScript rejects them, `integration-body.js`) |
| `transfer.js` | structuredClone() rejects DataCloneError for a stream (the message diverging: C++ names the RPC-only serialization) and for its readers, controllers, BYOB request and async iterator (whose class string diverges, #13); `{ transfer }` rejects TypeError (transferable streams unimplemented) |

Consumed sources: streams-async-iterator-test.js (deleted),
streams-tee-edge-cases-test.js (value half), streams-test.js (from/
readAll/reader/cancel families; BYOB+writable+TransformStream tests
remain), api/streams/streams-test.js (tee-reentrancy trio +
ResponseTextLargeBody), ts-webstreams-test.js (three parity body tests;
its TS-identity assertions remain). streams-js-test.js is deliberately
untouched: its tests interleave value and byte sections, so its value
halves move when the readable-byte suite consumes the byte halves.
