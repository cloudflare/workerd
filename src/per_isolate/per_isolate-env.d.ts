// Ambient type declarations for per-isolate bootstrap scripts.
//
// These pseudo-globals are injected via V8 context extras at runtime.
// They are NOT on globalThis and are NOT accessible to user code.

/**
 * Synchronously load a per-isolate script by specifier.
 *
 *   require('foo')           -> src/per_isolate/foo.ts
 *   require('./foo')         -> src/per_isolate/foo.ts
 *   require('utils/helpers') -> src/per_isolate/utils/helpers.ts
 *
 * Results are cached: repeated require() calls return the same exports object.
 * Circular dependencies throw a fatal error.
 *
 * Embedder bootstrap scripts are named under their prefix, e.g.
 * require('embedder/foo'), and only the embedder's scripts can require them.
 */
declare function require(specifier: string): any;

/**
 * CommonJS module object. Assign to module.exports to define what
 * require() returns for this script.
 */
declare const module: { exports: any };

/** Alias for module.exports (initial value). */
declare const exports: any;

/**
 * Autogate flags for the current process. Unlike compatibility flags
 * (per-worker, from nativeOps('bootstrap').getCompatFlags()),
 * autogates are process-wide and used for gradual rollout of risky changes.
 * Gate names use kebab-case (e.g., "v8-fast-api", "rust-backed-node-dns").
 * As for the compatibility flags, a gate that is off is absent and the
 * object has no prototype.
 */
declare const autogates: {
  readonly [key: string]: boolean;
};

/**
 * Captured built-in prototype methods and constructors, immune to
 * prototype pollution. Loaded before main.ts and injected automatically
 * into every bootstrap script's scope.
 *
 * See primordials.ts for the full list of captures.
 */
declare const primordials: {
  // Well-known symbols must be typed precisely so computed properties
  // using them (e.g., [SymbolAsyncIterator]) satisfy interface constraints.
  // NOTE: destructuring widens unique symbol → symbol. Files that need the
  // precise type for indexing should use primordials.SymbolXxx directly.
  readonly SymbolIterator: typeof Symbol.iterator;
  readonly SymbolAsyncIterator: typeof Symbol.asyncIterator;
  readonly SymbolToStringTag: typeof Symbol.toStringTag;
  readonly SymbolDispose: typeof Symbol.dispose;
  readonly SymbolFor: typeof Symbol.for;

  // uncurryThis accepts Function (the typeof-narrowed type) in addition to
  // properly typed callables, so callers don't need to cast after a
  // `typeof fn === 'function'` guard.
  readonly uncurryThis: <T extends ((...args: any[]) => any) | Function>(
    fn: T
  ) => T extends (...args: any[]) => any
    ? (thisArg: ThisParameterType<T>, ...args: Parameters<T>) => ReturnType<T>
    : (...args: any[]) => any;

  // fn.call(thisArg, ...args), immune to a patched Function.prototype.call.
  // Cheaper than uncurryThis(fn) for a function called a few times, as
  // a stream's source, sink and transformer callbacks are: uncurryThis
  // binds a new function.
  readonly FunctionPrototypeCall: (
    fn: Function,
    thisArg: unknown,
    ...args: unknown[]
  ) => any;

  // Uncurries the getter of `proto`'s own accessor `name`, typed as T; throws
  // if there is none.
  readonly getProtoGetter: <T>(proto: object, name: string | symbol) => T;

  // Uncurries the getter of a JSG readonly property `name` of `proto`, typed as
  // T. Under compat dates without workers_api_getters_setters_on_prototype the
  // property is an own data property of each instance instead, which the
  // result then reads.
  readonly captureJsgGetter: <T>(proto: object, name: string) => T;

  // Promise.resolve and Promise.reject, bound to the captured constructor.
  readonly PromiseResolve: {
    (): Promise<void>;
    <T>(value: T): Promise<Awaited<T>>;
  };
  readonly PromiseReject: <T = never>(reason?: unknown) => Promise<T>;
  readonly DOMException: typeof DOMException;

  // Everything else is loosely typed — add specific entries as needed.
  readonly [key: string]: any;
};

