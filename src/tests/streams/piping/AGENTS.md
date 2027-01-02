# pipeTo / pipeThrough

Informal specification of stream piping as implemented in workerd,
derived from — and kept in lockstep with — this suite. **The tests are
the normative artifact.** Endpoint behaviors belong to the sibling
suites (writable/, transform/, readable/, readable-byte/); identity↔
identity piping — including the circular pipeThrough pin — lives in the
identity suite's pipe-integration.js.

The suite COMPLEMENTS WPT (`//src/wpt:streams`). The C++ seeds in
piping/error-propagation-forward largely root-cause to harness shapes
plus ledger #5/#6 below. piping/close-propagation-backward and
error-propagation-backward pass with `pipe_to_backward_propagation`,
which the WPT run enables through its future compatibility date and the
C++ main cells pin; `piping-cpp-legacy-backward` pins the unflagged
behavior, and `piping-ts-legacy-backward` pins it for TypeScript without
`spec_compliant_streams`. Defects are pinned with BOUNDED observations (a pinned
'pending' outcome is a deliberate defect pin, not a hole).

## Divergence ledger (C++ vs TypeScript)

The Flag off column is what the TypeScript implementation does with
`spec_compliant_streams` off, as the `-ts-compat` cell pins it; the
TypeScript column is the flag on. "as C++" means it reproduces the C++
column.

