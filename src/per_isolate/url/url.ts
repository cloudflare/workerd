'use strict';

// URL and URLSearchParams. The parser and every attribute's semantics are
// those of the backend the url_standard flag selects (url/backend.ts);
// everything else follows WHATWG URL and WebIDL for both backends, honoring
// the dated flags urlsearchparams_delete_has_value_arg,
// workers_api_getters_setters_on_prototype and set_tostring_tag, whose tags
// main-post.ts removes without it. src/tests/url/AGENTS.md describes the
// behavior, and its suite runs against both backends.
//
// Instances are marked uncloneable, so serializing one throws
// DataCloneError.

import type { RuntimePrimordials } from '../runtime-primordials';
import type {
  SearchParamsEntry,
  SearchParamsStore,
  UrlAttribute,
  UrlAttributes,
  UrlBackend,
} from './backend';
import type { InternalArrayHelpers } from './internal-array';
import type { IsObjectHelpers } from '../is-object';
import type { RuntimeClassHelpers } from '../runtime-class';
import type { SerializationHelpers } from '../serialization';
import type {
  IterableMessages,
  WebIdlIterableHelpers,
} from '../webidl-iterable';

const {
  Error,
  FunctionPrototypeCall,
  IteratorPrototype,
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectGetOwnPropertyDescriptor,
  ObjectSetPrototypeOf,
  ReflectOwnKeys,
  SafeMap,
  StringPrototypeToWellFormed,
  SymbolIterator,
  SymbolToStringTag,
  TypeError,
} = primordials;

const {
  BlobPrototypeSlice,
}: RuntimePrimordials = require('runtime-primordials');

const {
  HREF,
  PROTOCOL,
  USERNAME,
  PASSWORD,
  HOST,
  HOSTNAME,
  PORT,
  PATHNAME,
  SEARCH,
  HASH,
} = require('url/backend') as UrlAttributes;
const { kIllegalInvocation, markAsRuntimeClass, setNameAndLength } =
  require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;
const { internalArray } = require('url/internal-array') as InternalArrayHelpers;
const { isObject } = require('is-object') as IsObjectHelpers;
const { forEachOfIterable } =
  require('webidl-iterable') as WebIdlIterableHelpers;

const compatFlags = nativeOps('bootstrap').getCompatFlags();

// Only the selected backend is loaded.
const backend = require(
  compatFlags['url_standard'] === true ? 'url/ada-backend' : 'url/kj-backend'
) as UrlBackend<unknown>;

// Under nodejs_compat, the standard URL's parse errors carry the code Node.js
// gives them.
const kNodeErrorCodes =
  compatFlags['url_standard'] === true &&
  (compatFlags['nodejs_compat'] === true ||
    compatFlags['nodejs_compat_v2'] === true);

const kDeleteHasValueArg =
  compatFlags['urlsearchparams_delete_has_value_arg'] === true;
// The legacy backend's URL attributes are own properties of each instance
// unless workers_api_getters_setters_on_prototype; the standard one's never
// are.
const kInstanceProperties =
  compatFlags['url_standard'] !== true &&
  compatFlags['workers_api_getters_setters_on_prototype'] !== true;

const { getPrivateSymbol } = nativeOps('util');

// V8-private, so user code cannot read or forge them: the C++ bridge
// (api/url-bridge.h) recognizes an instance by its brand without running
// JavaScript.
const kUrlBrand = getPrivateSymbol('workerd:URL');
const kSearchParamsBrand = getPrivateSymbol('workerd:URLSearchParams');

const kInvalidUrl = 'Invalid URL string.';

const kInvalidHref =
  "Failed to set the 'href' property on 'URL': the provided value is not " +
  "of type 'valid URL string'.";

// The descriptor Node.js's error properties have: an own enumerable data
// property, defined without running a setter user code put on a prototype.
// Reused, its value set just before each use.
const kErrorProperty = {
  __proto__: null,
  value: undefined,
  writable: true,
  enumerable: true,
  configurable: true,
} as PropertyDescriptor;

function defineErrorProperty(error: Error, key: string, value: string): void {
  kErrorProperty.value = value;
  ObjectDefineProperty(error, key, kErrorProperty);
  kErrorProperty.value = undefined;
}