/**
 * The object of the native ops of each name, as nativeOps() returns it. Each
 * set of ops serves one area; the C++ header named with it describes its
 * members further. These types describe how the bootstrap calls the ops, not
 * what an op may assume of its arguments (see nativeOps() below).
 */
interface NativeOpsByName {
  // abort-bootstrap.h.
  abort: {
    // The DOM's "add an abort algorithm": `algorithm` runs when `signal`
    // aborts, before the 'abort' event, and never for a synthetic 'abort'
    // event. Consumed by the webstreams pipe.
    addAbortAlgorithm(
      signal: AbortSignal,
      algorithm: () => void
    ): AbortAlgorithmHandle;
    // Whether `signal` has aborted, read from its state rather than its
    // `aborted` property; undefined if `signal` is not an AbortSignal.
    getAborted(signal: unknown): boolean | undefined;

    // The DOM's "signal abort" with `reason` as given, undefined included,
    // where AbortController.abort() replaces undefined with an AbortError.
    signalAbort(signal: AbortSignal, reason: unknown): void;

    // The rest are the TypeScript AbortSignal's (abort/abort-signal.ts), under
    // TS_ABORT_SIGNAL.

    // The reason of an abort without one, a new AbortError with no stack,
    // which the caller captures with Error.captureStackTrace().
    newDefaultReason(): DOMException;
    // The first step of an abort with `reason`: records the exception native
    // consumers see, derived from the reason, which can run its getters. An
    // abort without a reason records none.
    settle(signal: object, reason: unknown): void;
    // Gives `signal` the exception of `source`, which has aborted.
    adoptSettled(source: object, signal: object): void;
    // Runs the native consumers of a signal that has aborted, and sends its
    // reason to its RPC clones.
    runNativeSteps(signal: object): void;
    // Whether an abort reason has arrived over RPC, and the reason, or
    // undefined. They take the signal's handle, which it keeps under
    // workerd:abortSignalHandle.
    hasPendingReason(handle: object): boolean;
    pendingReason(handle: object): unknown;
    // Arms the RPC subscription of a signal received over RPC.
    observe(signal: object): void;
    // Aborts `signal` with a TimeoutError after `delay` milliseconds.
    scheduleTimeout(signal: object, delay: number): void;
    // For AbortSignal's test-only methods.
    getNativeRegistrationCount(signal: object): number;
    dropRpcTriggers(signal: object): void;
  };

  // The bootstrap's own state and modules (per-isolate-bootstrap.h).
  bootstrap: {
    // Every compatibility enable-flag, in schema order, mapped to whether it
    // is set for the context. Disable-flags are absent, and the object has no
    // prototype, so a name that is no flag reads as undefined. Throws in the
    // main phase (main.ts and what it loads as it runs), which must not
    // depend on them; works from main-post.ts onwards.
    getCompatFlags(): { readonly [key: string]: boolean };
    // Defines key on target as a writable, configurable data property,
    // enumerable if enumerable is true, whose value is the key export of the
    // bootstrap module specifier, required when the property is first read
    // (V8's lazy data property). A read that throws leaves it lazy.
    defineLazyDataProperty(
      target: object,
      key: string | symbol,
      specifier: string,
      enumerable: boolean
    ): void;
    // Like defineLazyDataProperty, but V8 does not automatically replace the
    // property after a read; use when reading the export can change the property.
    defineNativeDataProperty(
      target: object,
      key: string | symbol,
      specifier: string,
      enumerable: boolean
    ): void;
  };

  // compression.h.
  compression: {
    // The C++ compression codec factory (newCompressionCodecCallback),
    // consumed by webstreams/compression.
    newCompressionCodec(mode: string, format: string): unknown;
  };

