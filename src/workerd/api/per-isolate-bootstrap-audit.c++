// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "per-isolate-bootstrap-audit.h"

namespace workerd {
namespace {

// Evaluates to a function that records the context, and returns a function that returns the
// changes since, as a string with one change per line; that one's arguments say whether to look
// at the built-ins and at the globals. It runs before the bootstrap's primordials exist, and the
// function it returns runs after code that may have patched the built-ins, so it captures the
// methods it needs up front.
constexpr kj::StringPtr AUDIT_SCRIPT = R"js((function () {
  'use strict';
  const uncurryThis = Function.prototype.call.bind.bind(Function.prototype.call);
  const {
    ownKeys, getOwnPropertyDescriptor, getPrototypeOf, isExtensible,
  } = Reflect;
  const is = Object.is;
  const ObjectPrototype = Object.prototype;
  const setHas = uncurryThis(Set.prototype.has);
  const setAdd = uncurryThis(Set.prototype.add);
  const symbolToString = uncurryThis(Symbol.prototype.toString);
  const join = uncurryThis(Array.prototype.join);

  // The ECMAScript globals. Temporal is missing: V8 instantiates it on first read.
  const ROOTS = [
    'Object', 'Function', 'Array', 'String', 'Number', 'Boolean', 'Symbol', 'BigInt', 'Promise',
    'RegExp', 'Date', 'Error', 'AggregateError', 'EvalError', 'RangeError', 'ReferenceError',
    'SyntaxError', 'TypeError', 'URIError', 'SuppressedError', 'Map', 'Set', 'WeakMap',
    'WeakSet', 'WeakRef', 'FinalizationRegistry', 'ArrayBuffer', 'SharedArrayBuffer', 'DataView',
    'Atomics', 'JSON', 'Math', 'Reflect', 'Proxy', 'Intl', 'Iterator', 'DisposableStack',
    'AsyncDisposableStack', 'Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array',
    'Uint16Array', 'Int32Array', 'Uint32Array', 'Float16Array', 'Float32Array', 'Float64Array',
    'BigInt64Array', 'BigUint64Array', 'WebAssembly', 'eval', 'isFinite', 'isNaN', 'parseFloat',
    'parseInt', 'decodeURI', 'decodeURIComponent', 'encodeURI', 'encodeURIComponent', 'escape',
    'unescape',
  ];
  // Built-ins that no property leads to.
  const HIDDEN_ROOTS = [
    ['%GeneratorFunction.prototype%', getPrototypeOf(function* () {})],
    ['%AsyncFunction.prototype%', getPrototypeOf(async function () {})],
    ['%AsyncGeneratorFunction.prototype%', getPrototypeOf(async function* () {})],
    ['%ArrayIteratorPrototype%', getPrototypeOf([][Symbol.iterator]())],
    ['%StringIteratorPrototype%', getPrototypeOf(''[Symbol.iterator]())],
    ['%MapIteratorPrototype%', getPrototypeOf(new Map()[Symbol.iterator]())],
    ['%SetIteratorPrototype%', getPrototypeOf(new Set()[Symbol.iterator]())],
    ['%RegExpStringIteratorPrototype%', getPrototypeOf(/a/[Symbol.matchAll](''))],
  ];
  // The globals the bootstrap's scripts define. Some of these the global scope already has, on
  // an object further up its prototype chain.
  const INSTALLED_GLOBALS = { __proto__: null };
  for (const name of [
    'EventSource', 'MessageChannel', 'MessagePort', 'CloneableTestBox', 'TextEncoder', 'URL',
    'URLSearchParams', 'URLPattern', 'ReadableStream', 'ReadableStreamDefaultReader',
    'ReadableStreamBYOBReader', 'ReadableStreamDefaultController', 'ReadableByteStreamController',
    'ReadableStreamBYOBRequest', 'ReadableStreamDrainingReader', 'ByteLengthQueuingStrategy',
    'CountQueuingStrategy', 'WritableStream', 'WritableStreamDefaultWriter',
    'WritableStreamDefaultController', 'TransformStream', 'TransformStreamDefaultController',
    'IdentityTransformStream', 'FixedLengthStream', 'TextEncoderStream', 'TextDecoderStream',
    'CompressionStream', 'DecompressionStream', 'FileSystemWritableFileStream', 'structuredClone',
    'atob', 'btoa', 'self', 'global', 'origin', 'navigator', 'Navigator', 'Cloudflare',
    'scheduler', 'setTimeout', 'clearTimeout', 'setInterval', 'clearInterval', 'queueMicrotask',
    'setImmediate', 'clearImmediate', 'EventTarget', 'reportError', 'crypto', 'caches',
    'performance', 'Buffer', 'process', 'WorkerGlobalScope', 'Event', 'ExtendableEvent',
    'CustomEvent', 'PromiseRejectionEvent', 'FetchEvent', 'TailEvent', 'TraceEvent',
    'ScheduledEvent', 'MessageEvent', 'CloseEvent', 'ErrorEvent', 'Headers', 'Body', 'Request',
    'Response', 'WebSocket', 'WebSocketPair', 'WebSocketRequestResponsePair', 'AbortController',
    'AbortSignal', 'TextDecoder', 'Blob', 'File', 'FormData', 'Crypto', 'SubtleCrypto', 'CryptoKey',
    'CacheStorage', 'Cache', 'HTMLRewriter', 'FileSystemHandle', 'FileSystemFileHandle',
    'FileSystemDirectoryHandle', 'StorageManager', 'Performance', 'PerformanceEntry',
    'PerformanceMark', 'PerformanceMeasure', 'PerformanceResourceTiming', 'PerformanceObserver',
    'PerformanceObserverEntryList', 'fuzzilli',
  ]) {
    INSTALLED_GLOBALS[name] = true;
  }
  // Properties V8 instantiates on first read, and reading the descriptor is a read: only their
  // presence is compared.
  const LAZY_PROPERTIES = { __proto__: null, 'Date.prototype.toTemporalInstant': true };
  const LAZY = { __proto__: null };
  const MAX_REPORTED = 20;
  const NONE = { __proto__: null };