// What Node.js throws for an input that doesn't parse: code ERR_INVALID_URL,
// and which input (and base) failed.
function nodeInvalidUrlError(
  message: string,
  input: string,
  base: string | undefined
): TypeError {
  const error = new TypeError(message);
  defineErrorProperty(error, 'code', 'ERR_INVALID_URL');
  defineErrorProperty(error, 'input', input);
  if (base !== undefined) defineErrorProperty(error, 'base', base);
  return error;
}

// ---------------------------------------------------------------------------
// WebIDL conversions

// ToString, which throws for a Symbol, then lone surrogates to U+FFFD.
function toUSVString(value: unknown): string {
  return StringPrototypeToWellFormed(`${value as string}`);
}

function toOptionalUSVString(value: unknown): string | undefined {
  return value === undefined ? undefined : toUSVString(value);
}

function requireArguments(count: number, required: number, what: string): void {
  if (count < required) {
    throw new TypeError(
      `${what}: ${required} argument${required === 1 ? '' : 's'} required, ` +
        `but only ${count} present.`
    );
  }
}

const kConstructSearchParams = "Failed to construct 'URLSearchParams'";

const kSearchParamsMessages: IterableMessages = {
  iteratorNotObject: `${kConstructSearchParams}: the iterator is not an object.`,
  resultNotObject: `${kConstructSearchParams}: the iterator result is not an object.`,
};

type IteratorMethod = (this: object) => unknown;

function getIteratorMethod(value: object): IteratorMethod | undefined {
  const method = (value as { [SymbolIterator]?: unknown })[SymbolIterator];
  if (method === undefined || method === null) return undefined;
  if (typeof method !== 'function') {
    throw new TypeError(
      `${kConstructSearchParams}: the value's Symbol.iterator is not a function.`
    );
  }
  return method as IteratorMethod;
}

// sequence<sequence<USVString>>, then each inner sequence must be a pair.
function sequenceInit(
  init: object,
  method: IteratorMethod
): SearchParamsEntry[] {
  const sequences = internalArray<string[]>();
  forEachOfIterable(init, method, kSearchParamsMessages, (element) => {
    const notASequence = `${kConstructSearchParams}: the value cannot be converted to a sequence.`;
    if (!isObject(element)) throw new TypeError(notASequence);
    const inner = getIteratorMethod(element);
    if (inner === undefined) throw new TypeError(notASequence);
    const strings = internalArray<string>();
    forEachOfIterable(element, inner, kSearchParamsMessages, (item) => {
      strings[strings.length] = toUSVString(item);
    });
    sequences[sequences.length] = strings;
  });
  const entries = internalArray<SearchParamsEntry>();
  for (let i = 0; i < sequences.length; i++) {
    const pair = sequences[i] as string[];
    if (pair.length !== 2) {
      const error = new TypeError(
        `${kConstructSearchParams}: each sequence must be a name-value pair.`
      );
      if (kNodeErrorCodes) {
        defineErrorProperty(error, 'code', 'ERR_INVALID_TUPLE');
      }
      throw error;
    }
    entries[entries.length] = [pair[0] as string, pair[1] as string];
  }
  return entries;
}

// record<USVString, USVString>: the own enumerable properties, in
// [[OwnPropertyKeys]] order. Two keys that convert to the same USVString are
// one entry, at the first one's position, with the last one's value.
function recordInit(init: object): SearchParamsEntry[] {
  const entries = internalArray<SearchParamsEntry>();
  const positions = new SafeMap() as Map<string, number>;
  const keys = ReflectOwnKeys(init);
  for (let i = 0; i < keys.length; i++) {
    const key = keys[i] as PropertyKey;
    const descriptor = ObjectGetOwnPropertyDescriptor(init, key);
    if (descriptor === undefined || descriptor.enumerable !== true) continue;
    const name = toUSVString(key);
    const value = toUSVString((init as Record<PropertyKey, unknown>)[key]);
    const position = positions.get(name);
    if (position === undefined) {
      positions.set(name, entries.length);
      entries[entries.length] = [name, value];
    } else {
      (entries[position] as SearchParamsEntry)[1] = value;
    }
  }
  return entries;
}

