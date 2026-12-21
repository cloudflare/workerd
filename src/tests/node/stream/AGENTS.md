# node:stream × web streams

An informal specification of the `node:stream` web-interop surface —
`Readable.toWeb/fromWeb`, `Writable.toWeb/fromWeb`, `Duplex.toWeb/fromWeb`,
`Duplex.from`, `Readable.from` over a web stream, `pipeline`, `compose`,
`finished`, `addAbortSignal`, `node:stream/web`, `node:stream/consumers` —
derived from and kept in lockstep with the test suite in this directory.
**The tests are the normative artifact**; this document maps behaviors to
the tests that assert them. Every test runs against the C++ streams
implementation (`stream-cpp.wd-test`) and the TypeScript one
(`stream-ts.wd-test`); the divergence ledger pins the places where the
node layer observes a difference between them.

The implementation under test is `src/node/internal/streams_readable.js`
(`newReadableStreamFromStreamReadable`, `newStreamReadableFromReadableStream`),
`streams_writable.js` (`newWritableStreamFromStreamWritable`,
`newStreamWritableFromWritableStream`), `streams_duplex.js`
(`newReadableWritablePairFromDuplex`, `newStreamDuplexFromReadableWritablePair`,
`duplexify`), `streams_pipeline.js`, `streams_compose.js`,
`streams_end_of_stream.ts`, `streams_add_abort_signal.ts`, and
`src/node/stream/{web,consumers}.js`.

## Core semantics

### Readable.toWeb(readable, { strategy })

- The source is paused at adaptation and resumed by the web stream's
  `pull()`; `'data'` chunks are enqueued and the source is paused again
  whenever `desiredSize <= 0`. The strategy is derived from the source:
  `CountQueuingStrategy` for objectMode, `ByteLengthQueuingStrategy`
  otherwise, both with the source's `readableHighWaterMark`; an explicit
  `strategy` replaces it.
- Byte chunks are **copied**: the reader receives a plain `Uint8Array` over
  a fresh buffer (the source's `Buffer`, and any `Uint8Array` the source
  pushed — the Readable itself wraps those in a pooled Buffer). objectMode
  chunks pass by identity.
- Source end → stream closes (for a Duplex source, on its readable side's
  end alone — the end-of-stream watch is `{ writable: false }`); source
  error → stream errors with the same instance; source destroyed without
  error → `AbortError` whose `cause` is `ERR_STREAM_PREMATURE_CLOSE` — also
  when the source destroys itself from inside the `_read()` the adapter's
  `pull()` reaches through `resume()`. An `'error'` a legacy source emits
  after it has ended is swallowed by the no-op listener the bridge leaves
  behind.
- `reader.cancel(reason)` destroys the source with `reason` (an
  `AbortError` when none is given) — through `destroyer`, so a `pipeTo()`
  whose destination fails destroys the source with the destination's error.
  A `cancel()` issued from a user `'data'` listener that runs before the
  adapter's is quiet: the adapter's enqueue into the just-cancelled stream
  fails, and the failure is dropped (the source is already being destroyed
  with the reason) rather than escaping the `'data'` emission.
