# connect() sockets × streams

The readable/writable stream halves of `connect()` TCP sockets under
both stream implementations. **The tests are the normative artifact.**
The general Socket surface (startTls, secureTransport, DNS overrides,
the connect-handler protocol, HTTP-over-socket) is owned by
`src/workerd/api/tests/` (http-socket-test, connect-handler-test,
starttls-*); this suite owns the STREAMS interaction only.

## Infrastructure

A node sidecar (echo-server.js) runs three TCP servers, their ports
delivered through `fromEnvironment` bindings (`STREAMS_ECHO_PORT`,
`STREAMS_GREET_PORT`, `STREAMS_STALL_PORT`, plus `SIDECAR_HOSTNAME`):

- **echo**: echoes every byte; on client half-close, flushes and ends
  (the client's readable reaches EOF after the full echo).
- **greet**: writes one fixed message and ends immediately.
- **stall**: accepts and never reads, so a large write stays in flight.

`startTls()` detaches a socket's streams. The suite's network has no TLS
starter, so the upgraded socket then fails to open (logged as an
uncaught rejection); the detach itself has already happened.

Both cells need `experimental` (Socket) and an `internet` network
service allowing `private`. The suite's `.wd-test` files take no
`compatibilityDate` (wd_test injects `--compat-date`).

## Coverage

Five implementation divergences are pinned:

1. `cancelReadableSettlesSocket`: canceling a pending read rejects with a
   re-created `Error` carrying the cancel reason under C++, while
   TypeScript resolves the read done.
2. `detachRejectsPendingWrites`: at a `startTls()` detach, TypeScript
   rejects the pending writes inside the detach, so their rejections
   settle before the old socket's `closed` resolves; C++ resolves
   `closed` in the same callback and rejects the writes at least one
   event-loop turn later, once its canceled write's I/O reports back
   (`awaitIoLegacy`, then `drain()`). Neither order is specified
   (`startTls` and flush are workerd extensions); the TypeScript one
   reports the failed writes before the upgrade.
3. `nativePipeReleasesEndpoints`: once a native-to-native pipe settles,
   TypeScript's source reads done whatever the outcome, as it has been
   closed since its native half was extracted at the start; on an abort
   that is the spec's cancel. C++ errors the source with the pipe's error
   when the pipe is aborted or the source fails, and with an
   already-aborted signal touches neither endpoint. The spec leaves a
   failed source errored, as C++ does.
4. `closeSettlesPendingRead`: `socket.close()` with a read
   pending rejects the read with the socket's `TypeError` ("This socket
   has been closed.") under C++, while TypeScript resolves it done.
5. `invalidChunkFailsOnlyItsWrite`: a write of a chunk that is neither
   bytes nor a string rejects alone under C++, at once, and the writable
   stays usable; TypeScript errors the writable, as the spec does when a
   sink's `write()` fails.

| Test | Shape |
| --- | --- |
| `echoRoundTrip` | native writable brands/extractors are not reflected; write ×2, half-close via writer.close(), drain echo to EOF |
| `degenerateViewsWithHighWaterMark` | byte-counting writable (`highWaterMark`): detached/out-of-bounds typed-array and DataView views count and send nothing; the stream keeps writing |
| `nativeWritableHasNoBackpressure` | without a `highWaterMark`, a write in flight applies no backpressure (C++; writable ledger #27) |
| `stringSizesWithHighWaterMark` | byte-counting writable: a string counts its UTF-8 bytes (multi-byte sequences; 3 per lone surrogate, sent as U+FFFD) |
| `invalidChunkFailsOnlyItsWrite` | an object chunk behind a write in flight: diverges (5); without `spec_compliant_streams`, both valid writes are echoed |
| `nativeEndsConvertReasonOnce` | canceling a socket's readable and aborting its writable each run the reason's getters once; a getter that throws the second time does not matter |
| `greetReadsToEof` | server-initiated EOF: greeting then done, tail read `{done: true, value: undefined}` |
| `echoByobReads` | BYOB reader with recycled views over the socket readable, byte-exact |
| `echoReadAtLeast` | readAtLeast accumulates across TCP fragmentation |
| `pipeSocketReadableToJsSink` | socket → JS WritableStream via pipeTo |
| `pipeJsSourceToSocketWritable` | JS ReadableStream → socket writable, echo drained concurrently |
| `pipeSocketThroughJsTransform` | socket → JS TransformStream → JS sink |
| `pipeSocketToSocket` | greet socket's readable piped into the echo socket's writable |
| `pipeSocketToSocketClosesSource` | the same native-to-native pipe leaves the source locked and (TS, via the interop closed-promise) closed at the start; without `spec_compliant_streams`, still readable, as in C++ |
| `pipeBehindUnawaitedWrite` | header write not awaited, writer released, Response body piped in: echo is header then body; both endpoints unlocked after the pipe |
| `nativePipeReleasesEndpoints` | a Response body, an idle socket's readable (aborted mid-pipe), a Response body with an already-aborted signal, and a service-binding body that fails, each piped into a socket writable: both endpoints unlocked after the pipe; the writable closed or errored with the pipe's error (C++: untouched by the already-aborted signal); the source's state diverges (3) |
| `pipeBehindWriteBeforeStart` | the same within connect()'s turn, with the header still queued before the writable starts |
| `pipeOptionGetterLocksNativeEndpoint` | an option getter that takes a reader on a Response body, or a writer on the socket writable, fails the native-to-native pipe with a TypeError and leaves both endpoints as they were: the reader still reads the whole body, the body piped toward the locked writable still reads in full, and the writer's write is echoed |
| `cancelReadableSettlesSocket` | reader.cancel settles a pending peer read (C++ rejects; TS resolves done), then socket.close()/closed settle |
| `closeSettlesPendingRead` | socket.close() settles a pending peer read (C++ rejects with the socket's TypeError; TS resolves done), then closed resolves |
| `detachRejectsPendingWrites` | writes pending at startTls()'s detach (one in flight to the stall server, two queued) all reject with the same `Network connection lost.` error; the writable stays locked and (TS, via the interop closed-promise) is closed |
| `detachClosesIdleWritable` | startTls() with nothing pending: the writable is locked and (TS, via the interop closed-promise taken before the detach) closed at the detach |
| `largeEchoVolume` | 256 KiB continuous pattern, concurrent producer/consumer, byte-exact |
| `pendingSocketReadSettlesOnCloseAfterGc` | a pending read whose reader is unreachable, collected over by gc(), then socket.close(): settles as in divergence 4 |
| `pendingSocketReadSettlesOnCancelAfterGc` | a pending read with only its reader held (the socket unreachable), collected over by gc(), then reader.cancel(): settles as in divergence 1 |
| `pendingSocketReadSettlesOnPeerEofAfterGc` | a pending read with only the writer held, collected over by gc(), then writer.close(): the echo server's EOF resolves the read done |