// The constructor's (sequence<sequence<USVString>> or record<USVString,
// USVString> or USVString) init = "".
function storeFromInit(init: unknown): SearchParamsStore {
  if (init === undefined) return backend.newStore('');
  if (isObject(init)) {
    const method = getIteratorMethod(init);
    return backend.newStore(
      method === undefined ? recordInit(init) : sequenceInit(init, method)
    );
  }
  return backend.newStore(toUSVString(init));
}

// ---------------------------------------------------------------------------
// URL

// Passed as the first argument by URL.parse() and URL.prototype.searchParams,
// which pass the state the constructor adopts, rather than parses, as the
// second. User code cannot reach it.
const kAdopt: symbol = Symbol('adopt');

let urlState: (url: unknown) => unknown;

// The overload signatures are the declarations the Workers types publish
// (public-types.d.ts), as WHATWG URL declares them at every compatibility
// date; the implementations take any value, which they convert as WebIDL
// does.
class URL {
  #state: unknown;
  #searchParams: URLSearchParams | undefined;

  constructor(url: string | URL, base?: string | URL);
  /** @internal */
  constructor(adopt: symbol, state: unknown);
  constructor(url: unknown, base?: unknown) {
    let state;
    if (url === kAdopt) {
      state = base;
    } else {
      requireArguments(arguments.length, 1, "Failed to construct 'URL'");
      const urlString = toUSVString(url);
      const baseString = toOptionalUSVString(base);
      if (kNodeErrorCodes) {
        state = backend.tryParse(urlString, baseString);
        if (state === undefined) {
          throw nodeInvalidUrlError(kInvalidUrl, urlString, baseString);
        }
      } else {
        state = backend.parse(urlString, baseString);
      }
    }
    this.#state = state;
    this.#searchParams = undefined;
    (this as unknown as Record<symbol, unknown>)[kUrlBrand] = true;
    markUncloneable(this);
    if (kInstanceProperties) {
      ObjectDefineProperties(this, kInstanceDescriptors);
    }
  }

