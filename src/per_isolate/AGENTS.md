# src/per_isolate/

Per-isolate JavaScript/TypeScript bootstrap: scripts that run synchronously
at context creation, before any user code. C++ entry point:
`src/workerd/api/per-isolate-bootstrap.c++`.

## EXECUTION MODEL

- Scripts are compiled as functions whose parameters are the
  pseudo-globals `require`, `module`, `exports`, `autogates`,
  `primordials`, `nativeOps` are in scope but NOT on `globalThis` (see
  `per_isolate-env.d.ts`).
- `nativeOps('name')` returns the object of the native ops of that name:
  the native functions the scripts need from C++ for one area (`url`,
  `events`, `types`, ...), as Node.js's `internalBinding()` returns a
  binding. `NativeOpsByName` in `per_isolate-env.d.ts` declares each set,
  and `src/workerd/api/per-isolate-native-ops.c++` implements them, but for
  `bootstrap`, whose ops reach the bootstrap's own state, in
  `per-isolate-bootstrap.c++`. In each context the object is created on
  first use, is frozen, has no prototype, and is the same every time; a
  module destructures what it needs at its top level. A new op goes into
  the set of its area, or a set of its own, never into another area's.
- **The nativeOps boundary is never assumed to be safe from user code.**
  The bootstrap must never let user code reach `nativeOps`, an ops object
  or an op, but a sandbox escape or another vulnerability could, so the
  native side of every op is written defensively: it checks every argument
  and throws for what it doesn't accept, never relies on a precondition
  that only its bootstrap caller guarantees (the types in
  `per_isolate-env.d.ts` included), and cannot crash the process or break
  memory safety whatever it is called with. See `NativeOps` in
  `src/workerd/api/per-isolate-native-ops.h` for the rules.
  `nativeOps('fuzzilli')`, whose op crashes the process on purpose, is the
  one exception, and is empty except in builds with `WORKERD_FUZZILLI`.
- The scripts are the same in every build. What depends on a compile-time
  macro is gated in C++: the `#ifdef` goes around the `setNativeOp()` call,
  not the set, since `nativeOps()` throws for an unknown name. The op is an
  optional member in `per_isolate-env.d.ts`, and the script checks that it
  exists, as `main-post.ts` does for `fuzzilli()`.
- Two phases. `main.ts`, and every module it loads as it runs, may depend
  on autogates but not on compatibility flags, since a startup snapshot
  shares their effects between Workers with different flags.
  `runPostSnapshotBootstrap()` then runs `main-post.ts`, which installs
  what the flags gate. `nativeOps('bootstrap').getCompatFlags()` returns an
  object mapping every enable-flag to whether it is set from then on, and
  throws before: a module loaded in the main phase may call it only in a
  function that runs later.
- Module system is bootstrap CommonJS: `require('webstreams/queue')` +
  `module.exports = {...}`. The `src/node/` ESM-only rule does NOT apply
  here. Circular requires are a FATAL startup error — keep modules
  acyclic (e.g., `webstreams/ring-buffer`, `webstreams/compat` and
  `webstreams/records` are leaves, and `webstreams/view-extent` requires
  only `records`). `webstreams/compat` reads the flags as it loads, and
  `messages` and `common` require it, so a module loaded in the main phase
  takes its null-prototype helpers from `records`, not `common`.
- TypeScript `import type` / `export type` are used freely for type
  plumbing (fully erased; the loader only sees `module.exports`).
- `main-post.ts` installs the real stream globals (ReadableStream et al.)
  when the `typescript_implemented_streams` compat flag is enabled or under
  the `TS_WEB_STREAMS` autogate, and the C++ ones otherwise, plus the
  internal-testing `ReadableStreamDrainingReader` under
  `expose_draining_reader`, and the internal-testing cloneable
  `CloneableTestBox` (`testing/cloneable-test-box.ts`, tested over RPC in
  `src/tests/serialization/`) under `expose_serialization_test_class`.
- `main-post.ts` installs `URL` and `URLSearchParams` (`url/`), and
  `URLPattern` (`urlpattern/`); see `url/AGENTS.md` and
  `urlpattern/AGENTS.md`.
- Under the `TS_TEXT_DECODER` autogate, `main-post.ts` installs the TypeScript
  `TextDecoder` (`text-decoder.ts`), a WebIDL layer over the static methods
  of the Rust `nativeOps('encoding').TextDecoderUtil`
  (`src/rust/encoding/text_decoder.rs`), replacing the C++ `TextDecoder`
  class. When `text_decoder_cjk_decoder` is off, the Rust decoder calls ICU's
  `UConverter` directly for CJK encodings.
  TS `TextDecoderStream` (`webstreams/encoding.ts`), `EventSource`, and
  `url/urlencoded.ts` also use this `TextDecoder` when `TS_TEXT_DECODER` is
  enabled.