  // crypto/digest-bootstrap.h.
  digest: {
    createDigestContext(
      algorithm: string,
      toWellFormed: boolean
    ): DigestContext;
  };

  // UTF-8 (encoding.h) and base64 (bootstrap-utils.h).
  encoding: {
    // The exact UTF-8 byte length of a string as TextEncoder encodes it (a
    // lone surrogate counts the 3 bytes of U+FFFD), without encoding it.
    // Throws a TypeError for a non-string.
    utf8Length(str: string): number;
    // The global atob() (`decode` true) or btoa() (`decode` false) for an
    // argument already converted to a string: the result, or undefined where
    // the global throws an InvalidCharacterError. Throws a TypeError for a
    // non-string.
    base64(data: string, decode: boolean): string | undefined;
    // The Rust TextDecoderUtil (src/rust/encoding/text_decoder.rs), whose
    // static methods resolve encoding labels and decode BufferSources.
    // Undefined unless the TS_TEXT_DECODER autogate is on.
    TextDecoderUtil:
      | {
          readonly FLAG_FATAL: number;
          readonly FLAG_IGNORE_BOM: number;
          readonly FLAG_REPLACE_SURROGATES: number;
          readonly FLAG_LEGACY_CJK: number;
          resolveLabel(label: string): number | undefined;
          encodingName(encodingId: number): string;
          decode(encodingId: number, flags: number, input: unknown): string;
          createState(
            encodingId: number,
            flags: number
          ): { decode(input: unknown, flush: boolean): string };
        }
      | undefined;
    // The Rust TextEncoderUtil (src/rust/encoding/text_encoder.rs), whose
    // static methods are TextEncoder's encode() and encodeInto() without the
    // argument conversions. encodeInto() writes the code units read and bytes
    // written to `counts`.
    TextEncoderUtil: {
      encode(input: string): Uint8Array<ArrayBuffer>;
      encodeInto(input: string, dest: Uint8Array, counts: Uint32Array): void;
    };
  };

  // entrypoints-bootstrap.h: the checks entrypoints.ts makes of a `ctx`.
  entrypoints: {
    // Whether `value` is a DurableObjectState.
    isDurableObjectState(value: unknown): boolean;
    // Whether `value` is an ExecutionContext, the C++ one or the Rust one.
    isExecutionContext(value: unknown): boolean;
  };

  // The EventTarget seam (event-target-bootstrap.h). Bootstrap code reaches
  // these only through events/event-target-internals, which documents them.
  events: {
    setListenerCountHook(
      target: EventTarget,
      type: string,
      hook: (type: string, count: number) => void
    ): void;
    getEventHandlerAttribute(target: EventTarget, type: string): unknown;
    setEventHandlerAttribute(
      target: EventTarget,
      type: string,
      value: unknown
    ): void;
    dispatchEvent(
      target: EventTarget,
      event: Event,
      report: boolean
    ): { readonly exception: unknown } | undefined;
    createTrustedEvent(type: string): Event;
    createTrustedMessageEvent(
      type: string,
      data: unknown,
      source: object | null,
      lastEventId?: string,
      origin?: string | null
    ): MessageEvent;
    createTrustedOpenEvent(): Event;
    createTrustedErrorEvent(error: unknown): ErrorEvent;
    // Reports an exception a listener threw, as a C++ dispatch that reports
    // listener exceptions does: through the global scope's reportError()
    // inside a request, and to the console outside one. Does not throw.
    reportListenerError(exception: unknown): void;
    // For the TypeScript EventTarget's adoption of a C++ target: if `value`
    // is itself the wrapper of a C++ EventTarget, rather than an object that
    // inherits from one, the types whose listener counts it wants (see
    // nativeListenerCountChanged()). Otherwise undefined.
    describeNativeTarget(value: object): readonly string[] | undefined;
    // Tells an adopted C++ target that it now has `count` listeners of
    // `type`, one of its observed types. Runs no JavaScript.
    nativeListenerCountChanged(
      target: object,
      type: string,
      count: number
    ): void;
    // Tells the C++ global scope how many 'unhandledrejection' and
    // 'rejectionhandled' listeners it now has, together, so that a promise
    // rejection need not ask the bootstrap. Runs no JavaScript.
    rejectionListenerCountChanged(count: number): void;
    // For the TypeScript Event's adoption of a C++ event: if `value` is
    // itself the wrapper of a C++ Event, its type and a number whose bits
    // (EventTargetBootstrap::NativeEventFlag) give the rest of its state.
    // Otherwise undefined.
    describeNativeEvent(
      value: object
    ): readonly [type: string, flags: number] | undefined;
    // The constructors of EventTarget, Event and the C++ classes that extend
    // either directly and that install.ts re-parents, by class name.
    getNativeConstructors(): NativeEventConstructors;
  };

