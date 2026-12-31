// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// node:async_hooks' AsyncLocalStorage and AsyncResource under the TS_ASYNC_LOCAL_STORAGE
// autogate, in place of the C++ classes in api/node/async-hooks.h.
//
// Both implementations keep their stores in the same jsg::AsyncContextFrame, which promise
// reactions, timers, I/O continuations and tracing capture and restore, so a store propagates
// the same way under either. These classes only switch which frame is current, through
// node-internal:async_hooks' AsyncContextKey, CapturedAsyncContext and AsyncContextOps, and
// restore the prior frame in a `finally`.
//
// The classes look as JSG makes the C++ ones look: the receiver checks, the argument
// conversions, their order and their messages, the properties' order and attributes, and the
// function lengths, which follow spec_compliant_property_attributes.
// src/tests/async-local-storage runs one suite against both; its AGENTS.md lists what differs.

import { default as asyncHooks } from 'node-internal:async_hooks';
import { default as utilImpl } from 'node-internal:util';
import type {
  AsyncContextKey,
  CapturedAsyncContext,
} from 'node-internal:async_hooks';

const { createKey, restore, capture, captureWithRequest } =
  asyncHooks.AsyncContextOps;

const {
  kIllegalInvocation,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
} = utilImpl.runtimeClass;
const { markUncloneable } = utilImpl.serialization;

const ReflectApply = Reflect.apply;
const ReflectConstruct = Reflect.construct;
const ObjectDefineProperty = Object.defineProperty;
const ObjectGetOwnPropertyDescriptors = Object.getOwnPropertyDescriptors;
const ObjectSetPrototypeOf = Object.setPrototypeOf;
// Called on the snapshot's own argument array, so that a patched Array.prototype changes nothing.
const ArrayPrototypeSlice: (start: number) => unknown[] = Array.prototype.slice;

const flags = Cloudflare.compatibilityFlags;
const kSpecCompliantPropertyAttributes =
  flags['spec_compliant_property_attributes'] === true;

// What a key's get() returns when the current frame holds no value under it. That differs from
// holding undefined: exit() stores undefined, and getStore() then returns it rather than the
// default value.
const kMissing = Symbol('kMissing');

function illegalInvocation(): TypeError {
  return new TypeError(kIllegalInvocation);
}

function notNew(type: string): TypeError {
  return new TypeError(
    `Failed to construct '${type}': Please use the 'new' operator, this object ` +
      'constructor cannot be called as a function.'
  );
}

// JSG names a jsg::Function parameter 'function', a v8::Local<v8::Function> one 'Function', and
// a missing v8::Local<v8::Value> one 'Value'.
function notOfType(
  type: string,
  method: string,
  index: number,
  expected: string
): TypeError {
  return new TypeError(
    `Failed to execute '${method}' on '${type}': parameter ${index} is not of type '${expected}'.`
  );
}

function notOfTypeInConstructor(
  type: string,
  index: number,
  expected: string
): TypeError {
  return new TypeError(
    `Failed to construct '${type}': constructor parameter ${index} is not of type '${expected}'.`
  );
}

// A JSG_STRUCT parameter takes undefined, null or any object.
function isStructValue(value: unknown): boolean {
  return (
    value == null || typeof value === 'object' || typeof value === 'function'
  );
}

// Converts a value as a JSG string parameter does: a symbol throws a TypeError.
function toJsgString(value: unknown): string {
  // eslint-disable-next-line @typescript-eslint/no-unnecessary-template-expression
  return `${value as string}`;
}

type AnyFunction = (...args: unknown[]) => unknown;

function callInFrame(
  captured: CapturedAsyncContext,
  fn: AnyFunction,
  thisArg: unknown,
  args: unknown[]
): unknown {
  // enter() checks the request before it changes the frame, so nothing needs restoring if it
  // throws.
  const prior = captured.enter();
  try {
    return ReflectApply(fn, thisArg, args);
  } finally {
    restore(prior);
  }
}

// A function that calls `fn` with `thisArg` in the captured frame, as
// jsg::AsyncContextFrame::wrap() makes one: anonymous, of length 0, and constructible.
function bindTo(
  captured: CapturedAsyncContext,
  fn: AnyFunction,
  thisArg: unknown
): AnyFunction {
  return function (...args: unknown[]): unknown {
    return callInFrame(captured, fn, thisArg, args);
  };
}

