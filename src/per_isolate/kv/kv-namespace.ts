'use strict';

// KvNamespace, the class of a KV namespace binding under the TS_KV_NAMESPACE
// autogate, in place of the C++ class (api/kv.h).
//
// C++ makes each binding (api::newKvNamespaceBinding()): an object with this
// class's prototype, made without calling the constructor, to which it gives
// its native handle, a KvHandle (src/workerd/api/kv-handle), through
// attachHandle().
// Each method checks its receiver and passes its arguments on to the handle,
// which converts them as C++ JSG converts the C++ method's and does the rest.
// A bulk get() resolves to a Map, which makeMap() makes of the entries the
// handle reads. deleteBulk(), which only the experimental flag exposes, passes
// its arguments on to the handle as they are, and returns the JsRpcPromise of
// the RPC call the handle makes.
//
// DIFFERENCES FROM THE C++ IMPLEMENTATION
//
// - Each call has a frame of this class in its stack.
// - A get() of one key, a put() and a delete() settle a microtask earlier
//   (kv-handle/kv-parity-test.c++ pins where each operation settles).

import type { IsObjectHelpers } from '../is-object';
import type { RuntimeClassHelpers } from '../runtime-class';

const {
  MapPrototypeSet,
  Map: MapCtor,
  ObjectDefineProperties,
  ReflectApply,
  ReflectDeleteProperty,
  TypeError: TypeErrorCtor,
} = primordials;

const {
  kIllegalInvocation,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
}: RuntimeClassHelpers = require('runtime-class');
const { isObject }: IsObjectHelpers = require('is-object');

// The key of a binding's native handle: a V8-private property with no name,
// which only this module holds, so that only attachHandle() sets it and a
// binding's handle is the brand its methods check.
const kHandle = nativeOps('util').newPrivateSymbol();

const compatFlags = nativeOps('bootstrap').getCompatFlags();

const kWorkerdExperimental = compatFlags['experimental'] === true;

const kSpecCompliantPropertyAttributes =
  compatFlags['spec_compliant_property_attributes'] === true;

type MakeMap = (entries: [string, unknown][]) => Map<string, unknown>;

// A required argument the caller omits is omitted in the call to the handle
// too, which JSG then rejects as missing, as C++ JSG does; an omitted optional
// one is passed as undefined, which JSG takes as absent. An omitted argument
// is never read from `args`, whose missing indices Array.prototype would
// answer.
interface KvHandle {
  get(key?: unknown, options?: unknown, makeMap?: MakeMap): Promise<unknown>;
  getWithMetadata(
    key?: unknown,
    options?: unknown,
    makeMap?: MakeMap
  ): Promise<unknown>;
  list(options: unknown): Promise<unknown>;
  put(key?: unknown, value?: unknown, options?: unknown): Promise<void>;
  delete(key?: unknown): Promise<void>;
  deleteBulk: (...args: unknown[]) => unknown;
}

// The argument at `index` of `args`, or undefined if the caller passed fewer.
function argAt(args: unknown[], index: number): unknown {
  return index < args.length ? args[index] : undefined;
}

// The Map a bulk get() resolves to, of `entries`, as C++ makes it: with no
// call to the Map constructor or any method user code can replace.
function makeMap(entries: [string, unknown][]): Map<string, unknown> {
  const map: Map<string, unknown> = new MapCtor();
  for (let i = 0; i < entries.length; i++) {
    const entry = entries[i];
    if (entry === undefined) {
      throw new TypeErrorCtor(
        'KvHandle made a hole in the entries of a bulk get'
      );
    }
    MapPrototypeSet(map, entry[0], entry[1]);
  }
  return map;
}

// An object as this module sees it: one whose kHandle slot holds a KvHandle
// or nothing. That holds for every object, since kHandle has no name and only
// attachHandle() writes it.
type HandleSlots = Record<symbol, KvHandle | undefined>;

// Whether `value` is an object, and so has a kHandle slot to read.
function hasHandleSlot(value: unknown): value is HandleSlots {
  return isObject(value);
}

function handleOf(receiver: unknown): KvHandle {
  // A plain property read, which is how a V8-private property is read.
  const handle = hasHandleSlot(receiver) ? receiver[kHandle] : undefined;
  if (handle === undefined) {
    throw new TypeErrorCtor(kIllegalInvocation);
  }
  return handle;
}

