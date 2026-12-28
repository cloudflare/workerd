# src/tests/streams/

Streams test suite, organized WPT-style: one subdirectory per functional area
(`identity/`, `encoding/`, `compression/`, `digest/`, `strategies/`,
`readable/`, `readable-byte/`, `writable/`, `transform/`, `piping/`,
`inspect/`, `r2-patterns/`, `iocontext/`, `cache/`, `htmlrewriter/`,
`formdata/`, `sockets/`, `scaling/`). Every
test here runs against **both** streams implementations — the legacy C++ one
(`src/workerd/api/streams/`) and the TypeScript one
(`src/per_isolate/webstreams/`) — to prove parity. A test that only makes
sense for one implementation's internals belongs elsewhere.

## Structure of a suite directory

```
identity/
  identity-modules.capnp     # THE module list, defined once (see below)
  identity-cpp.wd-test       # runs the modules against the C++ implementation
  identity-ts.wd-test        # runs the *same* modules against the TS implementation
  identity-ts-compat.wd-test # the same, with spec_compliant_streams off (see below)
  main.js                    # entry point: explicit re-exports of every test
  which-impl.js              # exports usingTsImpl and tsSpec (see Divergences)
  <behavior>.js              # one file per behavior, small and single-purpose
  BUILD.bazel                # wd_test() targets over glob(["*.js"]) + the .capnp
```

- **One file, one behavior.** Decompose aggressively; the filename names the
  behavior. Shared setup helpers go in the file that needs them until a real
  need for a shared helper module appears.
- **`main.js` uses explicit named re-exports, never `export *`.** A name
  collision between two modules must be a load-time SyntaxError, not a
  silently dropped test.
- **The module list is defined exactly once**, as a
  `List(Workerd.Worker.Module)` constant in `<name>-modules.capnp`, which
  both main configs import and reference (`modules =
  IdentityModules.modules`). Sharing the test modules is the point:
  behavioral drift between the implementations fails one config or the
  other, and a single source of truth makes it impossible for the two cells
  to embed different code. A new test module is added in two places only:
  the `.capnp` constant and `main.js`. (`embed` paths resolve relative to
  the `.capnp` file; the legacy cell's deliberately different, smaller list
  stays inline in its own config.)

## Compatibility flags, not dates

Configs do **not** set `compatibilityDate`. The `wd_test` variant machinery
owns the date axis (`@` runs at 2000-01-01, `@all-compat-flags` at
2999-12-31) and the tests must pass at both extremes. Every date-gated
behavior a test depends on is pinned by naming its flag in **both** configs.
Each suite's `<name>-cpp.wd-test` documents its pinned set with a one-line
reason per flag, and the suite's AGENTS.md tables the flags against the
legacy tests that guard their unflagged sides. The TypeScript implementation
hard-codes the modern side of most of them, so pinning them also keeps the
two cells comparable at the oldest date. Dateless opt-in flags that gate behaviors on
a suite's surface (e.g. `pedantic_wpt`) get a dedicated cell running the
full shared module set with the flag added, with the flag-off side pinned
in the legacy cells.

If a test fails only under `@all-compat-flags`, a date-gated flag changes the
behavior: identify it (`compatibility-date.capnp`) and pin it, don't pin a
date.

## Legacy (unflagged) cells

Pinning flags in the main configs means the suite never exercises the
pre-flag behaviors — the ones workers with old compat dates still depend on
and that backward compatibility protects. Each suite therefore also carries a
`<name>-cpp-legacy.wd-test` cell that omits the semantic flags entirely and
asserts the original behaviors as a regression guard (separate `legacy-*.js`
modules with their own `legacy-main.js` entry point). The TypeScript
implementation hard-codes the modern side of most of these flags, but
consults the following as C++ does, so the legacy tests of each also run in
TypeScript cells:

