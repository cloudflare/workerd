# CompressionStream and DecompressionStream tests

Where the C++ and TypeScript implementations diverge, and what each module of this suite asserts.
The suite's contract and conventions are in [`AGENTS.md`](AGENTS.md). A bare `ledger #N` there and
in the tests is row N of the ledger below; the identity suite's ledger is named as such.

## Divergence ledger (C++ vs TypeScript)

The Flag off column is what the TypeScript implementation does with
`spec_compliant_streams` off, as the `-ts-compat` cell pins it; the
TypeScript column is the flag on. "as C++" means it reproduces the C++
column.

| # | Area | C++ | TypeScript | Flag off | Pinned in |
| --- | --- | --- | --- | --- | --- |
| 1 | String chunks | accepted, UTF-8 encoded (the reason WPT compression-bad-chunks is disabled there) | rejected TypeError | as C++ | `stringChunkDiverges` |
| 2 | SharedArrayBuffer / SAB-backed view chunks | accepted (copied out) | rejected TypeError (spec: BufferSource without [AllowShared]) | as C++ | `sharedArrayBufferChunkDiverges` |
| 3 | Invalid-chunk TypeError message | "This TransformStream is being used as a byte stream, but received an object of non-ArrayBuffer/ArrayBufferView type on its writable side." | "The provided value is not of type (ArrayBuffer or ArrayBufferView)" | as C++ | `invalidChunkAftermathDiverges` |
| 4 | Invalid-chunk aftermath | stream survives | both sides error (spec) | as C++ | `invalidChunkAftermathDiverges` |
| 5 | `TransformStream` inheritance + accessor placement | subclass; readable/writable inherited (the constructor itself does not inherit `TransformStream`'s, in either) | standalone; own accessors | as C++ | `transformStreamInheritance` |
| 6 | `constructor.length` | 0 (1 with the experimental `spec_compliant_property_attributes`, which only WPT sets) | 1 | as C++ | `constructorSurface` |
| 7 | Missing/undefined format | jsg type-boundary TypeError ("not of type 'string'") | ToString-coerced into format validation | as C++, except the message for a Symbol format | `nonStringFormatThrows` |
| 8 | `desiredSize` accounting | inert (always 1) | counts in-flight chunk, recovers | as C++ | `desiredSizeAccounting` |
| 9 | Abort reason to pending read | re-created (same type/message, different instance) | original instance | as C++ | `abortReasonIdentity` |
| 10 | Writes after abort | TypeError "This WritableStream has been closed." | original abort reason | as C++ | `writeAfterAbortDiverges` |
| 11 | Non-Error abort reasons | Error-ized (string becomes message) | original value | as C++ | `nonErrorAbortReasonSurfacing` |
| 12 | Canceling reader's parked read | rejects with the cancel reason | resolves done (WHATWG) | as C++ | `cancelSettlesPendingRead` |
| 13 | `readable.cancel()` → writable side | untouched; `writer.closed` stays pending, and writes and a close already made fulfill | errored; closed and the writes still queued reject with the reason | as C++ | `cancelReadableWritableAftermath`, `writesQueuedBeforeCancel` |
| 14 | Second concurrent default read | TypeError "single pending read request" | parked, served in order | as C++ | `secondConcurrentRead` |
| 15 | Thenable check per read resolution | once | same | no divergence | `thenInterceptionDuringReadResolution` |
| 16 | Default-read piece of a large buffered output | internal-stream read buffer (4 KiB) | 64 KiB | as TypeScript (deliberate): 4 KiB pieces cost a read each | `largeOutputDeliveredInBoundedPieces` |
| 17 | Output produced before a trailing-junk error, reads waiting | reads reject | each waiting read gets a piece, later reads error | as C++ | `trailingJunkAfterLargeOutput` |

## Assertion catalogue

| Module | Asserts |
| --- | --- |
| `api-surface.js` | toStringTag branding; codec factory not exposed; side stability; inheritance/placement (#5); ctor name/length/source (#6); `node:stream/web` re-exports are the same classes; accessor brand checks |
| `construction.js` | valid formats; invalid format exact message (case-sensitive); one-shot ToString coercion; non-string formats (#7) |
| `round-trip.js` | all-formats round trips (compression verified smaller); parked-read service with pinned deflate bytes; shared pump/concat/readAll helpers |
| `chunk-boundaries.js` | byte-at-a-time compression; 2-byte split decompression; all formats with 5-byte write chunks |
| `large-payload.js` | 400KB patterned payload, chunked writes, byte-exact round trip |
| `empty-stream.js` | close-with-no-writes emits a valid empty member; decompressing it yields EOF |
| `corrupt-input.js` | write-time rejection with "Decompression failed."; both-sides error; iteration rejection; bad magic bytes |
| `strict-checks.js` | trailing-data write rejection; close-with-no-data rejection; truncated-member close rejection |
| `chunk-types.js` | BufferSource acceptance incl. offsets; string (#1), SAB (#2), invalid-chunk message+aftermath (#3, #4) |
| `buffer-lifecycle.js` | snapshot-at-write: post-write mutation/detach/shrink invisible; already-detached no-op; detached/out-of-bounds typed-array and DataView views are no-ops; lying metadata getters never consulted |
| `byob.js` | BYOB reader fills a 2-byte destination with the gzip magic |
| `backpressure.js` | eager write settlement without reads; desiredSize accounting (#8) |
| `propagation.js` | abort rejects pending read (reason per #9), errors both sides; cancel settles parked read (#12); write-after-abort (#10); non-Error reasons (#11); writes after a queued close reject (message per impl) without disturbing the close or output; cancel→writable aftermath, and the writes and close queued before the cancel (#13); an abort errors the readable inside the call (parity) |
| `reentrancy.js` | thenable-check counts (#15); a reader cancel from a read result's `then` getter while the write is still delivering (the write resolves in both; TS drops the rest of the output and the writable errors per #13; C++ leaves the writable untouched per #13); the same cancel during `close()`'s flush (close, `writer.closed` and the cancel resolve in both); TS only: the interop hook erroring the pair from that getter rejects the close with the error, while a write it interrupts resolves and both sides expose the error; second concurrent read (#14); close from a read continuation with round-trip integrity; sibling tee cancel from a continuation |
| `tee.js` | branches byte-identical; single-branch cancel (identity ledger #13 semantics) with survivor draining |
| `draining-reader.js` | TS only (C++ asserts absence): expectedLength undefined; a closed stream's backlog swept in ONE read with done — a small one, and a 1 MiB one as its sixteen 64 KiB pieces; lock/release |
| `delivery-shape.js` | a 4 MiB single-write output read in bounded pieces (#16), byte-exact; BYOB views filled to their size; two pending reads take consecutive pieces (C++: #14); tee branches get bounded pieces; trailing junk after a large output with two reads waiting (#17) |
| `gc-interplay.js` | writer abort after wrapper GC; decompression through collected wrapper (codec handle liveness) |
| `pollution.js` | Object.prototype members (`type`, `autoAllocateChunkSize`, `expectedLength`, `start`, `size`, `highWaterMark`) reach neither the internal dictionaries nor a native body: a gzip round trip under pollution (neither implementation reads them) |
| `pipe-integration.js` | compress→decompress chains from user and TransformStream sources; through IdentityTransformStream; bad-data propagation through both transform kinds |
| `body-integration.js` | direct `Response(cs.readable)` body (same object, unlocked; byte-exact local arrayBuffer round trip); SELF-loopback HTTP: response-body decompression, multi-transform chain with completing pipeTo, compression/decompression pipelines into internal response bodies |
| `unhandled-rejection.js` | #6061: no spurious unhandledrejection with Array.fromAsync |
| `transfer.js` | structuredClone() rejects DataCloneError for both streams (parity) |
| `which-impl.js` | implementation detection |
