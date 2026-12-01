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
 * Compatibility flags for the current worker configuration.
 * Scripts use these to conditionally install globals.
 */
declare const compatFlags: {
  readonly [key: string]: boolean;
};

/**
 * Autogate flags for the current process. Unlike compatFlags (per-worker),
 * autogates are process-wide and used for gradual rollout of risky changes.
 * Gate names use kebab-case (e.g., "v8-fast-api", "rust-backed-node-dns").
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

declare const utils: {
  isArrayBuffer(value: unknown): value is ArrayBuffer;
  isArrayBufferView(value: unknown): value is ArrayBufferView;
  isDataView(value: unknown): value is DataView;
  isPromise(value: unknown): value is Promise<unknown>;
  isSharedArrayBuffer(value: unknown): value is SharedArrayBuffer;
  isUint8Array(value: unknown): value is Uint8Array;
  isAnyArrayBuffer(value: unknown): value is ArrayBuffer | SharedArrayBuffer;
  markPromiseHandled(promise: Promise<unknown>): void;
  getApiSymbol(name: string): symbol;
  // The key of the V8-private property `name`, which C++ reaches by that
  // name (jsg::JsObject::getPrivate() and setPrivate()). V8-private
  // properties are neither reflected by JavaScript nor inherited.
  getPrivateSymbol(name: string): symbol;
  // The C++ compression codec factory (api/compression.h:
  // newCompressionCodecCallback), consumed by webstreams/compression.
  newCompressionCodec(mode: string, format: string): unknown;
  createDigestContext(algorithm: string, toWellFormed: boolean): DigestContext;
  // The C++ write-context factory (api/filesystem-bootstrap.h), consumed by
  // webfs/writable-file-stream. Throws the DOMException that createWritable
  // reports for an unopenable file.
  createFileSystemWriteContext(
    fileHandle: object,
    keepExistingData: boolean
  ): FileSystemWriteContext;
  // The DOM's "add an abort algorithm" (api/abort-bootstrap.h): `algorithm`
  // runs when `signal` aborts, before the 'abort' event, and never for a
  // synthetic 'abort' event. Consumed by the webstreams pipe.
  addAbortAlgorithm(
    signal: AbortSignal,
    algorithm: () => void
  ): AbortAlgorithmHandle;
  // The exact UTF-8 byte length of a string as TextEncoder encodes it (a lone
  // surrogate counts the 3 bytes of U+FFFD), without encoding it. Throws a
  // TypeError for a non-string.
  utf8Length(str: string): number;
  // The three Performance members below exist only under the
  // ts-performance-now autogate; only performance/now uses them.
  //
  // performance.now() on `this`: the Spectre-safe clock plus the native
  // perf-event accounting. It and requirePerformance() take the Performance as
  // a signature-checked `this`; call them through uncurryThis. See "THE C++
  // CONTRACT" in performance/AGENTS.md.
  performanceNow(this: unknown): number;
  // The receiver check alone: does nothing for a Performance `this`.
  requirePerformance(this: unknown): void;
  // Performance.prototype, without creating the lazy `performance` singleton,
  // whatever the compat flags.
  getPerformancePrototype(): object;
  // The EventTarget seam (api/event-target-bootstrap.h). Bootstrap code reaches
  // these only through events/event-target-internals, which documents them.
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
  // Structured-clones a MessagePort message (api/per-isolate-bootstrap.c++:
  // CloneMessageData): serializes it, throwing on a SharedArrayBuffer, and
  // returns the deserialized copy.
  cloneMessageData(data: unknown): unknown;
  // Calls fn as a reaction to an already-resolved promise, through V8's
  // Promise::Then(), so scheduling runs no user code (no species lookup). A
  // throw rejects the reaction's promise, reported as unhandled.
  queueReaction(fn: () => void): void;
  // Defines key on target as a writable, configurable data property,
  // enumerable if enumerable is true, whose value is the key export of the
  // bootstrap module specifier, required when the property is first read (V8's
  // lazy data property). A read that throws leaves it lazy.
  defineLazyDataProperty(
    target: object,
    key: string | symbol,
    specifier: string,
    enumerable: boolean
  ): void;
  // The request-bound I/O handle (api/request-io.h), bound to the current
  // request, or undefined outside of one.
  createRequestIo(): RequestIo | undefined;
  // The helpers of api/bootstrap-utils.h.
  isFetcher(value: unknown): boolean;
  // Parses an absolute URL with no base (ada, whatever the global URL is).
  parseUrl(
    input: string
  ): { readonly href: string; readonly origin: string } | undefined;
  // The ada members of api/url-bootstrap.h. `out` is a Uint32Array of 9:
  // jsg::Url::Components' offsets into the href, then the scheme type.
  // `attribute` is a UrlBootstrap::Attribute, 0 (href) to 9 (hash).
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
  // The legacy (kj::Url) members of api/url-bootstrap.h. createLegacyUrl()
  // throws the legacy parser's TypeErrors; tryCreateLegacyUrl() returns
  // undefined instead.
  createLegacyUrl(input: string, base: string | undefined): LegacyUrlHandle;
  tryCreateLegacyUrl(
    input: string,
    base: string | undefined
  ): LegacyUrlHandle | undefined;
  // A handle with only an empty query: a URLSearchParams' own.
  createLegacySearchParams(): LegacyUrlHandle;
  // The members of api/urlpattern-bootstrap.h. An init is the nine members
  // protocol to hash, then baseURL, each undefined if absent. A compiled
  // pattern is hasRegExpGroups, then for each component protocol to hash
  // its pattern string, RegExp (undefined unless its type is 0, a regexp),
  // group names, UrlPatternBootstrap::ComponentType and exact value.
  // urlPatternCompile() throws "Failed to construct URLPattern";
  // urlPatternProcessInit() returns the eight components, or undefined if
  // the init does not process. The legacy members throw the legacy
  // parser's TypeErrors instead.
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
  // `[type, subtype, name0, value0, ...]`, lowercased but for the values, or
  // undefined if not a MIME type (api/mimetype-js.h). Use mime/mime-type.
  mimeTypeParse(input: string): string[] | undefined;
  // A MIME type serialized; `params` lists names and values as mimeTypeParse()
  // does after the subtype.
  mimeTypeSerialize(type: string, subtype: string, params: string[]): string;
  // The value of the Content-Type parameter `name`, or undefined if there is
  // none, read as C++ HTMLRewriter reads the charset (api/util.h:
  // readContentTypeParameter()), which is laxer than mime/mime-type.
  contentTypeParameter(input: string, name: string): string | undefined;
  // The ends of a native identity pipe, as C++ HTMLRewriter::transform()
  // makes its transformed body (api/bootstrap-utils.h). A write completes
  // once the readable side has read it, and fails once that side is
  // canceled, with the reason converted as a native stream converts it.
  // Throws outside a request.
  newIdentityPipe(): [ReadableStream<Uint8Array>, WritableStream<Uint8Array>];
  // Pumps `stream` to `sink` as native code pumps a body to a native sink
  // (api/bootstrap-utils.h), resolving at the end of the pump. A write or
  // end that fails cancels the stream with its error, converted through a
  // KJ exception; abort() gets the reason the pump fails with. Throws
  // outside a request, and for a locked stream.
  pumpTo(stream: ReadableStream, sink: PumpSink): Promise<void>;
  // Undefined for anything but a ReadableStream of either implementation.
  readableStreamState(
    value: unknown
  ): 'locked' | 'disturbed' | 'readable' | undefined;
  encodeUtf8(str: string): Uint8Array;
  // The native HTMLRewriter (Worker::Api::newHtmlRewriterUtils()) under the
  // ts-html-rewriter autogate, and undefined without it.
  htmlRewriter: HtmlRewriterUtils | undefined;
  // The structured clone of `value` (jsg::structuredClone), transferring the
  // objects in `transfer`, a dense array the caller built. The native
  // serializer's rules apply: an ArrayBuffer or a view's buffer is transferred,
  // any other object throws a TypeError, and an uncloneable value a
  // DataCloneError. Consumed by structured-clone.
  structuredClone(value: unknown, transfer: object[] | undefined): unknown;
};

// What utils.pumpTo() writes to.
declare interface PumpSink {
  write(chunk: ArrayBuffer): Promise<void> | undefined;
  end(): Promise<void> | undefined;
  abort(reason: unknown): void;
}

// The native half of the TypeScript HTMLRewriter: lol-html, through the Rust
// crate in src/workerd/api/html-rewriter/, whose lib.rs describes the
// split. The methods are the static methods of a class that can't be
// constructed, and none of the objects they return has a JS-reachable
// constructor.
declare interface HtmlRewriterUtils {
  // Throws `TypeError: Parser error: ...` for an invalid selector.
  parseSelector(selector: string): HtmlSelector;
  // Throws `TypeError: Parser error: ...` for an unsupported encoding.
  // `dispatcher(kind, id, token)` runs every handler: `kind` is a
  // HandlerKind (rewriter.rs), `id` numbers the handlers, the content
  // stream, or the end tag handler, and `token` is valid until the
  // dispatcher returns or the promise it returns settles.
  newRewriter(
    elementHandlers: NativeElementHandlers[],
    documentHandlers: NativeDocumentHandlers[],
    encoding: string,
    dispatcher: (
      kind: number,
      id: number,
      token: unknown
    ) => Promise<unknown> | undefined
  ): HtmlRewriterHandle;
}
declare interface HtmlSelector {}
declare interface NativeElementHandlers {
  selector: HtmlSelector;
  element: boolean;
  comments: boolean;
  text: boolean;
}
declare interface NativeDocumentHandlers {
  doctype: boolean;
  comments: boolean;
  text: boolean;
  end: boolean;
}
declare interface HtmlRewriterHandle {
  // Each needs a request, and resolves to the output after the last
  // handler. A handler's exception, or its promise's rejection, rejects it
  // with that value, and fails the rewriter.
  writeAsync(chunk: Uint8Array): Promise<Uint8Array>;
  endAsync(): Promise<Uint8Array>;
  // The output since the previous call, or since this was last called,
  // which the call then doesn't return. During a handler, the output
  // before it.
  takeOutput(): Uint8Array;
  // Fails the rewriter. A call that is waiting for a handler rejects when
  // that handler is done, and lol-html runs no further.
  abort(): void;
}
// The insertions common to the tokens that take streamed content.
declare interface HtmlContentHandle {
  before(content: string, html: boolean): void;
  after(content: string, html: boolean): void;
  prepend(content: string, html: boolean): void;
  append(content: string, html: boolean): void;
  replace(content: string, html: boolean): void;
  setInnerContent(content: string, html: boolean): void;
  beforeStream(id: number, html: boolean): void;
  afterStream(id: number, html: boolean): void;
  prependStream(id: number, html: boolean): void;
  appendStream(id: number, html: boolean): void;
  replaceStream(id: number, html: boolean): void;
  setInnerContentStream(id: number, html: boolean): void;
}
declare interface HtmlElementHandle extends HtmlContentHandle {
  tagName(): string;
  setTagName(name: string): void;
  namespaceUri(): string;
  removed(): boolean;
  getAttribute(name: string): string | undefined;
  hasAttribute(name: string): boolean;
  setAttribute(name: string, value: string): void;
  removeAttribute(name: string): void;
  attributeCount(): number;
  attribute(index: number): [string, string] | undefined;
  remove(): void;
  removeAndKeepContent(): void;
  // Replaces any end tag handler registered before.
  onEndTag(id: number): void;
}
declare interface HtmlEndTagHandle extends HtmlContentHandle {
  name(): string;
  setName(name: string): void;
  remove(): void;
}
declare interface HtmlTextHandle extends HtmlContentHandle {
  text(): string;
  lastInTextNode(): boolean;
  removed(): boolean;
  remove(): void;
}
declare interface HtmlCommentHandle {
  text(): string;
  setText(text: string): void;
  removed(): boolean;
  before(content: string, html: boolean): void;
  after(content: string, html: boolean): void;
  replace(content: string, html: boolean): void;
  remove(): void;
}
declare interface HtmlDoctypeHandle {
  name(): string | undefined;
  publicId(): string | undefined;
  systemId(): string | undefined;
}
declare interface HtmlDocumentEndHandle {
  append(content: string, html: boolean): void;
}
// Where streamed content goes: UTF-8 chunks, which lol-html checks.
declare interface HtmlSinkHandle {
  write(chunk: Uint8Array): void;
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
// bootstrap only checks one with utils.isFetcher() and passes it to
// RequestIo.fetch(). The Workers types publish their own declaration, not
// this one.
declare interface Fetcher {
  fetch(input: RequestInfo | URL, init?: RequestInit): Promise<Response>;
}

// An abort algorithm registration. Obtained only from
// utils.addAbortAlgorithm(); it has no JS-reachable constructor.
declare interface AbortAlgorithmHandle {
  // Unregisters the algorithm. Idempotent.
  remove(): void;
}

// A URLPatternInit as utils' URLPattern members take it: protocol, username,
// password, hostname, port, pathname, search, hash and baseURL.
declare type UrlPatternInitList = (string | undefined)[];

// The legacy URL, backing a TypeScript URL and its searchParams on the legacy
// path, or a URLSearchParams of its own. Obtained only from utils; it has no
// JS-reachable constructor. See LegacyUrlHandle in src/workerd/api/url.h.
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
// from utils.createDigestContext(); it has no JS-reachable constructor.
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
// utils.createFileSystemWriteContext(); it has no JS-reachable constructor.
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