| Flag | TypeScript cells running its unflagged side |
| --- | --- |
| `streams_byob_reader_detaches_buffer` | `identity-ts-legacy`, `readable-byte-ts-nodetach`, `src/tests/node/net`'s `net-ts-legacy` |
| `streams_enable_constructors` | `readable-ts-legacy`, `readable-byte-ts-legacy`, `writable-ts-legacy`, `piping-ts-legacy`, and in `src/tests/node`, `stream-ts-legacy` and `http-server-ts-legacy` |
| `transformstream_enable_standard_constructor` | `transform-ts-legacy`, `transform-ts-legacy-gate` (with this flag but not `streams_enable_constructors`), `encoding-ts-legacy`, `cache-ts-legacy`, and `src/tests/node`'s `stream-ts-legacy` |
| `strip_bom_in_read_all_text` (consulted by the C++ bridge, which builds a TypeScript-backed body's text()) | `readable-ts-legacy` |
| `set_tostring_tag` | `identity-ts-legacy`, `digest-ts-legacy`, and in `src/workerd/api/tests`, `webfs-untagged-ts-test` |
| `internal_writable_stream_abort_clears_queue` (without `spec_compliant_streams` only) | `identity-ts-legacy` |
| `fixup-transform-stream-backpressure` (without `spec_compliant_streams` only) | `transform-ts-legacy-backpressure`, `encoding-ts-legacy-bp` |
| `encoder_stream_spec_compliant_backpressure` (without `spec_compliant_streams` only) | `encoding-ts-legacy-hwm`, `encoding-ts-legacy-bp` |
| `writable_stream_spec_compliant_writer` (without `spec_compliant_streams` only) | `writable-ts-legacy-writer` |
| `pipe_to_backward_propagation` (without `spec_compliant_streams` only) | `piping-ts-legacy-backward` |
| `capture_async_api_throws` (without `spec_compliant_streams` only) | `writable-ts-legacy-writer`, `identity-ts-legacy`, `encoding-ts-legacy`, `compression-ts-legacy` |
| `workers_api_getters_setters_on_prototype` (without `spec_compliant_streams` only) | `readable-ts-legacy`, `writable-ts-legacy`, `transform-ts-legacy`, `identity-ts-legacy`, `encoding-ts-legacy`, `compression-ts-legacy`, `digest-ts-legacy` |
| `spec_compliant_property_attributes` (without `spec_compliant_streams` only, for the `length` of CompressionStream and DecompressionStream; experimental, so only WPT, which forces it, runs its flagged side, in `src/wpt:compression-ts-compat`) | `compression-ts-compat` |

A TypeScript legacy cell runs only these flags' legacy tests (through an
entry point of its own, `legacy-ts-main.js`, where the C++ cell's legacy
tests cover other flags too), and pins the divergences of the flags it does
not consult. A TypeScript main cell pins each of these flags that its C++
twin pins. Every legacy cell's `wd_test` sets
`generate_all_compat_flags_variant = False`, since the 2999-12-31 variant
would turn the omitted flags back on and contradict the cell's purpose.

## Main cells track current defaults

`<name>-cpp.wd-test` and `<name>-ts.wd-test` must always reflect the
behavior a newly created worker gets today. When a new streams-relevant
compatibility flag lands in `compatibility-date.capnp`, the suite is updated
in the same change:

1. **Pin the new flag in the main config of every implementation whose
   behavior it changes.** The C++ cell pins every semantic flag it is
   subject to. The TS cell stays minimal, pinning only flags the TypeScript
   implementation actually consults (the table above) — its omissions are
   themselves an assertion of flag-indifference (see the comment in
   `identity-ts.wd-test`).
2. **Update the shared tests to assert the new default behavior**, using the
   `which-impl` pattern wherever the implementations diverge under the new
   flag.
3. **Preserve the outgoing behavior as a legacy test.** Add `legacy-*.js`
   module(s) asserting the pre-flag behavior, run by the unflagged
   `<name>-cpp-legacy.wd-test` cell, and by a TypeScript legacy cell too if
   the TypeScript implementation consults the flag. If the pre-flag
   behavior cannot be reproduced by the fully-unflagged cell — for example,
   it only manifests in combination with some other flag being on — add a
   dedicated legacy config pinning exactly that combination, again with
   `generate_all_compat_flags_variant = False`.

A main cell that lags the current defaults is a bug in the suite: it means
the behavior new workers actually receive is untested. Legacy assertions are
never deleted while the C++ implementation still serves workers pinned to
older compat dates.

## Divergences

Where the implementations deliberately differ, do not loosen the assertion to
whatever both happen to satisfy. Branch on the implementation and assert each
side's exact behavior:

```js
import { usingTsImpl } from 'which-impl';

const expected = usingTsImpl ? RangeError : TypeError;
throws(() => new IdentityTransformStream({ highWaterMark: -1 }), expected);
```

`which-impl.js` reads the cell's `USING_TS_IMPL` binding (see Selecting the
implementation). This pins every known divergence: if either implementation
changes its side, the corresponding cell fails. Document each divergence in
the header comment of the file that asserts it.

Where `spec_compliant_streams` decides the TypeScript side (see The
spec_compliant_streams flag), branch on `tsSpec` instead, which is true only
in a TypeScript cell with the flag on. The `-ts-compat` cell then asserts the C++
side.

## Selecting the implementation

The `TS_WEB_STREAMS` autogate swaps in the TypeScript implementation for
the whole process, so the `<name>-ts.wd-test` config enables it in its
`autogates` list. User code cannot read autogates, so every cell of a suite
with a `which-impl.js` also declares the implementation it runs through a
`USING_TS_IMPL` JSON binding on its test worker: `true` in the TypeScript
cell, `false` in the C++ cells. The C++ cells set
`all_autogates_variant_excludes = ["ts-web-streams"]` in `BUILD.bazel`, so
that their `@all-autogates` variants enable every other autogate without
swapping in the TypeScript implementation.