  static {
    urlState = (url: unknown): unknown => {
      if (!isObject(url) || !(#state in url)) {
        throw new TypeError(kIllegalInvocation);
      }
      return url.#state;
    };
  }

  get href(): string {
    return backend.get(urlState(this), HREF);
  }
  set href(value: string) {
    const state = urlState(this);
    const href = toUSVString(value);
    if (!backend.set(state, HREF, href)) {
      throw kNodeErrorCodes
        ? nodeInvalidUrlError(kInvalidHref, href, undefined)
        : new TypeError(kInvalidHref);
    }
  }

  get origin(): string {
    return backend.origin(urlState(this));
  }

  get protocol(): string {
    return getAttribute(this, PROTOCOL);
  }
  set protocol(value: string) {
    setAttribute(this, PROTOCOL, value);
  }

  get username(): string {
    return getAttribute(this, USERNAME);
  }
  set username(value: string) {
    setAttribute(this, USERNAME, value);
  }

  get password(): string {
    return getAttribute(this, PASSWORD);
  }
  set password(value: string) {
    setAttribute(this, PASSWORD, value);
  }

  get host(): string {
    return getAttribute(this, HOST);
  }
  set host(value: string) {
    setAttribute(this, HOST, value);
  }

  get hostname(): string {
    return getAttribute(this, HOSTNAME);
  }
  set hostname(value: string) {
    setAttribute(this, HOSTNAME, value);
  }

  get port(): string {
    return getAttribute(this, PORT);
  }
  set port(value: string) {
    setAttribute(this, PORT, value);
  }

  get pathname(): string {
    return getAttribute(this, PATHNAME);
  }
  set pathname(value: string) {
    setAttribute(this, PATHNAME, value);
  }

  get search(): string {
    return getAttribute(this, SEARCH);
  }
  set search(value: string) {
    setAttribute(this, SEARCH, value);
  }

  get searchParams(): URLSearchParams {
    const state = urlState(this);
    let searchParams = this.#searchParams;
    if (searchParams === undefined) {
      searchParams = new URLSearchParams(kAdopt, backend.storeForUrl(state));
      this.#searchParams = searchParams;
    }
    return searchParams;
  }

  get hash(): string {
    return getAttribute(this, HASH);
  }
  set hash(value: string) {
    setAttribute(this, HASH, value);
  }

  toJSON(): string {
    return backend.get(urlState(this), HREF);
  }

  toString(): string {
    return backend.get(urlState(this), HREF);
  }

  static canParse(url: string | URL, base?: string | URL): boolean;
  static canParse(url: unknown, base?: unknown): boolean {
    requireArguments(
      arguments.length,
      1,
      "Failed to execute 'canParse' on 'URL'"
    );
    const urlString = toUSVString(url);
    return backend.canParse(urlString, toOptionalUSVString(base));
  }

  static parse(url: string | URL, base?: string | URL): URL | null;
  static parse(url: unknown, base?: unknown): URL | null {
    requireArguments(arguments.length, 1, "Failed to execute 'parse' on 'URL'");
    const urlString = toUSVString(url);
    const state = backend.tryParse(urlString, toOptionalUSVString(base));
    if (state === undefined) return null;
    return new URL(kAdopt, state);
  }

  static createObjectURL(object: File | Blob): string;
  static createObjectURL(object: unknown): string {
    const what = "Failed to execute 'createObjectURL' on 'URL'";
    requireArguments(arguments.length, 1, what);
    try {
      BlobPrototypeSlice(object as Blob, 0, 0);
    } catch {
      throw new TypeError(`${what}: parameter 1 is not of type 'Blob'.`);
    }
    throw new Error('URL.createObjectURL() is not implemented');
  }

  static revokeObjectURL(object_url: string): void;
  static revokeObjectURL(url: unknown): void {
    requireArguments(
      arguments.length,
      1,
      "Failed to execute 'revokeObjectURL' on 'URL'"
    );
    toUSVString(url);
    throw new Error('URL.revokeObjectURL() is not implemented');
  }
}

function getAttribute(url: URL, attribute: UrlAttribute): string {
  return backend.get(urlState(url), attribute);
}

function setAttribute(url: URL, attribute: UrlAttribute, value: unknown): void {
  const state = urlState(url);
  backend.set(state, attribute, toUSVString(value));
}

// ---------------------------------------------------------------------------
// URLSearchParams

let searchParamsStore: (params: unknown) => SearchParamsStore;

const kAppend = "Failed to execute 'append' on 'URLSearchParams'";
const kDelete = "Failed to execute 'delete' on 'URLSearchParams'";
const kGet = "Failed to execute 'get' on 'URLSearchParams'";
const kGetAll = "Failed to execute 'getAll' on 'URLSearchParams'";
const kHas = "Failed to execute 'has' on 'URLSearchParams'";
const kSet = "Failed to execute 'set' on 'URLSearchParams'";
const kForEach = "Failed to execute 'forEach' on 'URLSearchParams'";

// The default iterator, which the prototype's setup below installs. The
// Workers types fold it into the class's declaration.
interface URLSearchParams {
  [Symbol.iterator](): IterableIterator<[key: string, value: string]>;
}

// Declared as URL is, above.
class URLSearchParams {
  #store: SearchParamsStore;

  constructor(
    init?: Iterable<Iterable<string>> | Record<string, string> | string
  );
  /** @internal */
  constructor(adopt: symbol, store: SearchParamsStore);
  constructor(init?: unknown, store?: unknown) {
    this.#store =
      init === kAdopt ? (store as SearchParamsStore) : storeFromInit(init);
    (this as unknown as Record<symbol, unknown>)[kSearchParamsBrand] = true;
    markUncloneable(this);
  }

