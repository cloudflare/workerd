# CompressionStream and DecompressionStream

An informal specification of the two Compression Streams classes as
implemented in workerd, derived from — and kept in lockstep with — the test
suite in this directory. **The tests are the normative artifact.** Both the
C++ implementation (`src/workerd/api/streams/compression.{h,c++}`, built on
internal streams over the shared `api/compression.h` CodecStage) and the
TypeScript implementation (`src/per_isolate/webstreams/compression.ts`,
behind the `TS_WEB_STREAMS` autogate) are covered. The TS pair drives
`nativeOps('compression').newCompressionCodec` handles. With the
`COMPRESSION_CODEC_RUST` autogate off, that factory returns the C++
`CompressionCodec`, over the same C++ CodecStage the C++ classes use, so
codec output is parity by construction and divergences live in the stream
wrappers. With it on, the factory still validates its arguments in C++ but
returns the Rust `CompressionCodec` (`src/rust/compression-codec`, over the
`compression` crate's `CodecStage`), while the C++ classes keep the C++
CodecStage: codec parity then holds only as far as this suite and WPT pin
it. So the
`compression-ts` cell's `@all-autogates` variant runs the suite against the
Rust codec; the C++ cells, in every variant, exercise the C++ one.

The WPT `compression/*` tests already run against both implementations
(`//src/wpt:compression` and `//src/wpt:compression-ts`), so this suite
complements WPT: workerd-specific semantics (eager push, BYOB readable),
exact error identities and messages, the divergences, the strict-checks
flag axis, and real-HTTP body integration via the SELF loopback binding.

## Interfaces

```webidl
[Exposed=Worker]
interface CompressionStream {
  constructor(DOMString format);  // 'deflate' | 'gzip' | 'deflate-raw' | 'brotli'
  readonly attribute ReadableStream readable;
  readonly attribute WritableStream writable;
};
[Exposed=Worker]
interface DecompressionStream {
  constructor(DOMString format);
  readonly attribute ReadableStream readable;
  readonly attribute WritableStream writable;
};
```

- **Inheritance divergence (ledger #5):** C++ subclasses `TransformStream`,
  as TypeScript does without `spec_compliant_streams`; TypeScript with the
  flag is standalone. `readable`/`writable` placement and
  `constructor.length` (0 vs 1) follow (#5, #6).
- The format is ToString-coerced exactly once (an object's `toString` runs
  once, both impls); a coerced string outside the four formats throws
  `TypeError` "The compression format must be either 'deflate',
  'deflate-raw', 'gzip' or 'brotli'." — but non-string arguments diverge (#7):
  TypeScript with `spec_compliant_streams` coerces `undefined` into that
  same validation failure, while the C++ jsg layer, and TypeScript without
  the flag, reject it at the type boundary ("constructor parameter 1 is not
  of type 'string'."). `null` coerces to `"null"` in both.
- The internal codec factory (`nativeOps('compression').newCompressionCodec`)
  is never a
  JS-visible surface.

## Core semantics

- **Eager push:** write() feeds the codec and settles when the codec has
  consumed the chunk — no read demand needed (not the identity rendezvous,
  not the encoding suite's HWM-0 demand-driven transform). Output buffers
  unboundedly on the readable side (TypeScript: the readable's queue, which
  the sink drains the codec's output into before the write settles; C++:
  the codec's buffer); a parked read is served as soon as any output exists
  (for deflate: the 2-byte zlib header from the first write, the rest at
  close-time flush).
- **Delivery (#16):** a default read receives a bounded piece of a write's
  output — at most 64 KiB under TypeScript, with or without
  `spec_compliant_streams` (the size of the chunks the sink queues), 4 KiB
  under C++ (the internal-stream read buffer) — and
  a BYOB read fills its view in both. A write's output is never a single JS chunk, however
  large. Output produced before a trailing-junk error goes to the waiting
  reads first under TypeScript with `spec_compliant_streams` (one piece
  each; WPT decompression-extra-input); C++, and TypeScript without the
  flag, reject the waiting read (#17).
- **Teardown from a read's `then` getter:** under TypeScript resolving a
  read runs inside the write or close that queues the output, so a getter
  that cancels the reader there leaves the rest of the output undelivered.
  The write or close still settles as a spec transform's or flush's would
  had it enqueued everything as one chunk: the write resolves (the
  writable then errors per #13), and the close resolves along with
  `writer.closed` and the cancel, as under C++. A readable errored
  meanwhile (the interop hook) rejects the close with its error, as the
  spec's flush does; a write still resolves, and both sides then expose
  the error.
- **Snapshot at write:** the codec consumes a copy taken synchronously
  inside write() (C++ adapter copy; TS strategy-size-callback snapshot).
  Post-write mutation/resize/detach cannot change what compresses; an
  already-detached chunk is a zero-byte no-op; shadowing metadata getters
  are never consulted.
- **Chunks:** ArrayBuffer, any view (offsets honored), empty and detached
  inputs are accepted by both. Strings (#1) and SharedArrayBuffers incl.
  SAB-backed views (#2) are accepted and encoded/copied by C++, and by
  TypeScript without `spec_compliant_streams`, but rejected by TypeScript
  with the flag per spec (Web IDL BufferSource without [AllowShared]).
  Everything else rejects with TypeError (#3 message) — after which the C++
  stream SURVIVES (later writes flow, clean close), as without the flag,
  while TypeScript with the flag errors both sides, the spec's
  transform-time error propagation (#4). The TypeScript pair passes WPT's
  bad-chunks files with the flag; the C++ configuration disables
  compression-bad-chunks.
- **Corrupt input** (DecompressionStream): the WRITE rejects (TypeError
  "Decompression failed.") and both sides error, in both implementations;
  the failure propagates through downstream pipes to consumers.
- **strict_compression_checks** (pinned): trailing bytes after the member
  reject the write ("Trailing bytes after end of compressed data"); close()
  before the member completes rejects ("Called close() on a decompression
  stream with incomplete data") — including close with no data at all.
  Closing a CompressionStream with no writes emits a valid empty member.
  `brotli` always gets these checks, with or without the flag (brotli.js
  runs in the legacy cell too).
- **Backpressure accounting (#8):** the C++ writer's `desiredSize` is inert
  (always 1), as is TypeScript's without `spec_compliant_streams`;
  TypeScript with the flag counts the in-flight chunk against the default
  HWM 1 and recovers. `writer.ready` is settled in both (no sustained
  backpressure signal under eager settlement).
- **BYOB:** the readable is byte-capable in both (legacy parity; WHATWG
  describes a default stream).
- **Termination:** `writer.abort(reason)` errors both sides; a pending read
  receives the reason re-created across kj under C++ (same type/message
  with `enhanced_error_serialization` pinned, different instance) vs the
  original instance under TS (#9); `writer.closed` gets the ORIGINAL
  instance in both. Writes after abort: C++ closed-TypeError (TS without
  `spec_compliant_streams` too, detaching the writer as C++ does) vs TS
  original reason (#10). Non-Error reasons are Error-ized by C++, delivered raw by
  TS (#11). The canceling reader's parked read: C++ (and TS without the
  flag) rejects with the reason, TS resolves done (#12). `readable.cancel()` errors the writable
  under TS with `spec_compliant_streams`; C++, and TS without the flag,
  leave it untouched — `writer.closed` stays pending until the next write,
  which rejects with the re-created reason (#13).
- **Reads:** a second concurrent default read rejects under C++ ("single
  pending read request"), as under TS without `spec_compliant_streams`,
  and parks under TS with the flag (#14); the thenable check runs
  once per read (#15). Under TS it runs inside the write delivering the
  chunk; a reader cancel from there stops the delivery, dropping the rest
  of the output, and the write resolves (the writable then errors per
  #13), where C++ has already settled the write.
- **tee():** both branches observe identical bytes; the single-branch
  cancel promise carries the identity suite's ledger #13 semantics (C++
  immediate, TS shared composite).
- **Bodies:** the four SELF-loopback tests drive compression through real
  HTTP serialization (close-signal propagation from JS streams into
  internal response-body writables) plus response-body decompression and
  multi-transform chains.
- The #6061 unhandled-rejection regression (Array.fromAsync over a failing
  DecompressionStream) is pinned under
  `unhandled_rejection_after_microtask_checkpoint` in both cells.

## Compatibility flags

The C++ cell pins every date-gated flag the implementation is subject to
(see the comment in `compression-cpp.wd-test`); the TS cell pins only
the streams flags the TypeScript implementation consults as C++ does
(`streams_enable_constructors`,
`transformstream_enable_standard_constructor`,
`streams_byob_reader_detaches_buffer`, `set_tostring_tag`),
`strict_compression_checks`
(consulted by the shared codec factory),
`unhandled_rejection_after_microtask_checkpoint` (isolate-level event
timing), and the internal-testing `expose_draining_reader`.

`compression-cpp-pedantic.wd-test` runs the full shared module set with the
dateless opt-in `pedantic_wpt` flag added to the main C++ cell's pinned
set, pinning the ABSENCE of pedantic effects: the compression classes'
internal-stream implementation consults the flag nowhere, and although the
pedantic-gated standard-streams machinery IS reachable from this suite's
surface (the pipe tests build real `TransformStream` sources), every
shared assertion holds unchanged — an enforced invariant against future
pedantic branches shifting anything the suite pins.

| Flag (enable date) | Selects | Unflagged behavior tested by |
| --- | --- | --- |
| `strict_compression_checks` (2023-08-01) | DS trailing-data + incomplete-close errors | `legacy-nonstrict.js` |
| `capture_async_api_throws` (2022-10-31) | invalid chunk rejects instead of throwing synchronously | `legacyInvalidChunkThrowsSynchronously` |
| `unhandled_rejection_after_microtask_checkpoint` (2026-03-03) | rejection-event timing the #6061 regression depends on | — |
| internal-stream flags (BYOB, abort queue, getters, tags, error serialization; see config comment) | generic internal-stream behaviors | identity suite legacy cell |

## Divergence ledger and assertion catalogue

[`README.md`](README.md) lists each behavior where C++ and TypeScript diverge, with the test that
pins it (the ledger, which `ledger #N` refers to), and what each module asserts. Update it with
the tests.

## Legacy (unflagged) behaviors

Guarded by `compression-cpp-legacy.wd-test` (C++,
`generate_all_compat_flags_variant = False`). `compression-ts-legacy.wd-test`
runs `legacyInvalidChunkThrowsSynchronously` and
`legacyAttributesAreOwnProperties` against TypeScript without
`spec_compliant_streams`, which consults `capture_async_api_throws` and
`workers_api_getters_setters_on_prototype`:

| Behavior | Asserted by |
| --- | --- |
| Trailing bytes after the member tolerated; member content delivered | `legacyTrailingDataTolerated` |
| close() with no data tolerated (empty output) | `legacyCloseWithoutDataTolerated` |
| close() mid-member tolerated | `legacyTruncatedMemberCloseTolerated` |
| Invalid chunk throws synchronously; the stream survives | `legacyInvalidChunkThrowsSynchronously` |
| `readable` and `writable` are own read-only data properties of each instance, writable first, and no prototype has them (no `workers_api_getters_setters_on_prototype`) | `legacyAttributesAreOwnProperties` |

Generic pre-flag internal-stream behaviors (BYOB in-place fills,
`[object Object]` stringification) are guarded by the identity suite's
legacy cell and not repeated here.