- `main-post.ts` installs `TextEncoder` (`text-encoder.ts`), a WebIDL layer
  over the static methods of the Rust `nativeOps('encoding').TextEncoderUtil`
  (`src/rust/encoding/text_encoder.rs`).
- `main.ts` installs `structuredClone()` (`structured-clone.ts`, a WebIDL
  layer over the native `nativeOps('serialization').structuredClone()`); its
  suite is in
  `src/tests/structured-clone/`, and its types in
  `types/defines/structured-clone.d.ts`.
- `main.ts` installs `reportError()`, which calls the C++
  `ServiceWorkerGlobalScope::reportError()` through
  `nativeOps('util').reportError()`; its types are in
  `types/defines/report-error.d.ts`. V8 would place a reported value
  that has no stack of its own, such as a string, at the wrapper's
  frame, so the C++ method takes the ErrorEvent's location from the
  first frame outside the bootstrap instead. A value with a stack of
  its own, such as an Error the bootstrap made, keeps V8's location,
  the innermost frame of that stack. Its suite is
  `src/workerd/api/tests/reporterror-test.js`.
- Under the `TS_CLOUDFLARE_GLOBAL` autogate, the `Cloudflare` global is the
  object `cloudflare-global.ts` makes, which replaces the C++ class's.
  `main.ts` defines it as a lazy data property
  (`nativeOps('bootstrap').defineLazyDataProperty()`), so the module loads
  when the global is first read. Its `compatibilityFlags` is a frozen copy of
  `nativeOps('bootstrap').getCompatFlags()`.
  `src/tests/cloudflare-global/AGENTS.md` describes the behavior and keeps
  the ledger of differences.
- Under the `TS_SCHEDULER` autogate, the `scheduler` global is the object
  `scheduler.ts` makes, which replaces the C++ class's. `main.ts` defines it
  as a lazy data property
  (`nativeOps('bootstrap').defineLazyDataProperty()`), so the module loads
  when the global is first read. Its `wait()` is the WebIDL layer over the
  native `nativeOps('scheduler').wait()`. `src/tests/scheduler/AGENTS.md`
  describes the behavior and keeps the ledger of differences.
- `main-post.ts` defines `MessageChannel` and `MessagePort` (`messagechannel/`)
  under `expose_global_message_channel`, as lazy data properties
  (`nativeOps('bootstrap').defineLazyDataProperty()`):
  `messagechannel/messagechannel` loads
  on first use, through them or through `cloudflare-internal:messagechannel`
  (`requireBootstrapExport()` in `per-isolate-bootstrap.h`), which
  `node:worker_threads` uses. Use the same for any other global few Workers
  need. A module loaded on first use runs after user code, so its top level
  must not read what user code can change, such as a constructor's
  `prototype`, which `extends` reads; see `EventTargetHeritage` in
  `messagechannel/messagechannel.ts`.
- `main.ts` defines `crypto`, `scheduler`, `performance`, `caches` and
  `Cloudflare` as lazy data properties of the global, as
  `JSG_LAZY_INSTANCE_PROPERTY` did. `native-globals.ts` creates each value,
  the C++ instance (`nativeOps('globals')`), when its global is first read,
  except `scheduler` under the `TS_SCHEDULER` autogate and `Cloudflare`
  under the `TS_CLOUDFLARE_GLOBAL` autogate, which the TypeScript modules
  make.
- `main.ts` installs `performance.now()` and `performance.timeOrigin`
  (`performance/`), which the C++ `Performance` class does not register, and
  `main-post.ts` names the getter as the flags say; see
  `performance/AGENTS.md`.
- `main-post.ts` installs `atob()` and `btoa()` (`atob-btoa.ts`) on the
  global scope's prototype; see `src/tests/atob-btoa/AGENTS.md`. Their types
  are in `types/defines/atob-btoa.d.ts`.
- `main.ts` installs `setTimeout()`, `clearTimeout()`, `setInterval()`,
  `clearInterval()` and `queueMicrotask()` (`timers.ts`), and `main-post.ts`,
  under `nodejs_compat_v2`, `setImmediate()` and `clearImmediate()`, on the
  global scope's prototype. They schedule through the global scope's C++
  methods (`nativeOps('timers')`); see `src/tests/timers/AGENTS.md`. Their
  types are in `types/defines/timers.d.ts`, but for `setImmediate()` and
  `clearImmediate()`, which the global scope's `nodejs_compat_v2` override
  declares.
- Under `global_navigator`, `main-post.ts` installs the `navigator` global.
  Under the `TS_NAVIGATOR` autogate it is the TypeScript one, with the
  TypeScript `Navigator` (`navigator.ts`), which replace the C++ ones, made
  when the context is created. Otherwise it is a lazy data property whose
  C++ instance `native-globals.ts` makes on the first read.
  `src/tests/navigator/AGENTS.md` describes the behavior and keeps the
  ledger of differences.