- A user strategy whose `size()` fails (throws, or returns NaN, a negative
  number, ∞) fails the enqueue and errors the stream with that error; reads
  reject with it. Under TypeScript the enqueue also throws (spec) and the
  adapter destroys the source with the error — where Node lets it escape
  as an uncaught exception per chunk; under C++ the enqueue swallows the
  failure and the source is left paused, alive (ledger #6).
- A destroyed or ended source, or a Duplex created with `readable: false`,
  yields an already-cancelled stream. A non-Readable is
  `ERR_INVALID_ARG_TYPE`. The web stream is constructed before the source
  is touched: a source misreporting its `readableHighWaterMark` (NaN,
  negative; ∞ under C++ — ledger #7) makes `toWeb` throw and leaves the
  source as it was, unpaused and without listeners; so does a getter that
  throws.

### Readable.fromWeb(stream, { highWaterMark, encoding, objectMode, signal })

- Options are validated before the (default) reader is acquired; the web
  stream stays locked for the Readable's lifetime. One `read()` per
  `_read()`: nothing is pulled until the Readable is read.
- `done` → `'end'`/`'close'`; a stream error (with or without a read in
  flight) → destroyed with the error instance; `destroy(reason)` cancels
  the stream with `reason` (`null` for a bare `destroy()`), never after the
  stream has already closed; `signal` abort → `AbortError`, and the stream
  is cancelled with it.
- Without objectMode only byte-like chunks are accepted (strings become
  Buffers, anything else errors with `ERR_INVALID_ARG_TYPE`); `encoding`
  decodes to strings. A chunk that cannot become a Buffer (a view over a
  detached ArrayBuffer) destroys the Readable with the conversion's
  `TypeError` and cancels the web stream with it — Node's adapter leaves
  such a stream hanging; so does a 'data' listener throwing during the
  delivery (the delivery runs inside the web read's promise). A chunk
  over a `SharedArrayBuffer` is delivered as a Buffer over that buffer,
  one over a resizable buffer aliases it until delivery, and zero-length
  chunks contribute nothing. The same holds for `Duplex.fromWeb`'s readable
  half, for `compose()`'s web tail (the composition fails) and for a
  `pipeline()` web source (the pipeline fails; the source is cancelled
  without a reason, by the pump's iteration leaving early, as in Node).

### Writable.toWeb(writable)

- Accepts anything with `write` and `on` functions; a non-node-stream duck,
  a destroyed or ended Writable, or a Duplex with `writable: false` yields
  an already-closed stream. A duck that also claims `writable: true` is
  adapted as a live legacy writable — `end-of-stream` subscribes to it
  with plain `on()` calls, whatever `on()` returns — and is taken at its
  word: a `writableNeedDrain` that stays true keeps a web write pending
  without calling `write()`, a truthy non-boolean `write()` return counts
  as accepted, a falsy one as backpressure. The strategy follows the
  writable: its `writableHighWaterMark` with the default size of 1 per
  chunk, or a `CountQueuingStrategy` in objectMode. The web stream is
  constructed before the writable is touched: a misreported
  `writableHighWaterMark` (NaN, negative) makes `toWeb` throw (ledger #7)
  and leaves the writable without listeners, so ending it afterwards
  finishes quietly.
- Chunks reach the sink as `Writable.prototype.write()` delivers them
  (Buffer identity, `Uint8Array` as a Buffer over the same memory, strings
  as UTF-8, objectMode by identity).
- Backpressure crosses through `'drain'`: a web write whose node `write()`
  returned false stays pending until the node side drains.
- `writer.close()` calls `end()` (unless the caller already has) and
  settles after `'finish'` — also when the node side was ended directly
  and its `_final()` is still running; a `_write` or `_final` error
  rejects the pending promises and `writer.closed` with the same instance
  (a synchronous `_write` error also rejects the write it belongs to); the
  node side finishing or being destroyed on its own, before any
  `writer.close()`, errors the stream with an `AbortError`;
  `writer.abort(reason)` destroys the writable with `reason` (an
  `AbortError` when none). Re-entered from inside a `_write()`: a
  `destroy(err)` there rejects the write in flight and `writer.closed` with
  `err` and the node side reports it once; a `writer.abort(reason)` there
  lets the write in flight resolve (the spec finishes an in-flight write
  before erroring), then rejects `closed` with `reason`. A web write of a
  chunk a byte-mode Writable cannot take (a number, a plain object) throws
  `ERR_INVALID_ARG_TYPE` inside the sink, erroring the stream only: the
  node writable, as in Node, stays intact and directly writable.

### Writable.fromWeb(stream, { highWaterMark, decodeStrings, objectMode, signal })

- Options validated before the writer is acquired; locked for the
  Writable's lifetime. Each `_write` awaits `writer.ready` then
  `writer.write(chunk)`; writes issued back to back (or corked) are batched
  through `_writev`, each entry's **chunk** written in order; a failed batch
  fails every callback in it with the sink's error and errors the Writable
  once.
- `end()` → `writer.close()` before `'finish'`; `destroy(err)` →
  `writer.abort(err)`; `destroy()` → `writer.close()`. A web-side error
  (even with no write issued) or a rejected sink `close()` destroys the
  Writable with that error. `decodeStrings: false` passes strings through;
  objectMode passes anything by identity. Chunks are handed to the sink by
  reference: a `Uint8Array` arrives as a Buffer over the caller's memory
  (views over a `SharedArrayBuffer` or a `WebAssembly.Memory` included),
  so a sink that transfers the chunk's buffer detaches the caller's view; a
  view over an already-detached buffer is refused synchronously by the
  Writable itself, as in Node.
- `ERR_STREAM_PREMATURE_CLOSE` (web side closing before the Writable ended)
  is unreachable while the adapter holds the writer: only `destroy()` can
  close it, and a destroyed Writable ignores a second destroy.

### Duplex.toWeb(duplex) / Duplex.fromWeb(pair, options)

- `toWeb` is the two adapters over the two halves; a destroyed Duplex or a
  missing side yields the corresponding pre-cancelled/pre-closed half. The
  readable half is a default (non-byte) stream. The halves observe
  end-of-stream **asymmetrically**: the writable half watches the whole
  Duplex, so `writer.close()` settles only once the readable side has ended
  too, while the readable half watches the readable side alone, so a pushed
  EOF reports `done` while the writable side is still open (a socket whose
  peer sent FIN) and the writable half stays usable afterwards.
- `fromWeb` validates the pair with `instanceof` (an already-locked
  readable leaves the writer lock taken), defaults `allowHalfOpen` to
  **false** (readable EOF ends the writable side and closes the web
  writable), and on destroy aborts the writer and cancels the reader with
  the destroy reason (`null` when bare — unlike `Writable.fromWeb`, which
  closes). A web readable error destroys the duplex without aborting the
  web writable; a web writable error destroys it without cancelling the web
  readable. Consuming it to completion with `for await` destroys it with
  an `AbortError` (its writable half is not finished yet), aborting the web
  writable. A bare `destroy()` from inside `'data'` while a write is in
  flight cancels the readable at once and aborts the writable only once
  the sink has settled that write, whose callback reports success. A
  second `end()` from inside `'finish'` reports `ERR_STREAM_ALREADY_FINISHED`
  to its callback; `end(chunk)` there is a write after end (callback and
  `'error'`, which destroys the duplex), as in Node.

### Duplex.from(webStream)

- `Duplex.from()` over a lone web stream yields a Duplex whose missing side
  is marked finished/ended.

### pipeline

- `pipeline()`: a `ReadableStream` (or a `TransformStream`'s readable) is
  consumed through a reader the pump owns, its chunks passed on as they
  are (a promise-valued chunk stays a promise); a `WritableStream` (or a
  `TransformStream`'s writable) is fed through a writer that honors
  `ready`, closes at the end unless `end: false`, and aborts on failure —
  the pump keeps the writer, so a web destination stays locked. The
  pipeline's teardown (a signal abort, a failed stage) reaches the web
  stages through those handles: the source's reader is cancelled with the
  pipeline's error, which settles a pending read (a source the pump never
  started reading is cancelled too), and the destination's writer is
  aborted with it. A web destination's own failure — its controller
  erroring, a write rejecting — is observed independently of the source,
  so it fails the pipeline even while the source is idle; a web source's
  own failure is observed independently of the destination, so it fails
  the pipeline (destroying the destination) even while the pump waits on
  a node destination's backpressure — one that never drains would
  otherwise hang it. A failed web sink
  fails the pipeline and destroys the node source (its own abort algorithm
  does not run: the stream is already errored); a failed web source
  destroys the node destination; a failed node destination — even one
  failing while the web source is idle — cancels the web source. A web
  destination that is already locked fails the pipeline with the lock
  error and leaves the lock with its owner. A `ReadableStream` in a slot
  past the head is `ERR_INVALID_ARG_TYPE`, thrown synchronously (the
  `stream/promises` form rejects with it), with the stages ahead of it
  left as they were. A signal abort fails the
  pipeline with an `AbortError`, also when every stage is a web stream and
  idle; a pending sink write is allowed to settle first. `stream/promises`
  treats a trailing web stream as a destination.
- A web source (or a `TransformStream`'s readable) ahead of a **function
  stage** reaches the function as the stream itself, as in Node, not
  through a reader the pipeline's teardown holds: nothing cancels it when
  the pipeline fails, so a stage still reading when that happens must honor
  its `signal` (one that ignores it leaves the pipeline pending and the
  source locked, as Node does). A stage that cancels its reader on abort
  lets the pipeline settle with the failure and releases the source.

### compose

- Positions and bridging: web streams are validated by position (a
  `WritableStream` cannot lead, a `ReadableStream` cannot follow). A web
  head is written through its writer, a web tail read through its reader.
  The tail's output, node or web, is drained into the composed stream's
  own buffer as it is produced, bounded by its high-water mark, so `end()`
  completes without a consumer and the output is there to be read
  afterwards; a web tail is read by one loop at a time, never holding more
  than one pending `read()`. A web head or tail gives its side of the
  composition no objectMode.
- Finishing: the composed writable side finishes once the tail has
  finished. With a web tail that means its readable side has closed AND
  the pipeline has completed (a tail's `close()` may close its readable at
  once yet settle later). Observing a web tail's completion takes the
  interop hook (ledger #5); without it the shape is refused up front, with
  the head's buffer and listeners untouched and the web stream unlocked.
- Destroying a running composition fails its pipeline with the destroy
  error (an `AbortError` for a bare `destroy()`): a node tail is destroyed
  as a stage; with a web tail the pipeline is failed directly, whatever
  state its readable side is in. Every stage is destroyed with that error
  (the head, a web tail's writable side) and the composed stream reports
  it, then closes. A web tail chunk the composed stream cannot take (a
  view over a detached ArrayBuffer) destroys the composition with the
  conversion's `TypeError`.
- A composition whose sides have both completed (the automatic destroy; a
  readable-only composition drained to its end) leaves its pipeline to
  complete and reports the pipeline's (clean) outcome.

### finished / addAbortSignal

- `finished()` and `addAbortSignal()` need the Node.js interop hooks (see
  ledger #5). `addAbortSignal()` errors byte streams too — a `Response`
  body included — where Node's readable hook is deliberately a no-op for
  byte stream controllers (Node's `Response` bodies are byte streams, so
  it is inert on them there). On one branch of a tee it errors that branch
  alone: the sibling keeps its buffered chunks and its reads, and the
  source is cancelled only once every consumer is gone, with each one's
  reason — unless the source has requested close, after which an aborted
  branch is no cancel and the source's `cancel()` never runs (the spec
  never forwards a branch's error to the source); on a branch that has
  itself been teed it does nothing (the tee closed it, see
  `src/per_isolate/webstreams/AGENTS.md`); a branch's `cancel()` promise
  settles with the source's cleanup in either order. On either half of a
  transform pair (`TransformStream`, `TextEncoderStream`,
  `TextDecoderStream`, `CompressionStream`, `DecompressionStream`,
  `IdentityTransformStream`, `FixedLengthStream`) it errors both halves
  with the `AbortError`, as the pair's controller `error()` would: a parked
  write, later writes, pending reads and both `closed` promises reject with
  it, `finished()` on the other half reports it, and a `pipeThrough()`
  source upstream of the pair is cancelled with it. Neither the sink's
  abort nor the transformer's `cancel` runs. A half whose pair is already
  torn down keeps its first error. In Node the other half never learns and
  its pending operations stay pending.
- `finished()` on a teed source follows the source's own events, not the
  branches' reading (the queued tee model): it calls back without error
  when the source closes — at `close()`, before any branch has read, or at
  the `tee()` if close was requested first — or when both branches'
  cancels have cancelled the source, and with the error when the source
  errors. In Node the source closes once the tee has drained it. Once it
  has closed, the node layer treats the source as finished: an
  `addAbortSignal()` on it stops listening, so a later abort leaves the
  branches to drain what is buffered (the controller's own `error()` still
  errors them).
- A stream whose data has moved to another stream is closed at the
  handoff, as the legacy C++ streams leave it: a branch that has itself
  been teed, the source of a native-backed tee (a `Response` body), and a
  body detached by `new Request(request)`, whether native or a JS-backed
  stream that is not its source's own (a tee branch, or a body already
  detached once). `finished()` on it calls back at once, and
  `addAbortSignal()` on it cannot reach the stream the data moved to. A
  JS-backed source's own stream, detached the same way, stays the
  source's own stream: it closes and errors with the source, and aborting
  it errors the detached body.

### Liveness

- The node stream keeps every web stream it has been adapted to alive
  (`toWeb`, both directions, called once or several times over the same
  stream; ephemerally: exactly as long as the node stream lives). The C++
  streams implementation's controller does not keep its stream alive
  (readable ledger #19 in `src/tests/streams`), and the node side — which
  its own pending I/O keeps alive — holds only the controller: a full GC
  could otherwise collect a `toWeb` stream reachable only through a
  pending `writer.closed`/`write()` continuation (which then never
  settles), or leave a `Readable.toWeb` source pushing into a collected
  stream, never paused. The gc.js module forces GCs in that window. Two
  `Readable.toWeb` streams over one source each get every chunk, and the
  source's flow is whatever the last of their `pull()`s and pauses made
  it: one stream's full queue pauses the source, the other's `pull()`
  resumes it.

### Prototype pollution

- The adapters, unlike Node's, use no primordials: they call the live
  `Promise.prototype.then` (and `Promise.all`, `withResolvers`, `finally`),
  so a patched `then` sees every hop (a three-chunk `fromWeb`/`fromWeb`/
  `toWeb` round trip makes 18 calls under C++, 15 under TypeScript — not
  pinned), and a `then` getter on `Object.prototype` is consulted when
  plain objects (the reader's `{ value, done }` results) are assimilated.
  A transparent patch changes nothing about the data. A `then` that throws
  during construction throws out of `fromWeb` (all three) with the web
  stream(s) left unlocked and usable — neither cancelled nor aborted — and
  the node stream, never handed out, destroyed quietly *before* the lock
  is released, so a `then` that registered the adapter's `closed` handlers
  before throwing leaves nothing behind: the release rejecting `closed`
  into those handlers finds the node stream already destroyed, and no
  `'error'` escapes from a stream nobody could listen to.

## Compatibility flags

Both main cells pin `streams_enable_constructors` (the toWeb adapters
construct `new ReadableStream()`/`new WritableStream()`, gated in both
implementations) and `transformstream_enable_standard_constructor` (the
transform chains), which the TypeScript implementation consults as C++
does. `stream-cpp-pedantic.wd-test` runs
the full module set with `pedantic_wpt` added and asserts nothing changes.
The three cells pass `--expose-gc` to V8 for `gc.js`.

| Flag (enable date) | Selects | Unflagged behavior tested by |
| --- | --- | --- |
| `streams_enable_constructors` (2022-11-30) | toWeb adapters and `node:stream/web` constructors work | `legacyToWebHitsConstructorGate`, `legacyStreamWebConstructorsGated` |
| `transformstream_enable_standard_constructor` (2022-11-30) | `new TransformStream({ transform })` honors its transformer | `legacyTransformStreamIgnoresTransformer` |

## Divergence ledger (C++ vs TypeScript)

Every entry is asserted on both sides via `usingTsImpl`.

| # | Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- | --- |
| 1 | Locked-stream error text (`getReader`/`getWriter` on a locked stream, reached through fromWeb) | `This ReadableStream is currently locked to a reader.` / `This WritableStream is currently locked to a writer.` | `Cannot get a reader for a stream that is locked` / `Cannot get a writer for a stream that is locked` | `fromWebLocksTheStream`, `fromWebLockedInputThrows`, `writableFromWebLocksTheStream`, `fromWebPairLockedReadableLeavesWriterLocked` |
| 2 | Write to a pre-closed `Writable.toWeb` stream | `TypeError` `This WritableStream has been closed.` | `TypeError` `Cannot write to a stream that is closing or closed` | `toWebDuckTypedInputYieldsClosedStream` |
| 3 | BYOB reader on a `toWeb` readable | `This ReadableStream does not support BYOB reads.` | `BYOB reader can only be used on a stream with a byte source` | `toWebReadableIsNotByteStream` |
| 4 | `FixedLengthStream` enforcement through `Writable.fromWeb` (identity ledger #11) | readable errors with `TypeError`; the node write and end succeed | write/close reject `RangeError`; the node Writable errors; readable errors with the same `RangeError` | `fromWebFixedLengthOverwrite`, `fromWebFixedLengthUnderwrite` |
| 5 | Node.js interop hooks (`Symbol.for('nodejs.webstream.isClosedPromise')`, `…controllerErrorFunction`) | absent; `finished()`, `promises.finished()` and `addAbortSignal()` throw `ERR_WEB_STREAM_INTEROP_UNSUPPORTED` up front, as does `compose()` for a composition whose writable side would have to observe a web tail | non-enumerable prototype getter and method; the APIs work as in Node, including on native-backed streams (a `Response` body), with two deliberate differences from Node: `addAbortSignal()` errors byte streams too, where Node's readable hook is a no-op, and on a half of a transform pair it errors both halves, where Node's leaves the other half pending | `finished-and-abort.js`, `abort-transform-pairs.js`, `compose-web.js` |
| 6 | `Readable.toWeb` with a user strategy whose `size()` throws or returns an invalid size (readable ledger #8/#9 in `src/tests/streams`) | `enqueue` errors the stream without throwing (a `TypeError` "cannot be converted" for NaN/negative); the source stays paused and alive | `enqueue` errors the stream and throws (`RangeError` "Invalid chunk size" for NaN/negative); the adapter destroys the source with the error | `toWebLyingStrategyDestroysSource` |
| 7 | `toWeb` over a stream misreporting its high-water mark (readable ledger #3 in `src/tests/streams`) | `TypeError` "The value cannot be converted…" for NaN, negative and ∞ | `RangeError` "Invalid highWaterMark" for NaN and negative; ∞ accepted (spec) | `toWebInvalidHighWaterMarkLeavesSourceUntouched`, `toWebInvalidHighWaterMarkLeavesWritableUntouched` |

## Assertion catalogue

| Module | Asserts |
| --- | --- |
| `api-surface.js` | `node:stream/web` named and default exports are the globals; adapter statics on the classes and legacy aliases |
| `readable-to-web.js` | delivery; argument validation; byte copy / objectMode identity; derived and explicit strategies with the pause/resume they produce; end, error, premature-close propagation; cancel (with and without reason) and pipeTo-failure destroying the source; a failing user `size()` (ledger #6, nothing uncaught); cancel from an earlier `'data'` listener (quiet); an invalid high-water mark leaving the source untouched (ledger #7); a late `'error'` after end swallowed; destroy inside the pulled `_read()` → `AbortError`; unreadable inputs |
| `readable-from-web.js` | delivery; errored/erroring sources through async iteration; validation before locking; lock and locked-input errors (ledger #1); pull on demand; end/close ordering; errors with and without a read in flight; a detached-view chunk → `TypeError`, cancel with it; SAB chunk by reference and empty chunks skipped; a resizable chunk aliasing until delivery; a 'data' listener's throw erroring the Readable; destroy → cancel (reason, `null`, skipped after close); `encoding`, `objectMode`, `highWaterMark`, `signal` |
| `writable-to-web.js` | delivery; close → end → finish; pipeTo completion; sync and async node errors; `_final` error; `destroy(err)` and `writer.abort()` from inside `_write` (once, in-flight write settled per spec); a non-byte web chunk erroring the stream only; node-initiated end/destroy → `AbortError`; close after a direct end() waiting for a slow `_final` and rejecting with its error (sync and async), nothing uncaught; abort (with and without reason); validation; duck input and unwritable inputs → closed stream (ledger #2); a live duck (non-chaining `on()`, `needDrain` liar, truthy/falsy `write()` returns); an invalid high-water mark leaving the writable untouched (ledger #7); derived strategy; drain-driven backpressure; chunk conversion |
| `writable-from-web.js` | delivery; web error / sink rejection / close rejection destroying the Writable once with no unhandled rejection; back-to-back and corked writes through `_writev`; failed batch; validation before locking; lock (ledger #1); chunk conversion; by-reference hand-off (SAB and WebAssembly.Memory views, a transferring sink detaching the caller's view, a detached view refused); `decodeStrings`/`objectMode`; end → close; destroy → abort or close; writes complete on sink acceptance |
| `duplex-to-web.js` | pair round trip; validation; destroyed and half Duplexes; non-byte readable (ledger #3); destroy(err) erroring both halves; the asymmetric end-of-stream coupling of the halves (writable close waits for readable end; readable EOF does not wait for the writable) |
| `duplex-from-web.js` | a detached-view chunk destroying the duplex (`TypeError`; readable cancelled and writable aborted with it); pair round trip; objectMode strings; pair validation before locking; locked readable leaving the writer lock taken (ledger #1); corked writes; failed batch; errored readable / writable and later readable error destroying the duplex (and what is left untouched); `allowHalfOpen` default: readable EOF ending the writable side and closing the web writable; `for await` consumption aborting it instead; destroy → abort + cancel (reason, `null`); destroy from `'data'` with a write in flight; `end()` again from `'finish'` |
| `duplex-from.js` | `Duplex.from()` over a lone web stream marks the missing side |
| `data-volumes.js` | 10,000 one-byte pushes through `Readable.toWeb` as a Response body; alternating 1 B / 64 KiB chunks through `Writable.fromWeb` (continuous at the sink); an 8 MiB chunk each way (whole; by reference through `fromWeb`); 10,000 indexed objectMode chunks through `pipeline()` (none lost, none duplicated, in order) |
| `gc.js` | forced GCs while only a pending read / `writer.closed` / Duplex.toWeb read+close continuation holds the web side and the node side has pending I/O: all settle; a `Readable.toWeb` stream nobody holds still pausing its source; `toWeb` twice over one source (readable: the unheld first stream's pause observed through the `'pause'` event the second one's pull undoes; writable: the first stream's `writer.closed` and the second's both hearing the sink fail) |
| `then-pollution.js` | transparent patched `then`: data intact through the three adapters, patch called; hostile `then` during construction: throw, streams unlocked and reusable (Readable, Writable, Duplex `fromWeb`), also when it registers the handlers before throwing (nothing escapes, under the uncaught guard); `Object.prototype.then` getter consulted, data intact |
| `bodies.js` | Response/Request bodies through `Readable.toWeb` (incl. a megabyte); `Readable.fromWeb` over a Response body and a `TextDecoderStream` chain; `Writable.fromWeb` over `IdentityTransformStream` and `FixedLengthStream` (ledger #4); pipeThrough chains in both directions |
| `consumers.js` | `text/json/buffer/bytes/arrayBuffer/blob` over web streams; `bytes()` is a plain `Uint8Array`, not a `Buffer`; multi-chunk and string decoding; lock release; error propagation; node Readables and async generators |
| `readable-from.js` | `Readable.from(webStream)`: chunk types by objectMode, destroy → cancel + lock release, error propagation |
| `finished-and-abort.js` | ledger #5: hook presence per implementation; the isClosedPromise promise marked handled (a stream erroring after its hook was read reports nothing); `finished()` on readable close/error, writable close/error, settled streams, with a signal; `promises.finished`; `finished()` on a teed source (default and byte): settled by `close()` before any branch reads, by a `tee()` after `close()`, by both branches cancelling, by the source's error (also after `close()`, which errors the undrained branches); settled at the handoff on a teed-away branch, a native tee's source, a detached native body, and a detached tee branch or body detached twice, whose hooks reach nothing; a detached JS-backed body following its source; `addAbortSignal` on readable/writable, already-aborted, a Response body (a byte stream, errored where Node is inert), the source of a tee (errors every branch; inert once the source has closed); on tee branches (default and byte): the sibling spared, the source cancelled once the sibling cancels too (but never when the branch is aborted after the source's `close()`), a teed-away branch inert, a branch's `cancel()` settling with the source's cleanup |
| `abort-transform-pairs.js` | ledger #5: `addAbortSignal` on either half of each of the seven transform pairs errors the other half with the `AbortError` (parked and later writes, pending reads, both `closed` promises, `finished()` on the other half; the transformer's `cancel` not called); on the readable of a `pipeThrough()` stage it cancels the upstream source with it and unlocks it; on a half whose pair is already torn down it is inert |
| `pipeline-web.js` | web source/destination/transform stages, generator stages (incl. a web source reaching a function stage as the stream itself, and a signal-honoring stage releasing it on a late node-sink failure), `TransformStream` head; sink/source/node-sink failures (incl. a node sink failing while the web source is idle, a web sink erroring or rejecting a write while the source is idle, and a web source erroring while a stuck node sink holds the pump); a detached-view chunk failing the pipeline (`TypeError`, source cancelled without a reason); promise-valued chunks by identity; a locked web destination (callback and promise forms, node and web sources); a `ReadableStream` in a destination slot (`ERR_INVALID_ARG_TYPE` thrown synchronously, callback and promise forms, middle slot too); `stream/promises` trailing web destination, `end: false`, signal abort of a node-headed and of an idle all-web pipeline, and during a pending web read |
| `compose-web.js` | position validation; a single web stream (`Duplex.from`); web head with node tail, web readable into node or web writable, node head with web transform or web writable tail, `Readable.prototype.compose()`; `end()` completing without a consumer for node and web tails alike; the refused shape (ledger #5) leaving the head's buffer and listeners and the web stream's locks untouched, asserted by every test whose shape needs the hook; destroy tearing the pipeline down before the first write, under the tail's backpressure (the drain parked at the high-water mark, the pump on the writer), behind a closed readable, and bare (`AbortError`); an unconvertible tail chunk failing the composition (writable and readable-only heads); a deferred tail `close()` gating finish and the automatic destroy; one pending tail `read()` at a time |
| `which-impl.js`, `helpers.js` | implementation detection; `once`, `withUncaughtGuard` (fails a test that lets an exception or rejection escape) |

## Legacy (unflagged) behaviors

Guarded by `stream-cpp-legacy.wd-test`, and against the TypeScript
implementation by `stream-ts-legacy.wd-test`:

| Behavior | Asserted by |
| --- | --- |
| `Readable.toWeb`, `Writable.toWeb`, `Duplex.toWeb` (writable half first) throw the constructor-gate `Error`, also for destroyed/unreadable inputs | `legacyToWebHitsConstructorGate` |
| `new ReadableStream()` / `new WritableStream()` from `node:stream/web` throw the gate | `legacyStreamWebConstructorsGated` |
| `Readable.fromWeb`, `Writable.fromWeb`, `Duplex.fromWeb` work over runtime-provided streams (fetch bodies, `IdentityTransformStream`) | `legacyFromWebOverRuntimeStreams` |
| `pipeline()` works over runtime-provided web streams | `legacyPipelineOverRuntimeStreams` |
| `compose()` works over runtime-provided web streams | `legacyComposeOverRuntimeStreams` |
| `new TransformStream({ transform })` is an identity transform; the transformer is never called | `legacyTransformStreamIgnoresTransformer` |
