'use strict';

// The global structuredClone(), installed by main.ts on
// ServiceWorkerGlobalScope.prototype.
//
// This module is the WebIDL layer: the receiver check, the argument count, and
// the conversion of the StructuredSerializeOptions dictionary. The clone itself
// is the native serializer's, through the structuredClone() of
// nativeOps('serialization'), so which values clone, which objects transfer,
// and the errors for either are the serializer's. The behavior is specified in
// src/tests/structured-clone/AGENTS.md.

import type { RuntimeClassHelpers } from './runtime-class';
import type { IsObjectHelpers } from './is-object';
import type { WebIdlIterableHelpers } from './webidl-iterable';

const {
  ObjectDefineProperty,
  SymbolIterator,
  TypeError: TypeErrorCtor,
} = primordials;

const { structuredClone: nativeStructuredClone } = nativeOps('serialization');

// The global proxy, which is the receiver of `globalThis.structuredClone(v)`.
const globalReceiver: unknown = globalThis;

// The texts of the C++ method this replaced, kept where the behavior
// matches.
const { kIllegalInvocation: ILLEGAL_INVOCATION } =
  require('runtime-class') as RuntimeClassHelpers;
const { isObject } = require('is-object') as IsObjectHelpers;
const NO_VALUE =
  "Failed to execute 'structuredClone' on 'ServiceWorkerGlobalScope': " +
  "parameter 1 is not of type 'Value'.";
const BAD_OPTIONS =
  "Failed to execute 'structuredClone' on 'ServiceWorkerGlobalScope': " +
  "parameter 2 is not of type 'StructuredCloneOptions'.";
const BAD_TRANSFER =
  "Incorrect type for the 'transfer' field on 'StructuredCloneOptions': " +
  "the provided value is not of type 'sequence<object>'.";
const BAD_TRANSFER_ITEM =
  "Incorrect type for an element of the 'transfer' field on " +
  "'StructuredCloneOptions': the provided value is not of type 'object'.";
const { forEachOfIterable, kForOfMessages } =
  require('webidl-iterable') as WebIdlIterableHelpers;

// WebIDL's conversion to sequence<object>: any iterable, consumed through its
// own iterator (the user's, by contract), into an array of our own that the
// native side can read without running user code.
function toObjectSequence(value: unknown): object[] {
  if (!isObject(value)) {
    throw new TypeErrorCtor(BAD_TRANSFER);
  }
  const method: unknown = (value as Record<symbol, unknown>)[SymbolIterator];
  if (typeof method !== 'function') {
    throw new TypeErrorCtor(BAD_TRANSFER);
  }
  const list: object[] = [];
  forEachOfIterable(
    value,
    method as (this: object) => unknown,
    kForOfMessages,
    (item) => {
      if (!isObject(item)) {
        throw new TypeErrorCtor(BAD_TRANSFER_ITEM);
      }
      // Defined, not pushed: push() stores by assignment, which an accessor
      // that user code defines at the index on Array.prototype would take
      // over, leaving a hole.
      ObjectDefineProperty(list, list.length, {
        __proto__: null,
        value: item,
        writable: true,
        enumerable: true,
        configurable: true,
      });
    }
  );
  return list;
}

// A method, so the function has no `prototype` and is not a constructor, like
// the JSG method it replaced.
const { structuredClone } = {
  structuredClone(this: unknown, value: unknown, options?: unknown): unknown {
    // WebIDL: an operation of the global takes undefined or null as the
    // global itself.
    if (this != null && this !== globalReceiver) {
      throw new TypeErrorCtor(ILLEGAL_INVOCATION);
    }
    if (arguments.length === 0) {
      throw new TypeErrorCtor(NO_VALUE);
    }
    let transfer: object[] | undefined;
    if (options != null) {
      if (!isObject(options)) {
        throw new TypeErrorCtor(BAD_OPTIONS);
      }
      const list = (options as { transfer?: unknown }).transfer;
      if (list !== undefined) {
        transfer = toObjectSequence(list);
      }
    }
    return nativeStructuredClone(value, transfer);
  },
};

// WebIDL: the optional options argument does not count.
ObjectDefineProperty(structuredClone, 'length', {
  __proto__: null,
  configurable: true,
  enumerable: false,
  writable: false,
  value: 1,
});

module.exports = { structuredClone };