| # | Area | C++ | TypeScript | Flag off | Pinned in |
| --- | --- | --- | --- | --- | --- |
| 1 | non-byte chunks piped into native identity | strings are UTF-8 encoded and pass through on both; the NUMBER chunk fails the pipe — C++ rejects 'This WritableStream only supports writing byte types.'; TypeScript surfaces the identity validation TypeError through the non-fatal write-rejection pipe path (dest aborted, downstream reads reject) | as C++ | `pipeThroughJsToInternal` |
| 2 | writable lock after a completed pipeThrough | stays locked; getWriter throws | spec finalize: both locks release when the pipe settles — one macrotask after the output's done, `.locked` is deterministically false and getWriter() succeeds (the release cascade is not synchronized with the output's done delivery, so loop-exit-instant reads are unspecified; `.locked` and getWriter share one predicate and never disagree at an instant) | as C++ | `pipeThroughJsToInternalCloses` |
| 3 | write-after-close rejection message | 'This WritableStream has been closed.' | 'Cannot write to a stream that is closing or closed' (`CLOSED_WRITE_MSG` helper) | as C++ | `pipeToInternalToJsSimple`, `pipeToInternalToJsClose` |
| 4 | ws.close() queued BEFORE pipeTo | pipe locks both ends, waits, cancels source with 'This destination writable stream is closed.', then rejects with that TypeError (spec); without `pipe_to_backward_propagation` it RESOLVES (`piping-cpp-legacy-backward`) | pipe REJECTS IMMEDIATELY 'Destination closed before the pipe completed', cancels source with the same error (preventCancel suppresses), locks never observed held | as C++ | `pipeToJsToJsCloseQueuedDestination`(+`PreventCancel`) |
| 5 | pipeTo brand check on a broken `this` | THROWS synchronously (before the capture_async_api_throws wrapper; the WPT general.any seed); a real stream with a bad destination REJECTS | both reject (spec) | as C++ | `brandChecks` |
| 6 | destination hwm 0 (never desires) | pipe writes an available chunk anyway — ignores desiredSize (the WPT 'dest never desires chunks' seed family) | never writes (spec) | as C++ | `sourceErroredAfterChunkHwmZero` |
| 7 | dest controller error()s while the pipe waits on a read, or the source's cancel fails, without `pipe_to_backward_propagation` (with it, parity: both reject the pipe and cancel the source with the error, as the spec says, and a failed cancel rejects it with the cancel's error) | HALF-PROPAGATES: cancels the source with the error but FULFILLS the pipe promise, and ignores a failed cancel: an error found at the pipe's start, or after its write failed, rejects with that error (`piping-cpp-legacy-backward`) | rejects the pipe and cancels the source with the error, or rejects with the cancel's error (spec) | as C++ | `destControllerErrorsMidPipe`, `destErroringWaitsForInFlightWrite`, `destStartsErroredCancelFails`, `destErrorsMidPipeCancelFails`, `destWriteThrowsMidPipeCancelFails`, `closeQueuedDestCancelFails` |
| 8 | FixedLengthStream length violations via pipe | overflow: pipe NEVER SETTLES (bounded); underflow: never settles | overflow: rejects RangeError; underflow: never settles (parity of nonconformance) | as C++ | `fixedLengthStreamPipeOverflow`/`Underflow` |
| 9 | already-closed source → already-closed dest | rejects TypeError (a C++ deviation: the spec's ordered shutdown conditions give closing-forward priority) | FULFILLS (spec; WPT multiple-propagation 'closed readable to closed writable' pins the fulfillment) | as C++ | `closedSourceToClosedDest` |
| 10 | SharedArrayBuffer-backed views into CompressionStream | copies the shared bytes; round-trips | write path REJECTS TypeError 'The provided value is not of type (ArrayBuffer or ArrayBufferView)' (spec: BufferSource without [AllowShared]) — while its identity stream ACCEPTS the same views | as C++ | `sabViewThroughCompressionRoundTrip` |
| 11 | abort with a backlog, destination hwm 3 | reads and writes one chunk at a time: only the in-flight write completes | reads while desiredSize is positive; the abort waits for the three writes made (spec) | as C++ | `abortWithBacklogHighWaterMark` |
| 12 | source queue after a non-fatal write rejection (identity, preventCancel) | the chunk after the invalid one was already read and is dropped | every chunk after the invalid one stays readable | as TypeScript: C++ defect | `invalidChunkWithBacklogEndsPipe` |
| 13 | the source's pull aborts the pipe while the pipe reads a chunk | chunk dropped; the destination's pending read rejects | chunk written before the destination is aborted (spec: read chunks are written) | as C++ | `pipeToJsToNativeCancel` |
| 14 | a chunk reaches the source while an abort waits for an in-flight write (destination hwm 2, preventCancel) | not read while the write is in flight: the chunk stays in the source | the pipe's pending read takes it; it is written, and the pipe settles once that write has (spec) | as C++ | `lateChunkDuringShutdownWait` |
| 15 | abort with nothing to write while the pipe waits on a read (preventCancel) | the pipe and its read stay pending and the source stays locked; the next chunk completes the read, which drops it, and the pipe then rejects | the pipe settles and releases the source; a later chunk stays readable (spec) | as TypeScript: C++ defect | `lateChunkAfterIdleAbort` |
| 16 | the destination's lock when its reader sees the pipe's abort (the source errors, preventAbort false) | already released | still held: released once the pipe's abort of the destination has settled (spec: the pipe finalizes after its shutdown action); the read rejects inside the abort | as C++ | `pipeToJsToInternalErroredSource`, `pipeThroughJsToInternalErroredSource` |
| 17 | an invalid identity chunk last in the source, whose non-fatal write rejection arrives while the pipe waits for its writes before closing the destination (writable highWaterMark 1024; the pipe rejects with the validation TypeError and releases both streams in both) | the invalid write errors the identity stream, with or without preventAbort and preventCancel | the pending close becomes a failure: the destination is aborted, or with preventAbort and preventCancel left open (its next read stays pending) | as C++ | `invalidLastChunkFailsClosingPipe` |
| 18 | the message of the TypeError a locked endpoint fails a pipe with (pipeTo rejects, pipeThrough throws; also when an option getter locks the destination) | 'This ReadableStream is currently locked to a reader.' and 'This WritableStream is currently locked to a writer.', the latter without its period from pipeTo | 'Cannot pipe a stream that is locked' and 'Cannot pipe to a locked writable stream' | as C++ | `pipeToLockedEndpoints`, `pipeThroughLockedEndpoints`, `optionGetterLocksDestination`, `shadowedWritableLocked` |
| 19 | a pipe that closes a cycle of transform streams, T1 -> T2 -> ... -> T1 of any length (through TransformStreams, identity, compression and encoding streams; data moved by a `tee()` or by user code is not followed) | no warning | a warning naming the cycle's length ("ReadableStream.pipeTo() or pipeThrough() has made a cycle of 2 transform streams: ..."), logged once per isolate for each length, or once for every length past 10 ("more than 10 transform streams"), and only by a pipe that is not aborted, and whose ends are not closed or errored, as it starts; the pipes are unaffected | as TypeScript: a warning only | `pipeCycleWarnings` |
| 20 | a pipe into an internal stream (identity, compression, a socket) with an already-aborted signal, by pipeTo() or pipeThrough() | rejects with the signal's reason before taking either endpoint: the source is disturbed but stays unlocked and readable, the destination writable | spec: the pipe takes both endpoints, cancels the source and aborts the destination with the reason | as C++ | `preAbortedPipeIntoInternal`, sockets' `nativePipeReleasesEndpoints` |
| 21 | a pipe into an internal stream with writes already pending there, such as one a released writer left in flight | queued behind them: reads nothing until they settle, and an abort meanwhile rejects the pipe only then, leaving the source's chunks unread | spec: the pipe does not wait behind them, and an abort settles it while they are still in flight | as C++ | `pipeBehindEarlierWriteReadsNothing` |
| 22 | a pipe into a JavaScript-backed writable whose close() was called before the pipe, with chunks for the pipe to write (#4 has none) | as far as the close has got: closed (a sink without close(), writable #23): rejects 'This destination writable stream is closed.' at the pipe's start; closing once start() settles: as #4, the pipe ends as the close completes; close in flight, or queued behind a write: the destination refuses the pipe's write, which rejects the pipe with 'This ReadableStream is closed.' and cancels the source with it (unless preventCancel), and the destination stays locked until its close completes or it errors; a close that completes between that refusal and the pipe's reaction to it, a microtask later, ends the pipe as #4, which then rejects with the write's error without `pipe_to_backward_propagation` | rejects at once with 'Destination closed before the pipe completed' and cancels the source with it (spec, as #4); neither stream stays locked, and the source keeps every chunk | as C++ | `pipeIntoDestinationClosedBeforePipe`, `pipeIntoClosingDestinationPreventCancel` |
| 23 | a pipe from a native or internal source (a body, a compression stream's readable, a tee branch of one) into an internal stream, that fails once it has begun: its signal aborts it (which cancels the write parked in an identity stream, and the identity stream's reads then reject 'Network connection lost.'), or the destination fails its write | the source errors with the pipe's error, whatever preventCancel says, also once the pipe has read it to its end; a compression stream's writable half and the other tee branch are unaffected | the pipe cancels the source unless preventCancel (spec): a source read to its end stays closed | as C++ | `failedPumpErrorsSource` |
| 24 | a pipe into an internal stream whose source closes while the pipe's write is in flight, and whose signal aborts it meanwhile | the pipe finds the close only once the write has completed, after checking the signal: it rejects with the abort reason, and aborts the destination unless preventAbort | the close begins the closing of the destination, which waits for the write, and the abort does nothing: the pipe fulfills and the destination closes (spec) | as C++ | `abortDuringLastWriteWinsOverSourceClose`, `failedPumpErrorsSource` |
| 25 | a pipe with preventClose into an internal stream, whose last chunk is not bytes | fulfills: the pipe finds the source closed before the write's failure reaches it, though the destination has errored | rejects with the write's TypeError (spec) | as TypeScript: C++ defect, which reports a lost chunk as written | `preventCloseHidesLastChunkFailure` |

Parity worth noting (probed, pinned): the whole error-propagation-
forward core matrix (starts-errored rejection/hook IDENTITY on both
ends, preventAbort/preventCancel incl. TRUTHY coercion, dest stays
usable under preventAbort); option plumbing (getter order
[preventAbort, preventCancel, preventClose, signal], throwing-getter
identity with no locks taken, bad-signal TypeError); a locked endpoint
fails the pipe without locking the other side (pipeThrough throws,
pipeTo rejects; the messages are #18); a bad destination, an option
getter that locks it, or a shadowed `locked` fails without locking the
source;
custom error type/instance preservation; cancel-propagation through native identity AND JS transforms (source
ends CLOSED, all locks release); external close()/abort() on a piped
(locked) destination rejects while the pipe proceeds; backward write-
error propagation with hook identity; backpressure through
pipeThrough().pipeTo() chains; stalled-dest read-ahead ≤ 3 with source
hwm 1 (contrast ledger #6); a pipe shut down with chunks buffered (abort,
source error, write failure, invalid identity chunk) writes nothing more
at hwm 1, and preventCancel leaves the unread chunks readable;
FixedLengthStream exact-length pipes; closed source → live dest closes
the destination. Parity of nonconformance: a chunk enqueued in the
abort's turn while the pipe waits on a read with no write in flight is
lost from both ends (`lateChunkInAbortTurnIsLost`; the spec writes it).

## Hang discipline

Never leave a pipe with a live infinite source and a releasable stalled
write: releasing it creates an unbounded pump that starves the event
loop on BOTH implementations (120s bazel timeout). Wind down by erroring
the source FIRST, then releasing the write (`pipeStopsPullingWhenDestStalls`).

## Compatibility flags

| Flag | Pinned in main cells | Other cells |
| --- | --- | --- |
| `streams_enable_constructors` + `transformstream_enable_standard_constructor` (2022-11-30) | yes, in both (JS-backed endpoints; the TypeScript implementation consults both) | `piping-cpp-legacy` and `piping-ts-legacy`: JS ctors throw the flag-naming Error; NATIVE→NATIVE pipes (body ↔ IdentityTransformStream) work unflagged |
| `capture_async_api_throws` | ledger #5's bad-dest rejection shape | — |
| `pedantic_wpt` (dateless opt-in) | `piping-cpp-pedantic` cell | zero observable deltas on this suite's surface |
| `pipe_to_backward_propagation` (2026-11-17) | yes, C++ (the TypeScript implementation consults it without `spec_compliant_streams`, and otherwise follows the spec) | `piping-cpp-legacy-backward` and `piping-ts-legacy-backward`: the main cell's flags but this one; the tests that branch on it assert the unflagged outcome of ledger #4 and #7, and the pipe-start and write-failure tests guard those paths. They branch on what the cell declares (`pipeToBackwardPropagation` in which-impl.js, from its `BACKWARD_PROPAGATION` binding), not on the flag, so a cell whose flags disagree fails |
| `unhandled_rejection_after_microtask_checkpoint` (2026-03-03) | yes, TypeScript cell too (rejection-event timing, an isolate setting) | `piping-cpp-rejection-tracking` and `piping-ts-rejection-tracking` pin `no_unhandled_rejection_after_microtask_checkpoint` and run `unhandled-rejection.js` alone: that tracker processes unhandled rejections in a microtask, which races with the adoption of a promise a continuation returns |
| others (nodejs_compat, getters-on-prototype, toString tag, backpressure fixup, spec-compliant writer) | as in the sibling suites | — |

## Module map

| Module | Coverage |
| --- | --- |
| `pipe-matrix.js` | migrated pipe-streams-test.js wholesale (35): pipeThrough + pipeTo across JS↔native in all directions, prevent* combos, pre-aborted and mid-read AbortSignals, tee'd pipes, queued-destination close (ledger #1-#4, #13) |
| `api-surface.js` | brand checks (ledger #5), option getter order, throwing getters, invalid signal, options as a WebIDL dictionary (parity: null, a function's members, primitives rejected), locked pipeTo and pipeThrough endpoints and their messages (ledger #18), lock safety when validation fails |
| `abort-signal.js` | the pipe's AbortSignal is an abort algorithm: a synthetic 'abort' event is ignored, a listener's stopImmediatePropagation() cannot block the abort, an abort after the pipe settles does nothing; an aborted pipe into an identity stream leaves alone a write a released writer left in flight, and waits behind it (ledger #21); a failed pipe from a native or internal source errors it (ledger #23); an abort waits for the write of a pipe from a JavaScript-backed source in flight (parity), and wins over a source that closes meanwhile (ledger #24) |
| `error-propagation.js` | forward matrix (starts-errored × prevent* × truthy), hwm-0 dest (ledger #6), custom-error preservation (migrated from streams-error-edge-cases-test.js) |
| `close-propagation.js` | the WPT-disabled backward territory, bounded: external close/abort on piped dest, write-throw backward propagation, idle dest-controller error and one with a write in flight, and a failed source cancel in each (ledger #7); a pipe into a destination whose close() came first, with chunks to write (#22); a destination transform whose readable is cancelled mid-pipe; when a pipe into a closed destination releases both ends; a last chunk an internal stream refuses, with preventClose (ledger #25); a destination error whose reason throws as the cancel of an internal source converts it (identity ledger #31) |
| `flow-control.js` | backpressure chain (migrated from streams-backpressure-test.js), stalled-dest read-ahead bound |
| `shutdown-backlog.js` | shutdown with chunks buffered in the source: abort, source error, invalid identity chunk; what is written and what stays readable (ledger #11, #12); an invalid last chunk failing a pipe that waits to close its destination (ledger #17) |
| `shutdown-pending-read.js` | abort while the pipe waits on a read: a chunk arriving during the shutdown's wait, in the abort's turn, or after an idle abort (ledger #14, #15) |
| `interop.js` | cancel propagation ×2 (migrated from api/streams/streams-test.js), FixedLengthStream (ledger #8), pre-settled pairings (ledger #9) |
| `special-buffers.js` | SharedArrayBuffer-backed and resizable-buffer views through native and JS pipe endpoints (migrated from pipe-write-special-buffer-test.js, strengthened to content checks; ledger #10); the JS path delivers the very view uncopied, resizable buffers stay resizable |
| `cycles.js` | pipe cycles of lengths 1 to 5 (a transform piped through itself; an identity stream and a TransformStream; compression and decompression; `pipeThrough()` calls through a TextEncoderStream; a cycle closed in the middle), a second cycle of the same length, and chains that are not cycles, built in a SELF request served at `/cycles`, with the warnings the cell's tail worker collected for it (ledger #19) |
| `cycle-tail.js` | the main cells' streaming tail worker, bound as TAIL: the warnings each traced invocation logs, reported once the invocation completes |
| `unhandled-rejection.js` | a source that errors mid-pipe (JS byte and default sources, a tee, a native identity readable whose writable is aborted, with and without preventAbort; into DigestStream and IdentityTransformStream) or a closed source piped into a JS writable with a pending abort reports no unhandled rejection when the caller handles the pipe; an unhandled pipeTo() or read(), or a write a pipe is queued behind (ledger #21), is still reported, once, for that promise. Parity; also run by the rejection-tracking cells (flags table) |
| `legacy-pipes.js` | the unflagged cells, C++ and TypeScript (flags table) |
| `legacy-backward-main.js` | the entry point of `piping-cpp-legacy-backward` and `piping-ts-legacy-backward`: the close-propagation.js and pipe-matrix.js tests that branch on `pipe_to_backward_propagation`, and error-propagation.js's and close-propagation.js's pipe-start and write-failure tests |
| `data-volumes.js` | end-to-end pipe volumes: 1 MiB pipeTo JS→JS, 8 MiB pipeThrough chain, 1 MiB JS→identity with body readback, 1 MiB identity→JS with a concurrent writer — all byte-exact |

Consumed sources (deleted or shrunk): pipe-streams-test.js and
pipe-write-special-buffer-test.js (deleted),
streams-error-edge-cases-test.js (−2), streams-backpressure-test.js
(−1), api/streams/streams-test.js (−2; partiallyReadStream and inspect
remain). The security regression files remain authoritative and
separate: identity-transform-stream-uaf, pipe-source-error-uaf,
identity-transform-stream-uaf and pipe-source-error-uaf.
