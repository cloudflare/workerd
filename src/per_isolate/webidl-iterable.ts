'use strict';

// WebIDL's "create a sequence from an iterable", for the bootstrap modules
// that convert a sequence<T> argument by hand. It requires only is-object.
// An API that keeps C++ JSG's jsg::Sequence conversion uses jsg-sequence.ts,
// which steps the iterator differently.
//
// Spelled out rather than written as for...of, which differs from WebIDL in
// two observable ways: it reads [Symbol.iterator] a second time after the
// caller's check, and it closes the iterator when a conversion throws.
// Readable streams step an iterator one pull at a time and close it on
// cancel, so webstreams/readable.ts keeps its own steps.

import type { IsObjectHelpers } from './is-object';

const { FunctionPrototypeCall, ObjectDefineProperty, TypeError } = primordials;
const { isObject } = require('is-object') as IsObjectHelpers;

// The TypeError texts for the protocol's failures.
type IterableMessages = {
  iteratorNotObject: string;
  resultNotObject: string;
};

// V8's texts for the same failures in for...of.
const kForOfMessages: IterableMessages = {
  iteratorNotObject: 'Result of the Symbol.iterator method is not an object',
  resultNotObject: 'Iterator result is not an object',
};

const kNextNotCallable = "Iterator's next method is not a function";

// Calls `method`, the @@iterator the caller read from `iterable` and checked
// is callable, and steps the iterator to the end, passing each value to
// `each`. Anything `each` throws propagates without the iterator being
// closed. A `next` that is not callable throws before the first step, which
// is not observable: nothing runs in between.
function forEachOfIterable(
  iterable: object,
  method: (this: object) => unknown,
  messages: IterableMessages,
  each: (value: unknown) => void
): void {
  const iterator: unknown = FunctionPrototypeCall(method, iterable);
  if (!isObject(iterator)) throw new TypeError(messages.iteratorNotObject);
  const next = (iterator as { next?: unknown }).next;
  if (typeof next !== 'function') throw new TypeError(kNextNotCallable);
  for (;;) {
    const result: unknown = FunctionPrototypeCall(next, iterator);
    if (!isObject(result)) throw new TypeError(messages.resultNotObject);
    if ((result as { done?: unknown }).done) return;
    each((result as { value?: unknown }).value);
  }
}

// Appends `value` to `list`, an array the caller made, to collect a
// sequence's elements. Defined, not pushed: push() stores by assignment,
// which an accessor that user code defines at the index on Array.prototype
// would take over, leaving a hole.
function appendElement(list: unknown[], value: unknown): void {
  ObjectDefineProperty(list, list.length, {
    __proto__: null,
    value,
    writable: true,
    enumerable: true,
    configurable: true,
  });
}

export type WebIdlIterableHelpers = {
  appendElement: typeof appendElement;
  forEachOfIterable: typeof forEachOfIterable;
  kForOfMessages: IterableMessages;
};
export type { IterableMessages };

module.exports = { appendElement, forEachOfIterable, kForOfMessages };