  function isObject(value) {
    return (typeof value === 'object' && value !== null) || typeof value === 'function';
  }

  function propertyPath(path, key) {
    return typeof key === 'symbol' ? `${path}[${symbolToString(key)}]` : `${path}.${key}`;
  }

  // Indexes `keys` by key.
  function indexKeys(keys) {
    const index = { __proto__: null };
    for (let i = 0; i < keys.length; i++) index[keys[i]] = i;
    return index;
  }

  const seen = new Set([globalThis]);
  const builtins = [];

  // Records `object`, unless it is not an object or is recorded already. Its path is that of
  // `parent`'s property `key`, if `key` is given, followed by `suffix`.
  function record(object, parent, key, suffix) {
    if (!isObject(object) || setHas(seen, object)) return;
    setAdd(seen, object);
    const path = (key === undefined ? parent : propertyPath(parent, key)) + suffix;
    const keys = ownKeys(object);
    const descriptors = [];
    for (let i = 0; i < keys.length; i++) {
      descriptors[i] = LAZY_PROPERTIES[propertyPath(path, keys[i])] === undefined
          ? getOwnPropertyDescriptor(object, keys[i]) : LAZY;
    }
    builtins[builtins.length] = {
      object, keys, descriptors, path,
      prototype: getPrototypeOf(object),
      extensible: isExtensible(object),
    };
  }

  for (let i = 0; i < ROOTS.length; i++) record(globalThis[ROOTS[i]], ROOTS[i], undefined, '');
  for (let i = 0; i < HIDDEN_ROOTS.length; i++) {
    record(HIDDEN_ROOTS[i][1], HIDDEN_ROOTS[i][0], undefined, '');
  }
  // `builtins` grows as the loops run. Properties are followed before prototypes, so that a
  // built-in which a property leads to is named after the property.
  for (let next = 0, nextPrototype = 0; next < builtins.length;) {
    for (; next < builtins.length; next++) {
      const { path, keys, descriptors } = builtins[next];
      for (let i = 0; i < keys.length; i++) {
        const descriptor = descriptors[i];
        if (descriptor === LAZY) continue;
        record(descriptor.value, path, keys[i], '');
        record(descriptor.get, path, keys[i], ' (getter)');
        record(descriptor.set, path, keys[i], ' (setter)');
      }
    }
    for (; nextPrototype < next; nextPrototype++) {
      const { path, prototype } = builtins[nextPrototype];
      record(prototype, path, undefined, '.__proto__');
    }
  }

  const globalChain = [];
  for (let object = globalThis, path = 'globalThis';
       object !== null && object !== ObjectPrototype;
       object = getPrototypeOf(object), path += '.__proto__') {
    globalChain[globalChain.length] = { object, path, keys: ownKeys(object) };
  }

  // Whether `object`, at `index` in the global's prototype chain in place of the object recorded
  // there, is the one change to the chain that a script may make. Under the TS_EVENT_TARGET
  // autogate, events/install.ts makes WorkerGlobalScope.prototype inherit from the prototype of
  // the EventTarget it defines on it, in place of the C++ EventTarget prototype that ends the
  // chain.
  function isReparentedEventTarget(index, object) {
    if (index === 0 || index !== globalChain.length - 1) return false;
    const descriptor = getOwnPropertyDescriptor(globalChain[index - 1].object, 'EventTarget');
    return descriptor !== undefined && typeof descriptor.value === 'function' &&
        object === descriptor.value.prototype && getPrototypeOf(object) === ObjectPrototype;
  }

  // A field that a descriptor lacks reads the same in both, even if Object.prototype was given
  // one.
  function sameDescriptor(a, b) {
    return is(a.value, b.value) && a.get === b.get && a.set === b.set &&
        a.writable === b.writable && a.enumerable === b.enumerable &&
        a.configurable === b.configurable;
  }