A config that runs both implementations side by side, such as the
cross-implementation JS RPC tests, cannot use a process-wide autogate. It
keeps selecting the TypeScript implementation per worker with the
`typescript_implemented_streams` compatibility flag.

## The spec_compliant_streams flag

With `spec_compliant_streams` on, the TypeScript implementation follows the
WHATWG Streams spec. With it off, the TypeScript implementation reproduces
the C++ implementation's behaviors, including where those depart from the
spec. The flag has no effect on the C++ implementation.

Each suite with a `which-impl.js` runs the TypeScript implementation in both
modes:

- `<name>-ts.wd-test` pins `spec_compliant_streams`. Without the pin, its
  default variant, at 2000-01-01, would run with the flag off.
- `<name>-ts-compat.wd-test` names the flag's disable name, `legacy_streams`,
  which keeps the flag off at every date, the `@all-compat-flags` variant
  included. It pins the TypeScript cell's flags and also the ones the C++
  main cell pins beyond those, so that the C++ expectations it asserts hold
  under the C++ cell's flags.

The TypeScript legacy cells set neither flag name, so they run with the
flag off.

WPT runs the same three ways: `src/wpt:streams` (C++, `streams-test.ts`),
`streams-ts` (the flag on, `streams-test-ts.ts`) and `streams-ts-compat` (the
flag off, `streams-test-ts-compat.ts`), and likewise `compression`,
`encoding` and `fetch/api`. WPT targets force
`pedantic_wpt` and `spec_compliant_property_attributes`, so the `-compat`
targets check that flag-off TypeScript consults them at C++'s sites. Their
expectations are the C++ target's, less the tests they pass, plus the
failures of the C++ behaviors they do not reproduce, each marked with the
behavior's ID.

## What enabling TS_WEB_STREAMS changes

The autogate swaps the implementation for every Worker in the process,
whatever its compatibility date. `spec_compliant_streams` is experimental
and has no enable date, so every Worker the gate reaches runs the
TypeScript implementation with the flag off, which reproduces the C++
behaviors the suites pin: each ledger's Flag off column says which.
Enabling the gate accepts the behaviors it does not reproduce:

- **`util.inspect` output.** `inspect/` has no ledger: its one divergence
  is the whole suite, the TypeScript streams having no custom
  `util.inspect`, so that every stream inspects as a bare `ClassName {}`,
  with the flag on or off.
- **Constructor source text**, which is `[native code]` only under C++
  (`encoding/` #5, and the `api-surface.js` of `identity/` and
  `compression/`).
- **Constructor prototypes.** `DigestStream`'s constructor inherits from
  `WritableStream` (`digest/` #1), and `FixedLengthStream`'s from
  `IdentityTransformStream`, where C++'s inherit from `Function.prototype`.
- **Constructor lengths.** `IdentityTransformStream.length` is 3 and
  `FixedLengthStream.length` is 2, where C++'s are 0.
- **What only garbage collection shows:** `readable/` #19, `transform/`
  #18.
- **C++ defects:** `readable/` #9, #10 and #28 in part, #20, #36 and #37;
  `readable-byte/` #24, #25 in part, #26, #45 and #46; `transform/` #20 in
  part; `piping/` #12 and #15.
- **`byobRequest` and the queued tee model:** there is no request over a
  tee branch's read (`readable-byte/` #47, `r2-patterns/` #2), nor for a
  default read of a byte source without `autoAllocateChunkSize`
  (`readable-byte/` #5), whose read is otherwise served as C++ serves it.
- **Default read buffers.** A default read of an identity stream, a
  FixedLengthStream or a native body returns a view over a buffer of the
  chunk's size, where C++'s view is over a 4096-byte buffer
  (`value.buffer.byteLength`).
- **Other rows not reproduced:** `readable/` #40 (a BOM split across
  chunks) and #41 (reached only through the cross-request warning);
  `identity/` #27 (the tee buffer limit) and #28 (use from another
  request); `piping/` #19 (the pipe-cycle warning).
- **Unpinned details of reproduced rows**, which their Flag off cell
  names: `identity/` #9, #11, #16 and #20, and `compression/` #7.
- **Writable promise timing.** C++ settles every promise a writable
  returns a microtask late; flag-off TypeScript delays only `ready` and
  `abort()`'s (`writable/` #4 and #6). No suite pins the others; six
  ordering tests in `src/wpt/streams-test-ts-compat.ts` fail for them.
- **Read timing.** When `enqueue()` and then `close()` settle a pending
  read and the reader's `closed`, `closed` settles first, where C++
  settles the read first. An identity write and the read that takes it
  settle within microtasks, the read first, where C++ settles them only
  after a macrotask, the write first if it was made first.