  // filesystem-bootstrap.h.
  filesystem: {
    // The C++ write-context factory, consumed by webfs/writable-file-stream.
    // Throws the DOMException that createWritable reports for an unopenable
    // file.
    createFileSystemWriteContext(
      fileHandle: object,
      keepExistingData: boolean
    ): FileSystemWriteContext;
  };

  // Fuzzing support. A set always exists, so an op that only some builds have
  // is an optional member, which a script checks for before using it.
  fuzzilli: {
    // Runs a command of the Fuzzilli fuzzer (api/fuzzilli.h), such as
    // FUZZILLI_PRINT, with its argument. Only in builds with WORKERD_FUZZILLI.
    fuzzilli?(operation: unknown, arg: unknown): void;
  };

  // request-io.h, and bootstrap-utils.h's isFetcher().
  io: {
    // The request-bound I/O handle, bound to the current request, or
    // undefined outside of one.
    createRequestIo(): RequestIo | undefined;
    isFetcher(value: unknown): boolean;
  };

  // MIME types (mimetype-js.h). Use mime/mime-type.
  mime: {
    // `[type, subtype, name0, value0, ...]`, lowercased but for the values,
    // or undefined if not a MIME type.
    mimeTypeParse(input: string): string[] | undefined;
    // A MIME type serialized; `params` lists names and values as
    // mimeTypeParse() does after the subtype.
    mimeTypeSerialize(type: string, subtype: string, params: string[]): string;
  };

  // navigator-bootstrap.h.
  navigator: {
    // The native half of the TypeScript Navigator (NavigatorNative in
    // api/global-scope.h).
    createNavigatorNative(): NavigatorNative;
  };

  // performance-bootstrap.h. Only performance/now uses these.
  performance: {
    // performance.now() on `this`: the Spectre-safe clock plus the native
    // perf-event accounting. It and requirePerformance() take the Performance
    // as a signature-checked `this`; call them through uncurryThis. See "THE
    // C++ CONTRACT" in performance/AGENTS.md.
    performanceNow(this: unknown): number;
    // The receiver check alone: does nothing for a Performance `this`.
    requirePerformance(this: unknown): void;
    // Performance.prototype, without creating the lazy `performance`
    // singleton, whatever the compat flags.
    getPerformancePrototype(): object;
  };

  // scheduler-bootstrap.h.
  scheduler: {
    // scheduler.wait() once its arguments are converted: the promise the C++
    // Scheduler::wait() returns for `milliseconds` and `signal`. Throws a
    // TypeError if `signal` is neither undefined nor an AbortSignal, and
    // outside of a request. Consumed by scheduler.
    wait(milliseconds: number, signal: unknown): Promise<void>;
  };