interface AsyncLocalStorageOptions {
  defaultValue?: unknown;
  name?: unknown;
}

class AsyncLocalStorageImpl {
  #key: AsyncContextKey;
  #defaultValue: unknown;
  #name: string;
  #enabled = true;

  constructor(options: AsyncLocalStorageOptions | null | undefined) {
    let defaultValue: unknown = undefined;
    let name = '';
    if (options != null) {
      // JSG_STRUCT(defaultValue, name) reads the fields in that order.
      defaultValue = options.defaultValue;
      const maybeName = options.name;
      if (maybeName !== undefined) name = toJsgString(maybeName);
    }
    this.#key = createKey();
    this.#defaultValue = defaultValue;
    this.#name = name;
    markUncloneable(this);
  }

  static is(value: unknown): value is AsyncLocalStorageImpl {
    return typeof value === 'object' && value !== null && #key in value;
  }

  get name(): string {
    if (!AsyncLocalStorageImpl.is(this)) throw illegalInvocation();
    return this.#name;
  }

  getStore(): unknown {
    if (!AsyncLocalStorageImpl.is(this)) throw illegalInvocation();
    if (!this.#enabled) return undefined;
    const value = this.#key.get(kMissing);
    return value === kMissing ? this.#defaultValue : value;
  }

  run(store: unknown, callback: unknown, ...args: unknown[]): unknown {
    if (!AsyncLocalStorageImpl.is(this)) throw illegalInvocation();
    if (arguments.length === 0) {
      throw notOfType('AsyncLocalStorage', 'run', 1, 'Value');
    }
    if (typeof callback !== 'function') {
      throw notOfType('AsyncLocalStorage', 'run', 2, 'function');
    }
    if (!this.#enabled) return ReflectApply(callback, globalThis, args);
    const prior = this.#key.enter(store);
    try {
      return ReflectApply(callback, globalThis, args);
    } finally {
      restore(prior);
    }
  }

  // Node.js runs the callback outside of any context. A frame that holds
  // undefined under the key does the same, and propagates the same way.
  exit(callback: unknown, ...args: unknown[]): unknown {
    if (!AsyncLocalStorageImpl.is(this)) throw illegalInvocation();
    if (typeof callback !== 'function') {
      throw notOfType('AsyncLocalStorage', 'exit', 1, 'function');
    }
    if (!this.#enabled) return ReflectApply(callback, globalThis, args);
    const prior = this.#key.enter(undefined);
    try {
      return ReflectApply(callback, globalThis, args);
    } finally {
      restore(prior);
    }
  }

  enterWith(store: unknown): void {
    if (!AsyncLocalStorageImpl.is(this)) throw illegalInvocation();
    if (arguments.length === 0) {
      throw notOfType('AsyncLocalStorage', 'enterWith', 1, 'Value');
    }
    if (!this.#enabled) return;
    this.#key.enter(store);
  }

  disable(): this {
    if (!AsyncLocalStorageImpl.is(this)) throw illegalInvocation();
    this.#enabled = false;
    return this;
  }

  static bind(fn: unknown): AnyFunction {
    if (typeof fn !== 'function') {
      throw notOfType('AsyncLocalStorage', 'bind', 1, 'Function');
    }
    return bindTo(captureWithRequest(), fn as AnyFunction, globalThis);
  }

  static snapshot(): AnyFunction {
    const captured = captureWithRequest();
    return function (...args: unknown[]): unknown {
      // The request is checked before the argument, as wrapSnapshot() does.
      const prior = captured.enter();
      try {
        const fn = args[0];
        if (typeof fn !== 'function') {
          throw new TypeError('The first argument must be a function');
        }
        const callbackArgs = ReflectApply(ArrayPrototypeSlice, args, [1]);
        return ReflectApply(fn, globalThis, callbackArgs);
      } finally {
        restore(prior);
      }
    };
  }
}

class AsyncResourceImpl {
  #captured: CapturedAsyncContext;

  // The type is converted to a string, as JSG does, and then not used.
  constructor(type: unknown, options: unknown) {
    if (type !== undefined) toJsgString(type);
    if (!isStructValue(options)) {
      throw notOfTypeInConstructor('AsyncResource', 2, 'Options');
    }
    if (
      options != null &&
      (options as { triggerAsyncId?: unknown }).triggerAsyncId !== undefined
    ) {
      throw new Error(
        "The 'triggerAsyncId' field on 'Options' is not implemented."
      );
    }
    // Only a resource created in a frame other than the root is tied to the current request.
    this.#captured = capture();
    markUncloneable(this);
  }

  static is(value: unknown): value is AsyncResourceImpl {
    return typeof value === 'object' && value !== null && #captured in value;
  }

  static bind(fn: unknown, type: unknown, thisArg: unknown): AnyFunction {
    if (typeof fn !== 'function') {
      throw notOfType('AsyncResource', 'bind', 1, 'Function');
    }
    if (type !== undefined) toJsgString(type);
    // JSG gives it the original AsyncResource.prototype, whatever that property has become.
    const resource = new AsyncResourceImpl(undefined, undefined);
    ObjectSetPrototypeOf(resource, kAsyncResourcePrototype);
    // Calls the class's own bind(), not whatever the prototype's bind has become.
    // eslint-disable-next-line @typescript-eslint/unbound-method
    return ReflectApply(AsyncResourceImpl.prototype.bind, resource, [
      fn,
      thisArg,
    ]) as AnyFunction;
  }

  bind(fn: unknown, thisArg: unknown): AnyFunction {
    if (!AsyncResourceImpl.is(this)) throw illegalInvocation();
    if (typeof fn !== 'function') {
      throw notOfType('AsyncResource', 'bind', 1, 'Function');
    }
    const bound = bindTo(
      this.#captured,
      fn as AnyFunction,
      thisArg === undefined ? globalThis : thisArg
    ) as AnyFunction & { asyncResource: unknown };
    bound.asyncResource = this;
    return bound;
  }

  runInAsyncScope(fn: unknown, thisArg: unknown, ...args: unknown[]): unknown {
    if (!AsyncResourceImpl.is(this)) throw illegalInvocation();
    if (typeof fn !== 'function') {
      throw notOfType('AsyncResource', 'runInAsyncScope', 1, 'function');
    }
    return callInFrame(
      this.#captured,
      fn as AnyFunction,
      thisArg === undefined ? globalThis : thisArg,
      args
    );
  }

  asyncId(): number {
    if (!AsyncResourceImpl.is(this)) throw illegalInvocation();
    return 0;
  }

  triggerAsyncId(): number {
    if (!AsyncResourceImpl.is(this)) throw illegalInvocation();
    return 0;
  }

  emitDestroy(): undefined {
    if (!AsyncResourceImpl.is(this)) throw illegalInvocation();
    return undefined;
  }
}

// The public constructors are functions rather than the classes, so that calling one without
// `new` throws JSG's error. Each constructs its class, for the private fields, with the
// prototype of new.target, which is a subclass's when called through super().
function AsyncLocalStorage(
  this: unknown,
  options?: unknown
): AsyncLocalStorageImpl {
  // TypeScript types new.target as always defined, but a call without `new` leaves it undefined.
  // eslint-disable-next-line @typescript-eslint/no-unnecessary-condition
  if (new.target === undefined) throw notNew('AsyncLocalStorage');
  if (!isStructValue(options)) {
    throw notOfTypeInConstructor(
      'AsyncLocalStorage',
      1,
      'AsyncLocalStorageOptions'
    );
  }
  return ReflectConstruct(
    AsyncLocalStorageImpl,
    [options],
    new.target
  ) as AsyncLocalStorageImpl;
}

function AsyncResource(
  this: unknown,
  type?: unknown,
  options?: unknown
): AsyncResourceImpl {
  // TypeScript types new.target as always defined, but a call without `new` leaves it undefined.
  // eslint-disable-next-line @typescript-eslint/no-unnecessary-condition
  if (new.target === undefined) throw notNew('AsyncResource');
  return ReflectConstruct(
    AsyncResourceImpl,
    [type, options],
    new.target
  ) as AsyncResourceImpl;
}

// A method and its length: 0, or the number of required arguments under
// spec_compliant_property_attributes, as JSG gives it.
type Member = [name: string, specLength: number];

function methodDescriptor(
  source: PropertyDescriptorMap,
  [name, specLength]: Member
): PropertyDescriptor {
  const value = source[name]?.value as AnyFunction;
  ObjectDefineProperty(value, 'length', {
    value: kSpecCompliantPropertyAttributes ? specLength : 0,
  });
  return { value, writable: true, enumerable: true, configurable: true };
}

// Lays out a constructor's static methods and prototype as JSG does for a resource type: the
// methods and accessors in declaration order and enumerable; then `constructor`; then what
// markAsRuntimeClass() adds. `prototype` is read-only under immutable_api_prototypes.
function defineResourceType(
  ctor: AnyFunction,
  impl: { prototype: object },
  name: string,
  statics: Member[],
  methods: Member[],
  getters: string[]
): void {
  const staticSource = ObjectGetOwnPropertyDescriptors(impl);
  const protoSource = ObjectGetOwnPropertyDescriptors(impl.prototype);

  // JSG constructors report length 0 whatever their parameters.
  ObjectDefineProperty(ctor, 'length', { value: 0 });

  for (const member of statics) {
    ObjectDefineProperty(
      ctor,
      member[0],
      methodDescriptor(staticSource, member)
    );
  }

  const proto = {};
  for (const member of methods) {
    ObjectDefineProperty(
      proto,
      member[0],
      methodDescriptor(protoSource, member)
    );
  }
  for (const getterName of getters) {
    // The getter is redefined on the prototype, not called here.
    // eslint-disable-next-line @typescript-eslint/unbound-method
    const get = protoSource[getterName]?.get as AnyFunction;
    ObjectDefineProperty(get, 'name', {
      value: kSpecCompliantPropertyAttributes ? `get ${getterName}` : '',
    });
    ObjectDefineProperty(proto, getterName, {
      get,
      enumerable: true,
      configurable: true,
    });
  }
  ObjectDefineProperty(proto, 'constructor', {
    value: ctor,
    writable: true,
    enumerable: false,
    configurable: true,
  });
  // The tag, the runtime-class marker and util.inspect()'s hook, as the bootstrap's classes get
  // them; the tag only under set_tostring_tag.
  markAsRuntimeClass(proto, name);
  removeToStringTagUnlessFlagged(proto);

  ObjectDefineProperty(ctor, 'prototype', {
    value: proto,
    writable: flags['immutable_api_prototypes'] !== true,
  });
}

// What node:async_hooks, node:diagnostics_channel and node:events use: these classes under the
// TS_ASYNC_LOCAL_STORAGE autogate, the C++ ones otherwise. The classes are laid out only when
// they are used.
const useTs = asyncHooks.AsyncContextOps.isEnabled();

if (useTs) {
  defineResourceType(
    AsyncLocalStorage as AnyFunction,
    AsyncLocalStorageImpl,
    'AsyncLocalStorage',
    [
      ['bind', 1],
      ['snapshot', 0],
    ],
    [
      ['run', 2],
      ['exit', 1],
      ['getStore', 0],
      ['enterWith', 1],
      ['disable', 0],
    ],
    ['name']
  );

  defineResourceType(
    AsyncResource as AnyFunction,
    AsyncResourceImpl,
    'AsyncResource',
    [['bind', 1]],
    [
      ['asyncId', 0],
      ['triggerAsyncId', 0],
      ['bind', 1],
      ['runInAsyncScope', 1],
      ['emitDestroy', 0],
    ],
    []
  );
}
const kAsyncResourcePrototype = (AsyncResource as AnyFunction)
  .prototype as object;

export const SelectedAsyncLocalStorage = useTs
  ? (AsyncLocalStorage as unknown as typeof asyncHooks.AsyncLocalStorage)
  : asyncHooks.AsyncLocalStorage;

export const SelectedAsyncResource = useTs
  ? (AsyncResource as unknown as typeof asyncHooks.AsyncResource)
  : asyncHooks.AsyncResource;