// Gives `binding`, which C++ made, its native handle. Setting a V8-private
// property runs no setter or Proxy trap, so no user code runs.
function attachHandle(binding: HandleSlots, handle: KvHandle): void {
  binding[kHandle] = handle;
}

// A function rather than a class, so that, as JSG's constructor, its
// `prototype` is writable and calling it without `new` throws its own error.
function KvNamespace(): never {
  throw new TypeErrorCtor('Illegal constructor');
}

// The handle's get() or getWithMetadata() of `args`. It throws what the handle
// throws, whatever capture_async_api_throws says, as the C++ methods throw: they
// return a kj::OneOf of promises, which JSG does not treat as a promise.
function callGet(
  handle: KvHandle,
  method: 'get' | 'getWithMetadata',
  args: unknown[]
): Promise<unknown> {
  return args.length === 0
    ? handle[method]()
    : handle[method](args[0], argAt(args, 1), makeMap);
}

// Methods of an object literal, which, as JSG's, are not constructors.
const kMethods = {
  get(this: unknown, ...args: unknown[]): Promise<unknown> {
    return callGet(handleOf(this), 'get', args);
  },
  list(this: unknown, options?: unknown): Promise<unknown> {
    return handleOf(this).list(options);
  },
  put(this: unknown, ...args: unknown[]): Promise<void> {
    const handle = handleOf(this);
    if (args.length === 0) return handle.put();
    if (args.length === 1) return handle.put(args[0]);
    return handle.put(args[0], args[1], argAt(args, 2));
  },
  getWithMetadata(this: unknown, ...args: unknown[]): Promise<unknown> {
    return callGet(handleOf(this), 'getWithMetadata', args);
  },
  delete(this: unknown, ...args: unknown[]): Promise<void> {
    const handle = handleOf(this);
    return args.length === 0 ? handle.delete() : handle.delete(args[0]);
  },
  deleteBulk(this: unknown, ...args: unknown[]): unknown {
    const handle = handleOf(this);
    // ReflectApply, since spreading `args` would run the array iterator,
    // which user code can replace.
    return ReflectApply(handle.deleteBulk, handle, args);
  },
};

// The lengths of JSG's methods under spec_compliant_property_attributes, and
// 0 without it: the arguments before the first optional one. deleteBulk(),
// which JSG passes its arguments as they are, has none; only the experimental
// flag exposes it. Read by index, since spreading or destructuring an array
// would run the array iterator, which user code can replace before a binding
// from ctx.props first loads this module.
const kLengths: readonly (readonly [keyof typeof kMethods, number])[] = [
  ['get', 1],
  ['list', 0],
  ['put', 2],
  ['getWithMetadata', 1],
  ['delete', 1],
  ['deleteBulk', 0],
];
// The methods the prototype has: deleteBulk(), the last, only under the
// experimental flag.
const kMethodCount = kWorkerdExperimental
  ? kLengths.length
  : kLengths.length - 1;

// The prototype as JSG's: the methods, enumerable, then `constructor`.
const prototype: unknown = KvNamespace.prototype;
if (!isObject(prototype)) {
  throw new TypeErrorCtor('KvNamespace has no prototype');
}
ReflectDeleteProperty(prototype, 'constructor');
for (let i = 0; i < kMethodCount; i++) {
  const entry = kLengths[i];
  if (entry === undefined) {
    throw new TypeErrorCtor('KvNamespace has a hole in its method table');
  }
  const name = entry[0];
  const length = entry[1];
  const method = kMethods[name];
  setNameAndLength(method, name, kSpecCompliantPropertyAttributes ? length : 0);
  ObjectDefineProperties(prototype, {
    __proto__: null,
    [name]: {
      __proto__: null,
      value: method,
      writable: true,
      enumerable: true,
      configurable: true,
    },
  });
}
ObjectDefineProperties(prototype, {
  __proto__: null,
  constructor: {
    __proto__: null,
    value: KvNamespace,
    writable: true,
    enumerable: false,
    configurable: true,
  },
});
markAsRuntimeClass(prototype, 'KvNamespace');
removeToStringTagUnlessFlagged(prototype);

// `prototype` too, since C++ makes each binding with this one, whichever
// KvNamespace.prototype user code may set, and attachHandle(), with which C++
// gives each binding its handle.
module.exports = { KvNamespace, prototype, attachHandle };