  // Structured cloning (jsg/ser.h).
  serialization: {
    // Structured-clones a MessagePort message (CloneMessageData in
    // per-isolate-native-ops.c++): transfers the elements of `transfer`, a
    // dense array the caller built, by the native serializer's rules (as
    // structuredClone() below), serializes the message, throwing on a
    // SharedArrayBuffer, and returns the deserialized copy.
    cloneMessageData(data: unknown, transfer: unknown[]): unknown;
    // The structured clone of `value` (jsg::structuredClone), transferring
    // the objects in `transfer`, a dense array the caller built. The native
    // serializer's rules apply: an ArrayBuffer or a view's buffer is
    // transferred, any other object throws a TypeError, and an uncloneable
    // value a DataCloneError. Consumed by structured-clone.
    structuredClone(value: unknown, transfer: object[] | undefined): unknown;
  };

  // What the bootstrap needs to know of either streams implementation
  // (bootstrap-utils.h).
  streams: {
    // Undefined for anything but a ReadableStream of either implementation.
    readableStreamState(
      value: unknown
    ): 'locked' | 'disturbed' | 'readable' | undefined;
    // `reason` re-created as the C++ implementation delivers a reason it
    // passes through a KJ exception; for a cancel, undefined becomes an Error
    // "Stream was cancelled.".
    tunnelStreamReason(reason: unknown, isCancel: boolean): unknown;
  };

  // The timer globals of timers.ts, which checks and converts the arguments
  // first, schedule through ServiceWorkerGlobalScope's methods
  // (api/global-scope.h). setImmediate() returns the C++ Immediate, which
  // node:timers also returns.
  timers: {
    // setTimeout() and setInterval(): the timer's id.
    setTimeout(
      callback: (...args: unknown[]) => unknown,
      delayMs: number,
      args: unknown[]
    ): number;
    setInterval(
      callback: (...args: unknown[]) => unknown,
      delayMs: number,
      args: unknown[]
    ): number;
    // clearTimeout() and clearInterval(): clears nothing unless `id` is a
    // positive safe integer.
    clearTimer(id: number): void;
    setImmediate(
      callback: (...args: unknown[]) => unknown,
      args: unknown[]
    ): NativeImmediate;
    // clearImmediate() of anything but null or undefined: ignores `value` if
    // it is not an Immediate.
    clearImmediate(value: unknown): void;
    queueMicrotask(callback: (...args: unknown[]) => unknown): void;
  };

  // V8's checks of a value's type.
  types: {
    isArrayBuffer(value: unknown): value is ArrayBuffer;
    isArrayBufferView(value: unknown): value is ArrayBufferView;
    isDataView(value: unknown): value is DataView;
    isPromise(value: unknown): value is Promise<unknown>;
    isProxy(value: unknown): boolean;
    isSharedArrayBuffer(value: unknown): value is SharedArrayBuffer;
    isUint8Array(value: unknown): value is Uint8Array;
    isAnyArrayBuffer(value: unknown): value is ArrayBuffer | SharedArrayBuffer;
  };

  // url-bootstrap.h, and bootstrap-utils.h's parseUrl().
  url: {
    // Parses an absolute URL with no base (ada, whatever the global URL is).
    parseUrl(
      input: string
    ): { readonly href: string; readonly origin: string } | undefined;
    // The ada members. `out` is a Uint32Array of 9: jsg::Url::Components'
    // offsets into the href, then the scheme type. `attribute` is a
    // UrlBootstrap::Attribute, 0 (href) to 9 (hash).
    urlParse(
      input: string,
      base: string | undefined,
      out: Uint32Array
    ): string | undefined;
    urlCanParse(input: string, base?: string): boolean;
    // Undefined only if the href setter rejected the value.
    urlUpdate(
      href: string,
      attribute: number,
      value: string,
      out: Uint32Array
    ): string | undefined;
    urlOrigin(href: string): string;
    // The legacy (kj::Url) members. createLegacyUrl() throws the legacy
    // parser's TypeErrors; tryCreateLegacyUrl() returns undefined instead.
    createLegacyUrl(input: string, base: string | undefined): LegacyUrlHandle;
    tryCreateLegacyUrl(
      input: string,
      base: string | undefined
    ): LegacyUrlHandle | undefined;
    // A handle with only an empty query: a URLSearchParams' own.
    createLegacySearchParams(): LegacyUrlHandle;
  };