  function sameKeys(a, b) {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) {
      if (a[i] !== b[i]) return false;
    }
    return true;
  }

  return function findChanges(includeBuiltins, includeGlobals) {
    const changes = [];
    let count = 0;
    function report(change) {
      if (count++ < MAX_REPORTED) changes[changes.length] = change;
    }
    // Reports the keys that only one of `before` and `now` has, unless `ignored` lists them, and
    // calls compare(key, indexBefore) for the others.
    function compareKeys(path, before, now, ignored, compare) {
      if (sameKeys(before, now)) {
        for (let i = 0; i < now.length; i++) compare(now[i], i);
        return;
      }
      const indexBefore = indexKeys(before);
      const indexNow = indexKeys(now);
      for (let i = 0; i < now.length; i++) {
        const key = now[i];
        if (indexBefore[key] !== undefined) {
          compare(key, indexBefore[key]);
        } else if (ignored[key] === undefined) {
          report(`${propertyPath(path, key)}: added`);
        }
      }
      for (let i = 0; i < before.length; i++) {
        const key = before[i];
        if (indexNow[key] === undefined && ignored[key] === undefined) {
          report(`${propertyPath(path, key)}: removed`);
        }
      }
    }

    const builtinCount = includeBuiltins ? builtins.length : 0;
    for (let i = 0; i < builtinCount; i++) {
      const { object, path, keys, descriptors, prototype, extensible } = builtins[i];
      if (getPrototypeOf(object) !== prototype) report(`${path}: prototype replaced`);
      if (isExtensible(object) !== extensible) report(`${path}: made non-extensible`);
      compareKeys(path, keys, ownKeys(object), NONE, (key, index) => {
        if (descriptors[index] !== LAZY &&
            !sameDescriptor(descriptors[index], getOwnPropertyDescriptor(object, key))) {
          report(`${propertyPath(path, key)}: changed`);
        }
      });
    }

    const globalCount = includeGlobals ? globalChain.length : 0;
    for (let i = 0, object = globalThis; i < globalCount; i++, object = getPrototypeOf(object)) {
      const { path, keys } = globalChain[i];
      if (object !== globalChain[i].object) {
        if (!isReparentedEventTarget(i, object)) report(`${path}: prototype replaced`);
        break;
      }
      compareKeys(path, keys, ownKeys(object), INSTALLED_GLOBALS, () => {});
    }

    if (count > MAX_REPORTED) changes[changes.length] = `and ${count - MAX_REPORTED} more`;
    return join(changes, '\n');
  };
}))js"_kj;

// Records the context, and returns the function that finds the changes.
jsg::JsFunction recordContext(jsg::Lock& js) {
  auto context = js.v8Context();
  auto script = jsg::check(v8::Script::Compile(context, jsg::v8Str(js.v8Isolate, AUDIT_SCRIPT)));
  auto record = jsg::JsFunction(jsg::check(script->Run(context)).As<v8::Function>());
  return KJ_ASSERT_NONNULL(record.call(js, js.undefined()).tryCast<jsg::JsFunction>());
}

}  // namespace

PerIsolateBootstrapAudit::PerIsolateBootstrapAudit(jsg::Lock& js)
    : findChangesFn(recordContext(js).addRef(js)) {}

kj::Maybe<kj::String> PerIsolateBootstrapAudit::findChanges(jsg::Lock& js, Scope scope) {
  auto changes = findChangesFn.getHandle(js)
                     .call(js, js.undefined(), js.boolean(scope != Scope::GLOBALS),
                         js.boolean(scope != Scope::BUILTINS))
                     .toString(js);
  if (changes.size() == 0) return kj::none;
  return kj::mv(changes);
}

kj::Maybe<kj::String> PerIsolateBootstrapAudit::findChanges(jsg::Lock& js) {
  return findChanges(js, Scope::ALL);
}

kj::Maybe<kj::String> PerIsolateBootstrapAudit::findBuiltinChanges(jsg::Lock& js) {
  return findChanges(js, Scope::BUILTINS);
}

kj::Maybe<kj::String> PerIsolateBootstrapAudit::findGlobalChanges(jsg::Lock& js) {
  return findChanges(js, Scope::GLOBALS);
}

void PerIsolateBootstrapAudit::checkBuiltins(jsg::Lock& js) {
  KJ_IF_SOME(changes, findBuiltinChanges(js)) {
    KJ_FAIL_ASSERT("the per-isolate bootstrap changed JavaScript built-ins; see "
                   "per-isolate-bootstrap-audit.h",
        changes);
  }
}

void PerIsolateBootstrapAudit::checkGlobals(jsg::Lock& js) {
  KJ_IF_SOME(changes, findGlobalChanges(js)) {
    KJ_FAIL_ASSERT("the per-isolate bootstrap added or removed a global that "
                   "per-isolate-bootstrap-audit.c++ does not list; see "
                   "per-isolate-bootstrap-audit.h",
        changes);
  }
}

}  // namespace workerd