- The classes of the global scope that are still C++ are the nested types
  of `GlobalNestedTypes` (`api/global-scope.h`), whatever the flags, and
  `nativeOps('globals').getGlobalNestedTypes()` returns an instance.
  `main-post.ts` installs them, as the flags say, where `JSG_NESTED_TYPE` on
  the global scope did: `EventTarget` on `WorkerGlobalScope.prototype`, both
  the global's and the exposed class's, which JSG builds from different
  templates, the rest on the global scope's prototype, and under
  `spec_compliant_property_attributes` each also as an own, non-enumerable
  property of the global, `EventTarget` on the global scope's prototype as
  well. How JSG builds these classes depends on the compatibility flags, so
  nothing in the main phase may touch them: not `main.ts`, nor a module it
  loads, nor `primordials.ts`. `getGlobalNestedTypes()` throws there, as
  `getCompatFlags()` does. That is why `main-post.ts` installs the
  TypeScript Web Streams too, which extend and capture them. To move a
  class to TypeScript, drop it from `GlobalNestedTypes` and from
  `main-post.ts`. `api/per-isolate-bootstrap-test.c++` fails if no flags
  install a class of `GlobalNestedTypes`, and lists the flags that install
  them all.
  Under the `TS_EVENT_TARGET` autogate, `main-post.ts` then replaces the C++
  `EventTarget`, `Event` and `CustomEvent`, and the classes of the runtime's
  events with values of their own (`MessageEvent`, `OpenEvent`, `CloseEvent`,
  `ErrorEvent`, `PromiseRejectionEvent`), with the TypeScript ones, keeping
  their properties' places, and re-parents the runtime's C++ targets and
  events onto them, the global scope's prototype chain included; see
  `events/AGENTS.md`.
- Under the `TS_ABORT_SIGNAL` autogate as well, `main-post.ts` installs the
  TypeScript `AbortSignal` and `AbortController` (`abort/abort-signal.ts`),
  which replace the C++ classes in `api/basics.h`. The gate does nothing
  without `TS_EVENT_TARGET`, whose `EventTarget` they extend. A signal is an
  ordinary object with its state under V8-private keys, which the runtime
  reads and writes through `api/js-abort-signal.h`; its native consumers and
  RPC clones are on its `AbortSignalHandle` (`nativeOps('abort')`). The
  bootstrap's consumers of signals (streams, `scheduler.wait()`,
  `EventSource`, the `signal` option) reach either class only through
  `abort/abort-internals`. `src/tests/abort/AGENTS.md` describes the
  behavior and keeps the ledger of differences.
- Under the `TS_RPC_ENTRYPOINTS` autogate, `main-post.ts` loads
  `entrypoints.ts`, whose `WorkerEntrypoint`, `DurableObject` and
  `WorkflowEntrypoint` replace the C++ classes in `api/workers-module.h`.
  They are not globals: the module exports them to C++, which reads them by
  name (`EntrypointsBootstrap::getClass()`), so that
  `cloudflare-internal:workers` hands them out and
  `api::getEntrypointClasses()` gives them to the runtime, which recognizes a
  Worker's exported class by which of these constructors the class's own
  prototype chain reaches. `nativeOps('entrypoints')` checks the `ctx`
  argument as the C++ constructors' parameter types do.
  See `src/tests/entrypoints/AGENTS.md`.
- `storage.sql` of a Durable Object is the object `storage/sql.ts` makes, which C++
  loads when a Durable Object first uses it (`DurableObjectStorage::getSql()`). It
  is the API only: SQLite, the statement cache and the conversion of values are in
  C++ (`SqlStorage` in `api/sql.h`), which returns rows in batches. Its published
  types are in `types/defines/sql.d.ts`.
- Under `nodejs_compat_v2`, `main-post.ts` defines `Buffer` and `process`
  with `nativeOps('bootstrap').defineNativeDataProperty()`, writable,
  enumerable and configurable. Use it instead of `defineLazyDataProperty()`
  when reading the export can itself modify or delete the property.
  `node-globals.ts` resolves each one's module (`nativeOps('globals')`) when
  that global is first read; V8's default native setter replaces the property
  in place on assignment, and the getter writes the resolved value back if
  evaluation left the original property intact.
- `handlers.ts` holds the objects the runtime passes to a Worker's event
  handlers that are TypeScript rather than C++, such as the
  `AlarmInvocationInfo` a Durable Object's `alarm()` handler is given under
  the `TS_ALARM_INVOCATION_INFO` autogate. C++ requires it the first time it
  needs one in a context. Put a small handler argument here, not in a module
  of its own, as **OBJECTS THE RUNTIME HANDS TO USER CODE** below says; see
  `src/tests/alarm-invocation-info/AGENTS.md`.