  // urlpattern-bootstrap.h. An init is the nine members protocol to hash,
  // then baseURL, each undefined if absent. A compiled pattern is
  // hasRegExpGroups, then for each component protocol to hash its pattern
  // string, RegExp (undefined unless its type is 0, a regexp), group names,
  // UrlPatternBootstrap::ComponentType and exact value. urlPatternCompile()
  // throws "Failed to construct URLPattern"; urlPatternProcessInit() returns
  // the eight components, or undefined if the init does not process. The
  // legacy members throw the legacy parser's TypeErrors instead.
  urlpattern: {
    urlPatternCompile(
      input: string | UrlPatternInitList,
      base: string | undefined,
      ignoreCase: boolean
    ): unknown[];
    urlPatternProcessInit(init: UrlPatternInitList): string[] | undefined;
    legacyUrlPatternCompile(
      input: string | UrlPatternInitList,
      base: string | undefined,
      ignoreCase: boolean
    ): unknown[];
    legacyUrlPatternProcessInit(init: UrlPatternInitList): string[];
  };

  // V8 primitives with no JavaScript counterpart.
  util: {
    markPromiseHandled(promise: Promise<unknown>): void;
    getApiSymbol(name: string): symbol;
    // The key of the V8-private property `name`, which C++ reaches by that
    // name (jsg::JsObject::getPrivate() and setPrivate()). V8-private
    // properties are neither reflected by JavaScript nor inherited.
    getPrivateSymbol(name: string): symbol;
    // The key of a new V8-private property with no name, which no other code
    // can reach: only code given the key reads or writes it.
    newPrivateSymbol(): symbol;
    // Calls fn as a reaction to an already-resolved promise, through V8's
    // Promise::Then(), so scheduling runs no user code (no species lookup). A
    // throw rejects the reaction's promise, reported as unhandled.
    queueReaction(fn: () => void): void;
    // ServiceWorkerGlobalScope::reportError(): dispatches an ErrorEvent for
    // `error` at the global, and logs `error` unless a listener cancels the
    // event. A missing argument is undefined; the bootstrap rejects one first.
    reportError(error: unknown): void;
  };

  // Warnings about the Worker's code.
  warnings: {
    // Logs `message` once per isolate (IoContext::logWarningOnce()). Outside a
    // request it logs nothing, as the C++ streams implementation's warnings
    // do. Throws a TypeError for a non-string.
    logWarningOnce(message: string): void;
    // Logs `message` every time (jsg::Lock::logWarning()), inside a request
    // or not. Throws a TypeError for a non-string.
    logWarning(message: string): void;
  };

  globals: {
    getCrypto(): object;
    getCaches(): object;
    getScheduler(): object;
    getPerformance(): object;
    getCloudflare(): object;
    getNavigator(): object;
    // The values of the `Buffer` and `process` globals under
    // nodejs_compat_v2 (node-globals.ts): node:buffer's Buffer and the process
    // object, or undefined without a module registry. Each call resolves the
    // module.
    getBuffer(): unknown;
    getProcess(): unknown;
    // A new instance of the C++ GlobalNestedTypes (api/global-scope.h), whose
    // prototype has each class of the global scope that is still C++, by
    // name, whatever the flags. main-post.ts installs them, and
    // runtime-primordials.ts captures some. Throws in the main phase, as
    // getCompatFlags() does.
    getGlobalNestedTypes(): GlobalNestedTypes;
  };
}

// The classes of an instance of the C++ GlobalNestedTypes. Only those a
// script uses directly are typed.
interface GlobalNestedTypes {
  readonly [name: string]: unknown;
  readonly AbortController: typeof AbortController;
  readonly AbortSignal: typeof AbortSignal;
  readonly Blob: typeof Blob;
  readonly Crypto: typeof Crypto;
  readonly EventTarget: typeof EventTarget;
  readonly Response: typeof Response;
  readonly TextDecoder: typeof TextDecoder;
  readonly WorkerGlobalScope: { readonly prototype: object };
}

