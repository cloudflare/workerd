# src/workerd/api/

All JavaScript APIs exposed to Workers: HTTP, crypto, streams, WebSocket, Cache, KV, R2, SQL, encoding, events, timers, scheduled/alarm handlers.

## STRUCTURE

```
*.h + *.c++          # Top-level API impls (http, headers, cache, blob, url, events, etc.)
crypto/              # WebCrypto + Node crypto: AES, RSA, EC, DH, HKDF, PBKDF2, X.509, JWK
streams/             # ReadableStream/WritableStream/TransformStream (internal + standard); has README.md
node/                # Node.js compat C++ layer; register new modules in NODEJS_MODULES macro in node.h
pyodide/             # Python Workers Pyodide/Emscripten bridge (7 files)
tests/               # JS integration tests (238 entries); each test = .js + .wd-test pair
```

## WHERE TO LOOK

| Task                           | Files                                                 |
| ------------------------------ | ----------------------------------------------------- |
| fetch / Request / Response     | `http.h`, `http.c++`                                  |
| Event / EventTarget / AbortSignal | `basics.{h,c++}`; subclasses in `events.h`, per-API headers; AbortSignal's native consumers and RPC state in `abort-signal-handle.{h,c++}` |
| Headers                        | `headers.h`, `headers.c++`                            |
| WebSocket                      | `web-socket.h`, `web-socket.c++`                      |
| Hibernatable WS (DO)           | `hibernatable-web-socket.h`                           |
| GlobalScope / addEventListener | `global-scope.h`, `global-scope.c++`, `basics.h`      |
| JS RPC / Fetcher               | `worker-rpc.h`, `worker-rpc.c++`                      |
| Durable Object state           | `actor-state.h`, `actor.h`                            |
| Streams internals              | `streams/` (see `streams/README.md` for architecture) |
| Crypto (WebCrypto)             | `crypto/crypto.h`, `crypto/impl.h`, `crypto/keys.h`   |
| Node.js compat (C++)           | `node/node.h` (NODEJS_MODULES macro), per-module .h   |
| URL / URLSearchParams          | `src/per_isolate/url/` (TypeScript); `url-bridge.h` (C++ side); `url.h` (legacy kj::Url backend) |
| Encoding (TextEncoder/Dec)     | `src/per_isolate/text-encoder.ts` + `src/rust/encoding/text_encoder.rs`; `encoding.h` (`TextDecoder`); stream variants in `streams/encoding.h` |
| Scheduled / Queue / Alarm      | `scheduled.h`, `queue.h`, `actor-state.h`             |
| HTMLRewriter                   | `html-rewriter.h`                                     |
| R2 storage                     | `r2-bucket.h`, `r2-multipart.h`                       |
| KV / SyncKV                    | `kv.h`, `sync-kv.h`                                   |
| SQL (DO)                       | `src/per_isolate/storage/sql.ts` (TypeScript API); `sql.h` (native side); `types/defines/sql.d.ts` (types) |
| Body mixin (shared Req/Res)    | `http.h` — `Body` class, `Body::Initializer` OneOf    |
| Readable/WritableStream from C++ | `js-readable-stream.{h,c++}` + `js-writable-stream.{h,c++}` — `JsReadableStream`/`JsWritableStream` abstractions, plus `JsReadableWritablePair` and `pipeTo`/`pipeThrough`; ALWAYS use these (not `jsg::Ref<ReadableStream>`/`jsg::Ref<WritableStream>`) outside `streams/`. New streams are minted with `JsReadableStream::create()`/`JsWritableStream::create()`; the `workerd-legacy-stream-alloc` clang-tidy check rejects `js.alloc<ReadableStream>`/`js.alloc<WritableStream>` anywhere else |

## CONVENTIONS

- `global-scope.h` forward-declares most API classes; `GlobalNestedTypes` registers the global scope's C++ classes as nested types, which the per-isolate bootstrap (`src/per_isolate/main.ts`, `main-post.ts`) installs on the global scope
- Event dispatch: runtime code fires events and queries listeners through `JsEventTarget` and makes events with the `JsEvent` factories (`js-event-target.{h,c++}`), never through `EventTarget::dispatchEventImpl()` or `js.alloc<Event>()` directly; the `workerd-legacy-event-dispatch` clang-tidy check enforces this. `JsEventTarget::dispatch()` takes a `DispatchExceptionPolicy` (PROPAGATE for runtime top-level delivery, REPORT for spec surfaces); UA-fired WebSocket/EventSource/MessagePort dispatches use REPORT plus a fail-fast reaction via `DispatchResult::firstException`. Events are untrusted by default; the `JsEvent` factories make trusted ones. `on<type>` handler attributes go through `EventTarget::setEventHandlerAttribute` (positioned trampoline listeners)
- AbortSignal: runtime code makes, reads and aborts signals through `JsAbortSignal` (`js-abort-signal.{h,c++}`), and types JSG parameters and dictionary members as `JsAbortSignal`, never `jsg::Ref<AbortSignal>`. There is no bridge for AbortController: a signal the runtime aborts itself, such as an incoming request's, is `JsAbortSignal::create(js, flag)` plus `triggerAbort()`. The `workerd-legacy-abort-signal` clang-tidy check rejects naming `AbortSignal` or `AbortController` outside `basics.{h,c++}`, `basics-test.c++` and the bridge
- Node.js compat: add C++ class + register in `NODEJS_MODULES(V)` macro in `node/node.h`; experimental modules go in `NODEJS_MODULES_EXPERIMENTAL(V)`
- URL is TypeScript (`src/per_isolate/url/`) over two backends: ada (`url_standard`) or the legacy kj::Url one (`url.h`'s `LegacyUrlHandle`)
- Streams has dual impl: internal (`streams/internal.h`) vs standard (`streams/standard.h`)
- A Rust crate for one API lives beside its C++, in `src/workerd/api/<crate>/`, not in `src/rust/`; read CRATE PLACEMENT in `src/rust/AGENTS.md` before adding one, and `src/rust/jsg/AGENTS.md` before porting a C++ API's JSG code
- Test naming: `tests/<feature>-test.js` + `tests/<feature>-test.wd-test`; C++ unit tests: `<feature>-test.c++`
