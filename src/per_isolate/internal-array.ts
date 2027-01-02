'use strict';

// A leaf. User code can define index setters on Array.prototype, and
// Array.prototype.push(), like any write past an array's end, runs an
// inherited setter rather than defining the element. A built-in that makes a
// new array from one, such as Array.prototype.slice() or splice(), reads its
// `constructor`, which user code can replace too. So the bootstrap builds its
// internal lists in arrays whose prototype chain is one empty, frozen object,
// and hands user code an ordinary copy: Array.prototype.slice() defines its
// result's elements.
//
// Append to one with an index store, `list[list.length] = value`, and remove
// an element with removeFirst(): V8's Array.prototype.push(), indexOf() and
// splice() are fast only on arrays with the initial Array.prototype, and on
// these they are several times slower. Nor do these arrays have an
// iterator: read them by index.

const { ArrayPrototypeSlice, ObjectFreeze, ObjectSetPrototypeOf } = primordials;
const ArrayCtor = primordials.Array;

// Construction makes an array with InternalArray.prototype as its prototype,
// which a fresh array literal given a prototype later would not: setting it
// is a runtime call that costs several times the rest of the construction.
// Except in a try block, where Turbofan does not optimize the construction,
// which then costs as much as setting the prototype: on a hot path, make the
// array before the try. A constructor of its own, even one that only calls
// super(), would cost about three times the default one.
class InternalArray extends ArrayCtor<unknown> {}
{
  const prototype = InternalArray.prototype as { constructor?: unknown };
  ObjectSetPrototypeOf(prototype, null);
  delete prototype.constructor;
  ObjectFreeze(prototype);
}

function internalArray<T>(): T[] {
  return new InternalArray() as T[];
}

// Removes the first element that is `value`, if there is one, moving the
// later elements down.
function removeFirst(list: unknown[], value: unknown): void {
  const length = list.length;
  let i = 0;
  while (i < length && list[i] !== value) i++;
  if (i === length) return;
  for (; i < length - 1; i++) list[i] = list[i + 1];
  list.length = length - 1;
}

// An ordinary array of `list`'s elements.
function toUserArray<T>(list: readonly T[]): T[] {
  return ArrayPrototypeSlice(list) as T[];
}

export type InternalArrayHelpers = {
  internalArray: typeof internalArray;
  removeFirst: typeof removeFirst;
  toUserArray: typeof toUserArray;
};

module.exports = {
  internalArray,
  removeFirst,
  toUserArray,
};