/**
 * Returns the object of the native ops named `name`: the native functions
 * that the bootstrap's scripts need from C++ for one area, as Node.js's
 * internalBinding() returns a binding (see NativeOps in
 * src/workerd/api/per-isolate-native-ops.h). nativeOps() creates the object,
 * which is frozen and has no prototype, the first time a script in the context
 * asks for it, and returns the same object every time after. An unknown name
 * throws a TypeError.
 *
 * Never let user code reach nativeOps, an ops object or an op. But never
 * assume that it can't, either: a sandbox escape or another vulnerability
 * could hand it one, so the native side of every op checks its arguments
 * itself and is safe to call with any of them. See NativeOps for the rules.
 */
declare function nativeOps<Name extends keyof NativeOpsByName>(
  name: Name
): NativeOpsByName[Name];

// The C++ Immediate (api/global-scope.h) that setImmediate() returns, from
// nativeOps('timers').setImmediate(). Its constructor throws.
declare interface NativeImmediate {
  ref(): void;
  unref(): void;
  hasRef(): boolean;
  [Symbol.dispose](): void;
}

// The native half of the TypeScript Navigator (api/global-scope.h:
// NavigatorNative). Obtained only from
// nativeOps('navigator').createNavigatorNative(); it has no JS-reachable
// constructor.
declare interface NavigatorNative {
  // Navigator's sendBeacon() for a URL already converted to a string: JSG
  // converts `body` as it does a request body. False outside of a request.
  sendBeacon(url: string, body: unknown): boolean;
  // A new StorageManager.
  createStorage(): object;
}

// The I/O of a bootstrap API, bound to the request that created it
// (api/request-io.h: RequestIo). Every method but isCurrent() throws, as the
// runtime does for I/O objects used across requests, outside that request.
declare interface RequestIo {
  isCurrent(): boolean;
  requireCurrent(): void;
  fetch(fetcher: unknown, url: string, init?: RequestInit): Promise<Response>;
  wait(milliseconds: number, signal: AbortSignal): Promise<void>;
  logUncaughtException(error: unknown): void;
}

// A service binding, as the Workers types' Fetcher declares it in full,
// which EventSourceInit's `fetcher` names (eventsource.public.d.ts). The
// bootstrap only checks one with nativeOps('io').isFetcher() and passes it to
// RequestIo.fetch(). The Workers types publish their own declaration, not
// this one.
declare interface Fetcher {
  fetch(input: RequestInfo | URL, init?: RequestInit): Promise<Response>;
}

// nativeOps('events').getNativeConstructors(): the C++ classes.
declare interface NativeEventConstructors {
  readonly EventTarget: Function;
  readonly AbortSignal: Function;
  readonly WebSocket: Function;
  readonly Performance: Function;
  readonly Event: Function;
  readonly ExtendableEvent: Function;
}

// An abort algorithm registration. Obtained only from
// nativeOps('abort').addAbortAlgorithm(); it has no JS-reachable constructor.
declare interface AbortAlgorithmHandle {
  // Unregisters the algorithm. Idempotent.
  remove(): void;
}

// A URLPatternInit as nativeOps('urlpattern') takes it: protocol, username,
// password, hostname, port, pathname, search, hash and baseURL.
declare type UrlPatternInitList = (string | undefined)[];