  static {
    searchParamsStore = (params: unknown): SearchParamsStore => {
      if (!isObject(params) || !(#store in params)) {
        throw new TypeError(kIllegalInvocation);
      }
      return params.#store;
    };
  }

  get size(): number {
    return searchParamsStore(this).size();
  }

  append(name: string, value: string): void;
  append(name: unknown, value: unknown): void {
    const store = searchParamsStore(this);
    requireArguments(arguments.length, 2, kAppend);
    const nameString = toUSVString(name);
    store.append(nameString, toUSVString(value));
  }

  // delete() and has() declare `value` at every compatibility date, though
  // without urlsearchparams_delete_has_value_arg (the default from
  // 2023-07-01) they ignore it.
  delete(name: string, value?: string): void;
  delete(name: unknown, value?: unknown): void {
    const store = searchParamsStore(this);
    requireArguments(arguments.length, 1, kDelete);
    const nameString = toUSVString(name);
    store.delete(
      nameString,
      kDeleteHasValueArg ? toOptionalUSVString(value) : undefined
    );
  }

  get(name: string): string | null;
  get(name: unknown): string | null {
    const store = searchParamsStore(this);
    requireArguments(arguments.length, 1, kGet);
    return store.get(toUSVString(name));
  }

  getAll(name: string): string[];
  getAll(name: unknown): string[] {
    const store = searchParamsStore(this);
    requireArguments(arguments.length, 1, kGetAll);
    return store.getAll(toUSVString(name));
  }

  has(name: string, value?: string): boolean;
  has(name: unknown, value?: unknown): boolean {
    const store = searchParamsStore(this);
    requireArguments(arguments.length, 1, kHas);
    const nameString = toUSVString(name);
    return store.has(
      nameString,
      kDeleteHasValueArg ? toOptionalUSVString(value) : undefined
    );
  }

  set(name: string, value: string): void;
  set(name: unknown, value: unknown): void {
    const store = searchParamsStore(this);
    requireArguments(arguments.length, 2, kSet);
    const nameString = toUSVString(name);
    store.set(nameString, toUSVString(value));
  }

  sort(): void {
    searchParamsStore(this).sort();
  }

  // The iterators inherit their own [Symbol.iterator] from
  // %IteratorPrototype%, which their class's declaration leaves out.
  entries(): IterableIterator<[key: string, value: string]>;
  entries(): object {
    return new URLSearchParamsIterator(searchParamsStore(this), kEntries);
  }

  keys(): IterableIterator<string>;
  keys(): object {
    return new URLSearchParamsIterator(searchParamsStore(this), kKeys);
  }

  values(): IterableIterator<string>;
  values(): object {
    return new URLSearchParamsIterator(searchParamsStore(this), kValues);
  }

  forEach<This = unknown>(
    callback: (
      this: This,
      value: string,
      key: string,
      parent: URLSearchParams
    ) => void,
    thisArg?: This
  ): void;
  forEach(callback: unknown, thisArg?: unknown): void {
    const store = searchParamsStore(this);
    requireArguments(arguments.length, 1, kForEach);
    if (typeof callback !== 'function') {
      throw new TypeError(
        `${kForEach}: parameter 1 is not of type 'Function'.`
      );
    }
    // Live: entries added by the callback are visited.
    for (let i = 0; i < store.size(); i++) {
      FunctionPrototypeCall(
        callback as (
          this: unknown,
          value: string,
          name: string,
          params: URLSearchParams
        ) => void,
        thisArg,
        store.valueAt(i),
        store.nameAt(i),
        this
      );
    }
  }

  toString(): string {
    return searchParamsStore(this).serialize();
  }
}

// ---------------------------------------------------------------------------
// The iterators: WebIDL default iterator objects, sharing one prototype
// that inherits %IteratorPrototype%. Each reads its list live, by index.

const kEntries = 0;
const kKeys = 1;
const kValues = 2;

class URLSearchParamsIterator {
  readonly #store: SearchParamsStore;
  readonly #kind: number;
  #index: number;

  constructor(store: SearchParamsStore, kind: number) {
    this.#store = store;
    this.#kind = kind;
    this.#index = 0;
    markUncloneable(this);
  }