- EventTarget subclasses reach the EventTarget they extend, C++ or
  TypeScript as the `TS_EVENT_TARGET` autogate says, only through
  `events/event-target-internals`; see `events/AGENTS.md`.
- Files are auto-discovered (`BUILD.bazel` and `tsconfig.json` both glob
  `**/*.ts`). No registration needed for new files. A file can't share its
  name with a directory, such as `crypto.ts` beside `crypto/`: their
  outputs in the bundle would clash.
- Local convention: no copyright headers in this directory's bootstrap
  scripts (deviation from the repo-wide new-file rule; keep consistent).
- `public-types.d.ts` lists the declarations the bootstrap contributes to
  the Workers types, which `types/` generates from what TypeScript emits
  here. A published class's signatures are its public declaration, unless
  the declaration takes a form the class cannot emit, which a
  `<module>.public.d.ts` beside it then has: see "Per-isolate declarations"
  in `types/AGENTS.md` for overloads, `@internal`, interfaces merged with a
  class, and hand-written declarations, and "Porting an API to the
  bootstrap" there for the steps that move an API's types from C++. The
  tsconfig sets `stripInternal`, so an `@internal` declaration is missing
  from every declaration file the bootstrap emits, not only from what the
  manifest publishes. `types/` is those files' only reader: embedder
  scripts type-check against `per_isolate-env.d.ts`.

## EMBEDDER SCRIPTS

An embedder can contribute scripts to the same bootstrap. It builds them with
`wd_ts_script_bundle(embedder_prefix = "<prefix>/", ...)`, wraps the bundle
in an `EmbedderBootstrap` (`src/workerd/api/per-isolate-bootstrap.h`), and
returns it from `Worker::Api::getEmbedderBootstrap()`.

- Order: `primordials`, workerd's `main` and `main-post`, then
  `<prefix>main`, all before the WeakRef globals are removed. The
  embedder's scripts run in the post-snapshot phase
  (`runPostSnapshotBootstrap()`), so they may call
  `nativeOps('bootstrap').getCompatFlags()` at the top level. A failure is fatal, as for workerd's.
- Every embedder script is named under the prefix; `require()` takes the
  full specifier (`require('embedder/foo')`, not `require('./foo')`).
- Embedder scripts share the require() cache and pseudo-globals and can
  `require()` workerd's scripts. workerd's scripts cannot `require()` the
  embedder's: nothing here may depend on what an embedder provides.
- `EmbedderBootstrap`'s constructor rejects a prefix that overlaps a
  workerd script name, so a new top-level directory here must not match
  an embedder's prefix.
- Test: `src/workerd/api/per-isolate-embedder-bootstrap-test.c++`, with
  its stand-in bundle in `src/workerd/api/tests/embedder-bootstrap/`.

## CONVENTIONS

- **Primordials discipline**: no bare prototype lookups on builtins after
  bootstrap captures; no `for...of` over patchable iterables. Capture
  methods/getters at module scope via `uncurryThis`. See the
  **PRIMORDIALS USAGE** section below for the full guide.
- **Built-ins and globals audit**: in debug builds the bootstrap runs under a
  `PerIsolateBootstrapAudit` (`src/workerd/api/per-isolate-bootstrap-audit.h`)
  until one context of its configuration (compatibility flags, embedder and
  autogates) has passed in the process. It fails the Worker's startup if a
  script broke one of these rules:
  1. A script does not change a JavaScript built-in: for every object
     reachable from the ECMAScript globals (`Array`, `Promise`, `Math`, ...)
     through property values, accessor functions and prototypes, it does not
     add, remove or redefine a property, replace the prototype or make the
     object non-extensible. This holds for the embedder's scripts too.
  2. A workerd script adds or removes a global only if the global is listed
     in `INSTALLED_GLOBALS` in `per-isolate-bootstrap-audit.c++`. A script that
     defines a new global adds its name there. The embedder's scripts are not
     held to this rule.

  The failure names what changed, such as `Array.prototype.foo: added`.
- **WebIDL sequences**: convert an iterable argument to a `sequence<T>`
  with `forEachOfIterable()` from `webidl-iterable`, which steps the
  iterator as WebIDL does, not as `for...of` does, nor as C++ JSG's
  `jsg::Sequence` does (`jsg-sequence.ts`, below). Readable
  streams step one pull at a time, so `webstreams/readable.ts` keeps its
  own steps.