// The legacy URL, backing a TypeScript URL and its searchParams on the legacy
// path, or a URLSearchParams of its own. Obtained only from nativeOps('url');
// it has no JS-reachable constructor. See LegacyUrlHandle in
// src/workerd/api/url.h.
//
// Only setHref() reports a rejected value; the other setters leave the URL
// unchanged on one. String arguments are converted to USVStrings natively.
declare interface LegacyUrlHandle {
  // Throws a TypeError for a URL that kj::Url cannot stringify.
  getHref(): string;
  setHref(value: string): boolean;
  getOrigin(): string;
  getProtocol(): string;
  setProtocol(value: string): void;
  getUsername(): string;
  setUsername(value: string): void;
  getPassword(): string;
  setPassword(value: string): void;
  getHost(): string;
  setHost(value: string): void;
  getHostname(): string;
  setHostname(value: string): void;
  getPort(): string;
  setPort(value: string): void;
  getPathname(): string;
  setPathname(value: string): void;
  getSearch(): string;
  setSearch(value: string): void;
  getHash(): string;
  setHash(value: string): void;

  // The query, as a URLSearchParams list.
  size(): number;
  append(name: string, value: string): void;
  delete(name: string, value?: string): void;
  get(name: string): string | null;
  getAll(name: string): string[];
  has(name: string, value?: string): boolean;
  set(name: string, value: string): void;
  sort(): void;
  // Throw a RangeError for an index at or past size().
  nameAt(index: number): string;
  valueAt(index: number): string;
  // URLSearchParams.toString().
  serialize(): string;
  // Replaces the query with `query` parsed as form data, after one leading
  // '?'.
  assignQueryString(query: string): void;
  // Replaces the query; `pairs` alternates names and values.
  assignQueryPairs(pairs: string[]): void;
}

// Native incremental digest, backing the TypeScript DigestStream. Obtained only
// from nativeOps('digest').createDigestContext(); it has no JS-reachable
// constructor.
//
// Strings are passed through rather than encoded on this side because the
// default WTF-8 encoding is not expressible in JavaScript — TextEncoder always
// substitutes U+FFFD. The string encoding is fixed when the context is created;
// see DigestContextHandle in src/workerd/api/crypto/crypto.h.
declare interface DigestContext {
  // Returns the number of bytes consumed, which for a string is its UTF-8
  // length. Under toWellFormed this can be 0 for a non-empty chunk, when the
  // chunk ended with the lead half of a surrogate pair and the encoder is
  // waiting to see whether the next chunk completes it. Throws once digest()
  // has been called.
  update(chunk: ArrayBuffer | ArrayBufferView | string): number;
  // Consumes any bytes still owed at end of stream and returns how many there
  // were: 3 for a lead surrogate that was held back and never paired, else 0.
  // digest() does this too, so calling it is only needed to keep a byte count
  // accurate. Must precede digest().
  flush(): number;
  // Finalizes the digest. Throws if called more than once.
  digest(): ArrayBuffer;
}

// Native transactional write state, backing the TypeScript
// FileSystemWritableFileStream. Obtained only from
// nativeOps('filesystem').createFileSystemWriteContext(); it has no
// JS-reachable constructor.
//
// Writes land in a temporary file and the VFS lock is held from creation until
// commit() or discard(), so a context that is created must be finished. Every
// method resolves synchronously -- nothing here waits on I/O -- but they return
// promises because that is what the sink algorithms consume.
//
// Strings are passed through rather than encoded on this side: the file system
// writes them as WTF-8, which TextEncoder cannot produce. See
// FileSystemWriteContextHandle in src/workerd/api/filesystem.h.
declare interface FileSystemWriteContext {
  // Accepts a Blob, a BufferSource, a string, or a {type, data, position, size}
  // params object. Rejects with a TypeError once the context is finished, and
  // with a DOMException if the underlying write fails.
  write(
    data: Blob | ArrayBuffer | ArrayBufferView | string | object
  ): Promise<void>;
  // Moves the cursor, growing the file with zero bytes when past the end.
  seek(position: number): Promise<void>;
  // Resizes the file, clamping the cursor to the new size when it shrinks.
  truncate(size: number): Promise<void>;
  // Replaces the original file's contents with the temporary's and releases the
  // lock. The sink's close algorithm.
  commit(): Promise<void>;
  // Drops the written data, leaving the original intact, and releases the lock.
  // The sink's abort algorithm. Idempotent.
  discard(): void;
}