- **Messages** of the TypeErrors from `ReadableStream.from(5)`,
  `getReader({ mode: 'x' })`, `new FixedLengthStream()` given -1, NaN or
  nothing, `new IdentityTransformStream(1)`,
  `new TextDecoderStream('utf-8', 1)` (whose TypeScript text names
  `TextDecoder`) and `new CompressionStream(undefined)`, and the text of
  "Illegal invocation", to which C++ adds a link to its documentation.
- **Integers past 2 \*\* 53.** C++ holds highWaterMarks and queue totals
  as 64-bit integers, which flag-off TypeScript holds as doubles, rounding
  those past 2 \*\* 53 before it narrows a desired size to an `int`: with
  a highWaterMark of `2n ** 64n - 1n`, a writable's desiredSize is -1 in
  C++ and 0 flag-off (`readable/` #10 and #44, `writable/` #9).
- **`@@asyncIterator`**, the same function as `values()` (`readable/`
  `asyncIteratorShape`), and stack traces, which show the TypeScript
  implementation's frames.
- **IDL shape** (see IDL shape below).

With the flag on, every ledger row is a divergence:

| Suite | Ledger rows |
| --- | --- |
| `compression/` | 17 |
| `digest/` | 3 |
| `encoding/` | 10 |
| `identity/` | 30 |
| `piping/` | 24 |
| `r2-patterns/` | 5 |
| `readable/` | 44 |
| `readable-byte/` | 50 |
| `strategies/` | 7 |
| `transform/` | 28 |
| `writable/` | 25 |

The node suites (`src/tests/node/`) carry ledgers of their own. Some
kinds of divergence recur across suites:

- **Error messages.** Rows in nine of the ledgers differ only, or also, in
  a message, such as the TypeError a locked stream fails a pipe with
  (`piping/` #18).
- **Constructor source text**, as above.

## Running

```
bazel test //src/tests/streams/...
```

Targets per suite: `<name>-cpp@`, `<name>-ts@`, `<name>-ts-compat@`, each
with an `@all-compat-flags` variant, plus `@gc-stress` (off-by-default; run with
`--test_tag_filters=`), and an `@all-autogates` variant, which leaves the
C++ cells on the C++ implementation.
`workerd test` requires an exported `test()` handler per case; assertions
come from `node:assert` (`nodejs_compat` is in both configs' flag lists).
The `scaling/` suite is the exception to the variant set: it times shapes at
80k-160k entries, so it has no `@gc-stress` variant, skips the sanitizer
builds, and its C++ cell is `off-by-default` (see its `AGENTS.md`).

## Streams tests that live elsewhere (by design)

- `src/tests/node/` — the Node.js compatibility layer's USE of web
  streams (`node:stream` adapters, `node:net` sockets, the `node:http`
  client and server), under the same suite rules and the same cpp/ts
  cells; each suite's `AGENTS.md` there carries its own ledger. A pure
  web-streams behavior found through the node layer is pinned here, not
  there (e.g. `readable` ledger #18).
- `src/workerd/api/tests/js-rpc-streams-*` — stream serialization over
  JS RPC (including ts-impl cells); owned by the worker-rpc domain.
- `src/workerd/api/tests/ts-webstreams-test.js` — TypeScript-impl
  internals (native/buffer/iterable bodies ARE ts streams, pumpTo);
  single-implementation by nature.
- Security regression singles in `src/workerd/api/tests/`
  (streams-byob-close-reentry, streams-byob-concurrent-readatleast,
  streams-byte-cancel-uaf, streams-byte-handlePush-uaf,
  streams-circ-ref-regression, streams-consumer-reentry-gc,
  streams-internal-read-buffer-gc, autovuln-*) — authoritative
  crash/UAF repros, deliberately not merged into suites.
- `src/workerd/api/streams/streams-test.js` — `partiallyReadStream`
  (needs a KV binding).

## IDL shape (deliberately not pinned here)

WebIDL function metadata — operation `.length` values (optional
arguments do not count), and promise-typed attributes/operations
REJECTING rather than throwing on a broken `this` — is enumerated
per-implementation by WPT's `idlharness.any.js`: the C++ implementation
carries the known deviations as expectedFailures in
`src/wpt/streams-test.ts`; the TypeScript implementation matches spec.
With `spec_compliant_streams` off, it keeps C++'s synchronous throw for a
foreign `this` on the readers' `read()`, `cancel()` and `closed` (pinned
in `readable-byte/`'s `reader-brand-checks.js`) and on `pipeTo()`
(`piping/` #5), whose idlharness failures
`src/wpt/streams-test-ts-compat.ts` lists.
The suites do not duplicate that enumeration.