  next(): IteratorResult<string | [string, string], undefined> {
    if (!isObject(this) || !(#store in this)) {
      throw new TypeError(kIllegalInvocation);
    }
    const store = this.#store;
    const index = this.#index;
    if (index >= store.size()) return { value: undefined, done: true };
    this.#index = index + 1;
    switch (this.#kind) {
      case kKeys:
        return { value: store.nameAt(index), done: false };
      case kValues:
        return { value: store.valueAt(index), done: false };
      default:
        return {
          value: [store.nameAt(index), store.valueAt(index)],
          done: false,
        };
    }
  }
}

// ---------------------------------------------------------------------------
// The rest gives the classes their WebIDL shape, and JSG's marks.

// WebIDL operations and attributes are enumerable; class members are not.
function makeEnumerable(object: object, names: readonly PropertyKey[]): void {
  for (let i = 0; i < names.length; i++) {
    ObjectDefineProperty(
      object,
      names[i] as PropertyKey,
      {
        __proto__: null,
        enumerable: true,
      } as PropertyDescriptor
    );
  }
}

const kUrlAttributes = [
  'href',
  'origin',
  'protocol',
  'username',
  'password',
  'host',
  'hostname',
  'port',
  'pathname',
  'search',
  'searchParams',
  'hash',
] as const;

makeEnumerable(URL.prototype, [...kUrlAttributes, 'toJSON', 'toString']);
makeEnumerable(URL, [
  'canParse',
  'parse',
  'createObjectURL',
  'revokeObjectURL',
]);
setNameAndLength(URL, 'URL', 1);
setNameAndLength(URL.canParse, 'canParse', 1);
setNameAndLength(URL.parse, 'parse', 1);
markAsRuntimeClass(URL.prototype, 'URL');

// The legacy instance layout: the prototype's accessors, again as own
// properties of each instance, in the reverse of the WebIDL order. That is
// the order in which the original C++ implementation defined them, as native
// data properties, which JavaScript cannot make.
const kInstanceDescriptors = {
  __proto__: null,
} as unknown as PropertyDescriptorMap;
for (let i = kUrlAttributes.length - 1; i >= 0; i--) {
  const name = kUrlAttributes[i] as string;
  const descriptor = ObjectGetOwnPropertyDescriptor(
    URL.prototype,
    name
  ) as PropertyDescriptor;
  kInstanceDescriptors[name] = {
    __proto__: null,
    get: descriptor.get,
    set: descriptor.set,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor;
}

makeEnumerable(URLSearchParams.prototype, [
  'size',
  'append',
  'delete',
  'get',
  'getAll',
  'has',
  'set',
  'sort',
  'entries',
  'keys',
  'values',
  'forEach',
  'toString',
]);
setNameAndLength(URLSearchParams, 'URLSearchParams', 0);
setNameAndLength(URLSearchParams.prototype.delete, 'delete', 1);
setNameAndLength(URLSearchParams.prototype.has, 'has', 1);
setNameAndLength(URLSearchParams.prototype.forEach, 'forEach', 1);
ObjectDefineProperty(URLSearchParams.prototype, SymbolIterator, {
  __proto__: null,
  value: URLSearchParams.prototype.entries,
  writable: true,
  enumerable: false,
  configurable: true,
} as PropertyDescriptor);
markAsRuntimeClass(URLSearchParams.prototype, 'URLSearchParams');

const kIteratorProto = URLSearchParamsIterator.prototype;
ObjectSetPrototypeOf(kIteratorProto, IteratorPrototype);
delete (kIteratorProto as { constructor?: unknown }).constructor;
makeEnumerable(kIteratorProto, ['next']);
ObjectDefineProperty(kIteratorProto, SymbolToStringTag, {
  __proto__: null,
  value: 'URLSearchParams Iterator',
  writable: false,
  enumerable: false,
  configurable: true,
} as PropertyDescriptor);

// For the C++ bridge, through url/cpp_exports: each reads the
// implementation's own state, whatever the instance's methods have become.
// The bridge passes only branded instances.
const cppExports = {
  urlHref(url: URL): string {
    return backend.get(urlState(url), HREF);
  },
  searchParamsSerialize(params: URLSearchParams): string {
    return searchParamsStore(params).serialize();
  },
};

export type { URL, URLSearchParams };

export type UrlExports = {
  URL: typeof URL;
  URLSearchParams: typeof URLSearchParams;
  URLSearchParamsIteratorPrototype: object;
  cppExports: typeof cppExports;
};

module.exports = {
  URL,
  URLSearchParams,
  // For main-post.ts, which removes its tag without set_tostring_tag.
  URLSearchParamsIteratorPrototype: kIteratorProto,
  cppExports,
};