- **JSG property capture trap**: readonly JSG properties live on the
  PROTOTYPE only under modern compat
  (`workers_api_getters_setters_on_prototype`, default-on 2022-01-31).
  Under older dates JSG uses `SetNativeDataProperty` on the INSTANCE
  template — an own native DATA property per instance; **no getter
  function exists anywhere to capture**. Use `captureJsgGetter` from
  `primordials.ts`: prototype-accessor capture with a plain-read fallback
  (an own data property read never consults the patchable prototype chain).
  Capture an inherited accessor from the prototype that defines it
  (Response's `body` from Body.prototype), and export the capture for the
  modules that need it rather than calling `captureJsgGetter` in them.
  The bootstrap runs for every worker regardless of compat date — both layouts
  must work. JSG *methods* are always on the prototype. Captures of the
  runtime's C++ classes are in `runtime-primordials.ts` (below), not
  `primordials.ts`.
- **Attributes that are instance properties**: an attribute that C++
  registers with `JSG_READONLY_INSTANCE_PROPERTY` (or the lazy variants) is
  an own data property of each instance whatever the flags, so a bootstrap
  class defines it as one (`navigator.ts`). Where the C++ getter returns a
  new object on each read, which no data property defined in JavaScript can,
  the class defines an own accessor without a setter instead
  (`navigator.languages`), and the suite's ledger records the difference.
- **A native property NEVER carries a JavaScript function or object as its
  data** (`SetNativeDataProperty()`, `SetLazyDataProperty()`). V8 serializes
  such a property into the isolate part of a startup snapshot, not the
  context's, and its data takes a copy of the whole context along: in a
  worker started from the snapshot the function runs in that copy, with
  other intrinsics and no bootstrap state.
- A module that keeps a C++ API's Illegal invocation error takes its message
  from `runtime-class.ts`.
- A module that takes over a C++ method with an `int` or a
  `jsg::USVString` argument, or a dictionary member of one of those types,
  converts it with `jsg-convert.ts`, which runs user code and throws as
  C++ JSG does.
- A module that takes over a C++ method with a `jsg::Sequence` argument
  converts it with `tryConvertSequence()` (`jsg-sequence.ts`), which runs
  user code and throws as C++ JSG does. Its element converter must convert
  as the C++ type's wrapper does (a `kj::String` with ToString, for one), and
  the array it returns is read by index. A native op or Rust handle takes the
  array; `jsg::Sequence` is not ported to Rust JSG.
- Internal cross-module surfaces are exported as a single namespace
  object (`internalsForPipe`, `nativeStreamInternals`), never
  re-exported to users.
- Internal class dispatch uses private-brand `in` checks, NEVER
  `instanceof` (classes reachable from the global have user-reachable
  `Symbol.hasInstance`). A cloneable class (below) brand-checks with a
  V8-private property instead.
- C++/bootstrap-only markers and extraction hooks are V8-private
  properties, keyed by `nativeOps('util').getPrivateSymbol(name)`
  (`v8::Private::ForApi`)
  and read and written as `object[key]`; C++ reaches them by the same name.
  The properties are neither reflected nor inherited, and the keys must stay
  in module scope. Ordinary symbols, including `getApiSymbol` results, are
  reflection-visible and are not secrets. A key that only one module may
  use is `nativeOps('util').newPrivateSymbol()` (`v8::Private::New`): it
  has no name, so C++ gives that module's objects their value through a
  function the module exports (kv/kv-namespace.ts's attachHandle()).
- **Structured serialization** (`structuredClone()`, `postMessage()`, RPC,
  Durable Object storage) goes through `serialization.ts`, a leaf module
  modelled on Node.js's js_transferable, which `main.ts` loads whatever the
  flags; `jsg/ser.h` describes the C++ side and the format. A class whose
  instances are not serializable marks each one with `markUncloneable()`,
  so that serializing it throws DataCloneError rather than copying it as a
  plain object. A cloneable class is set up once with `const cloneable =
  makeCloneable(ctor, deserializeInfo, clone, deserialize)`, after the
  class, and its constructor marks each instance with
  `markCloneable(this, cloneable)`. See "Classes Implemented in JavaScript"
  in `docs/jsg.md` for a complete example.
  - `deserializeInfo` (`'module:Export'`) is stored in serialized data,
    Durable Object storage included, so it can never change. A renamed
    class keeps its old export as an alias.
  - The module is required while the bootstrap runs: a reader finds only
    loaded modules, and any loaded class, whatever the compatibility flags
    expose, so untrusted data can make an instance of it. A reader may have
    different flags from the writer. Require the module whatever the flags
    if every reader must read the class (it replaces a C++ class under a
    flag); otherwise only under the flags that expose it (an experimental
    class, such as `testing/cloneable-test-box.ts`).
  - The export is a data property of `module.exports = { ... }`. The
    `per_isolate@eslint` test rejects TypeScript value exports, which
    compile to getters the deserializer can't call.
  - The deserializer makes an instance, an ordinary object, from
    `Export.prototype` without calling the constructor, then calls
    `deserialize()` once the whole value has been read. So the state
    `deserialize()` restores lives under V8-private properties, not
    `#private` fields, which such an instance lacks, and is brand-checked
    the same way. `makeCloneable()` rejects a class that inherits from
    `Error`, as it does one that inherits from a built-in that V8 serializes
    itself.
  - `deserialize()` validates its data completely, with primordials only:
    the data may come from an untrusted peer. It reads the data's
    properties with `getOwnDataProperty()`, never `data.x` or
    destructuring, which read the prototype chain for a property the data
    lacks. It does not use other objects in it, whose own `deserialize()`
    may not have run yet.
- **ASCII runtime text**: the loader (`per-isolate-bootstrap.c++`) hands V8
  each script's bytes as a one-byte (Latin-1) string, without transcoding,
  so a non-ASCII character in a string or template literal reaches users as
  its UTF-8 bytes, mangled. Error messages use plain ASCII punctuation (no
  em dashes or other typographic characters); comments are exempt.

## OBJECTS THE RUNTIME HANDS TO USER CODE

An object the runtime gives a Worker, such as a handler's argument, that
replaces an instance of a C++ class under an autogate must look like that
instance to everything that reads it, not only to JavaScript reading its
properties. Two readers have relied on what a plain object lacks:

- **The Python SDK** decides what an object is by its constructor's name.
  The Python entrypoint converts a handler's arguments with Pyodide's
  `to_py()`, which turns an object whose constructor is named `Object` into
  a dict, and `_workers.py` (`src/pyodide/internal/workers-api/`) picks a
  wrapper by `constructor.name`. A plain object reaches a Python handler as
  a dict, without its attributes or methods.
- **The serializer** (`jsg/ser.c++`) throws `DataCloneError` for a C++
  instance, but copies a plain object, and reads the uncloneable mark only
  on an object whose prototype is neither `Object.prototype` nor null. If
  the TypeScript object could be cloned, stored or sent over RPC, a Worker
  that came to rely on it would break when the autogate is turned off.

The rule: with the autogate on, nothing may work that fails with it off,
and nothing outside JavaScript may see a different object. So write a
class, not a plain object:

- **Name the class as the C++ class**, so that `constructor.name` and
  `Object.getPrototypeOf()` match. Where the published type has the same
  name, make the class an expression (`const XClass = class X { ... }`)
  and keep the type an interface in the manifest; `handlers.ts` does this.
- **Don't install it as a global** unless the C++ class is one. User code
  can still reach the constructor as an instance's `constructor`, so the
  constructor takes a module-private token and throws
  `TypeError: Illegal constructor` without it, as a C++ class does.
- **Mark the prototype** with `markAsRuntimeClass()` and
  `removeToStringTagUnlessFlagged()` (`runtime-class.ts`), as `scheduler.ts`
  does, so that it has the `Symbol.toStringTag` and the
  `cloudflare:internal-class` marker JSG puts on the C++ class's prototype.
- **Define attributes** in the constructor, where C++ registers them with
  `JSG_READONLY_INSTANCE_PROPERTY`, as own read-only, enumerable,
  configurable data properties (`defineDataProperty()` in `handlers.ts`),
  in the order of the C++ instance's own keys.
- **Call `markUncloneable(this)`** (`serialization.ts`) in the constructor,
  so that `structuredClone()`, `storage.put()` and `postMessage()` throw
  `DataCloneError`. RPC already refuses an instance of any class.
- **Put methods on the prototype**, as JSG does, and brand-check the
  receiver with a private field (`#brand in this`), throwing the Illegal
  invocation error from `runtime-class.ts`, so that a detached call or a
  Proxy receiver throws as with C++. A method that a C++-made object gets
  through its prototype, such as an event's, checks a private symbol that
  the module set on the object instead.

On the C++ side, a signature that passes the object takes
`kj::OneOf<jsg::Ref<CppClass>, jsg::JsObject>`, never a bare
`jsg::JsObject`, as `ExportedHandler::AlarmInfo` (`api/global-scope.h`)
does. One function checks the autogate and makes either, calling the
module's export through `requireBootstrapExport()`
(`makeAlarmInvocationInfo()` in `api/global-scope.c++`).

The parity suite asserts the class name, `Illegal constructor`,
`Object.prototype.toString()` and the marker, the
`DataCloneError` of `structuredClone()`, `storage.put()` (where it has a
Durable Object) and RPC, and a detached and a Proxy call of each method,
the same in both cells: never as ledger rows. If Python Workers can receive
the object, a Python test that reads its attributes and calls its methods
generates its `@all-autogates` variant (`generate_all_autogates_variant` of
`py_wd_test()`), since Python tests otherwise never run with autogates on.

## PRIMORDIALS USAGE

Bootstrap code shares an isolate with user code. After bootstrap runs,
user code can replace or patch any global constructor, prototype method,
or well-known symbol accessor. Primordials are pre-user-code captures of
built-in functions and constructors that remain trustworthy regardless of
subsequent mutation. The captures of the language's and V8's built-ins are
in `primordials.ts`; the `primordials` pseudo-global is injected into every
bootstrap script's scope. The captures of the runtime's own classes that are
still C++ (`AbortController`, `EventTarget`, `TextDecoder`, `Response`, ...)
are in `runtime-primordials.ts`, which a script `require()`s. They come from
`GlobalNestedTypes`, not the global, and `main-post.ts` loads the module
first, before it installs a class or user code runs; it must not load in the
main phase, since how JSG builds those classes depends on the compatibility
flags.

**What primordials guarantee — and what they do not.** Primordials are
an **internal correctness** mechanism, not a security sandbox. The hard
security boundary is the V8 isolate: separate address spaces, no shared
mutable state between tenants. Within a single isolate, primordials
ensure that the runtime's own implementation (bootstrap code, built-in
API polyfills, internal bookkeeping) continues to function correctly even
when user code mutates built-in prototypes — whether by accident (sloppy
polyfills, test mocks) or by design (legitimate metaprogramming).
Without primordials, a user doing `Array.prototype.push = () => {}` or
`Promise.prototype.then = badFn` could break internal runtime code that
calls those methods, leading to silent data corruption, spec-violating
behaviour, or crashes. Primordials prevent that class of failure.

### When primordials ARE required

Use captured references whenever bootstrap code operates on **built-in
objects whose prototypes are reachable by user code**:

- **Method calls on built-in types.** `array.push(v)` dispatches through
  `Array.prototype.push` — use `ArrayPrototypePush(array, v)`.
  This applies to Map, Set, Promise, ArrayBuffer, TypedArray, DataView,
  String, and every other built-in with a mutable prototype.
- **Constructor calls.** `new Map()` uses the global `Map` — use
  `new primordials.Map()` (or `new SafeMap()` when you also need safe
  method dispatch — see below).
- **Static methods.** `Promise.resolve(v)` uses the global `Promise` —
  use `PromiseResolve(v)`.
- **Iteration of internal collections.** `for...of` calls
  `[Symbol.iterator]()` on the target, which is patchable on built-in
  prototypes. For arrays, use `SafeArrayIterator` or index-based loops.
  For Map/Set, use `SafeMap`/`SafeSet` (whose `[Symbol.iterator]` is
  overridden) or iterate with captured methods and
  `SafeMapIterator`/`SafeSetIterator`.
- **Metadata reads on views at trust boundaries.** `view.buffer`,
  `view.byteOffset`, `view.byteLength`, `view.length` are prototype
  accessors that user code can shadow or redefine. Use the captured
  getters: `TypedArrayPrototypeGetBuffer(view)`,
  `TypedArrayPrototypeGetByteLength(view)`, etc. Same for DataView
  equivalents.
- **Type identification.** Never use `instanceof` or `.constructor` for
  type checks — both are user-controllable. Use
  `TypedArrayPrototypeGetSymbolToStringTag(value)` for typed arrays
  (returns the internal `[[TypedArrayName]]` or `undefined`) and
  private-brand `#field in obj` checks for internal classes (V8-private
  properties for cloneable classes; see CONVENTIONS).

### When primordials are NOT required

Primordials protect bootstrap code from mutations to **built-in
prototypes**. They are **not needed — and actively wrong — when the goal
is to invoke user-defined behaviour**:

- **User-provided iterables / async iterables.** When an API accepts an
  `Iterable` or `AsyncIterable` from user code (e.g.,
  `ReadableStream.from(userIterable)`), you MUST call the user's
  `[Symbol.iterator]()` / `[Symbol.asyncIterator]()` — that is the API
  contract. Using `SafeArrayIterator` would bypass the user's iterator
  and break semantics. Standard `for...of` / `for await...of` is
  correct here.
- **User-provided callbacks.** Callbacks passed by user code (e.g.,
  `underlyingSource.pull`, `transformer.transform`, strategy `size()`)
  are user-defined functions — call them normally.
- **User-provided objects generally.** When reading properties from
  user-provided objects (e.g., the `init` bag in `new Request(url,
  init)`), normal property access is correct — you are consuming the
  user's API surface, not a built-in prototype.
- **Spread / `Array.from` on user iterables.** `[...userIterable]` and
  `ArrayFrom(userIterable)` both invoke the user's iteration protocol,
  which is correct when the spec requires consuming a user iterable.

The bright line: **primordials protect built-in prototype chains from
third-party mutation**. If the object is user-provided and you are
intentionally invoking user-defined protocols, use normal JS operations.

### Captured constructors vs Safe wrappers

The exports include both raw captured constructors and Safe wrappers.
These are NOT interchangeable:

- `primordials.Map` (= `MapCtor`): the original `Map` constructor,
  captured before user code runs. `new primordials.Map()` creates a
  real Map, but **method calls on it** (`.get()`, `.set()`, etc.) still
  dispatch through `Map.prototype` — which user code can patch.
- `SafeMap`: extends `MapCtor` with every method overridden to dispatch
  through captured primordials. `new SafeMap()` is safe for both
  construction and subsequent method calls. Same for `SafeSet`,
  `SafeWeakMap`, `SafeWeakSet`.

Use captured constructors (`primordials.Map`) only when you need `new`
but will access the instance exclusively through captured uncurried
methods (e.g., `MapPrototypeGet(map, key)`). Use Safe wrappers when you
want normal `map.get(key)` call syntax with pollution resistance.

### Promise patterns

- **`SafePromise`**: species-protected for the promises it creates;
  `.then()` / `.catch()` / `.finally()` use captured methods and
  `Symbol.species` is pinned. Static helpers (`SafePromise.resolve`,
  `.reject`, `.all`, etc.) are bound to `SafePromise`. Use for
  **internal-only** promise chains where species hijacking would be a
  concern. Converting an ordinary promise into one adds a microtask.
- **`PromiseResolve` / `PromiseReject` / `PromiseWithResolvers`**:
  captured statics bound to the original `Promise` constructor. Use for
  **user-facing** promises — the returned promise is a regular
  `Promise`, which is what spec algorithms and user code expect.
- **`PromisePrototypeThen` / `PromisePrototypeCatch` /
  `PromisePrototypeFinally`**: captured prototype methods. Use when
  chaining on an existing promise (internal or external) without
  relying on the prototype chain. They are the real
  `Promise.prototype.then` and friends, so on an ordinary promise they
  still run the species lookup (`promise.constructor`, then
  `Promise[Symbol.species]`); only the `then` property lookup itself is
  bypassed. JS has no species-free `then` (V8's C++ `Promise::Then`
  has one), so this exposure is accepted rather than worked around with
  extra promise hops.

### Accepted exposures

Two prototype-pollution classes are deliberately not defended against,
because every defense costs microtasks or a C++ call on the per-chunk
path, and the same pollution breaks the user's own code in every engine:

- `Promise[Symbol.species]` / `Promise.prototype.constructor` reaching
  `PromisePrototypeThen` on ordinary promises (above).
- `Object.prototype.then` intercepting a promise resolved with a plain
  object, notably the user's read promise, which the spec resolves with a
  `{ value, done }` result. Internal reads are not exposed: the backends
  settle them with results whose prototype chain has no `Object.prototype`
  (`createReadResult` in `webstreams/queue.ts`). Nor is body consumption
  through the C++ bridge, which resolves a null-prototype record (see
  KEY RULES in `webstreams/AGENTS.md`).

Internal-only records should still be null-prototype wherever nothing
requires the `Object.prototype` chain. How depends on how often the record
is made:

- Made once (module scope, a frozen constant): an object literal,
  `{ __proto__: kNullProtoObject, ... }`. Avoid `{ __proto__: null, ... }`,
  which creates a dictionary-mode object with slow properties.
- Made per chunk, per operation or per stream, and never reachable by user
  code: an instance of a class passed through `nullPrototypeRecord`
  (`webstreams/records.ts`), whose constructor sets every member. Any
  object literal with a `__proto__` member sets its prototype with a
  runtime call each time it is evaluated, about 20 times the cost of a
  plain literal or a class instance.
- With constant contents, however often it is used: hoist one frozen
  module-level constant instead of making it each time.

### Never expose primordials to user code

Primordial captures, Safe\* classes, and captured constructors are
**strictly internal**. Never assign them as properties on any object
reachable by user code. If user code can reach a Safe\* class instance,
it can traverse `Object.getPrototypeOf()` to reach the Safe class and
then the original captured constructor — potentially mutating it and
affecting all code that references it.

Consequences:
- Never return a `SafePromise` to user code — wrap with
  `PromiseResolve()` to return a regular `Promise`.
- Never store a Safe\* wrapper on a user-visible object property.
- Never expose captured constructors (e.g., `primordials.Map`) as API
  return values or properties.

The `module.exports` object from `primordials.ts` is `ObjectFreeze`-d
to prevent accidental mutation by downstream bootstrap scripts.

## ANTI-PATTERNS

- **NEVER** assume a JSG readonly property has a capturable getter (see
  the capture trap above).
- **NEVER** add a runtime require cycle between bootstrap scripts.

See also `webstreams/AGENTS.md` for streams-specific architecture and
anti-patterns.
