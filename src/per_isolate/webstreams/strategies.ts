'use strict';

// ByteLengthQueuingStrategy and CountQueuingStrategy (WHATWG Streams section 7).

import type { CommonHelpers } from './common';
import type { CompatFlags } from './compat';
import type { SerializationHelpers } from '../serialization';
import type { Messages } from './messages';
import type { ViewExtentHelpers } from './view-extent';

const {
  ArrayBufferPrototypeByteLengthGet,
  ObjectDefineProperties,
  SymbolToStringTag,
  TypeError,
} = primordials;

const { isArrayBuffer, isArrayBufferView } = nativeOps('types');

const { isActualObject, kEnumerable, kNullProtoObject, toStringTagProperty } =
  require('webstreams/common') as CommonHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;
const { strategyInitNotObject } = require('webstreams/messages') as Messages;
const { cppCompat } = require('webstreams/compat') as CompatFlags;
const { viewByteLength } =
  require('webstreams/view-extent') as ViewExtentHelpers;

// Per spec, the size function is the SAME function object for every
// strategy instance in the realm, and its name is 'size' (method shorthand
// gives the right .name and .length). The byteLength read is a deliberate,
// user-observable property access - that IS the specified behavior (the
// chunk is arbitrary user data, not a trusted view).
const byteLengthSize = {
  size(chunk: ArrayBufferView): number {
    return chunk.byteLength;
  },
}.size;

const countSize = {
  size(): number {
    return 1;
  },
}.size;

// cpp-compat (QS-1, QS-2, QS-3): jsg wraps C++'s static size function in a
// new function on every get, with no name, a prototype and a length of 0
// (the default parameter keeps the BLQS one's at 0), which `new` can call.
// The BLQS one reads a real ArrayBuffer's or view's byte length from its
// internal slots, ignoring a shadowing property; for another object it
// counts a byteLength property only if it is a number, cast to a uint32;
// anything else, null and undefined included, gives undefined (QS-6).
function newCppCountSize(): () => number {
  return function () {
    return 1;
  };
}
function newCppByteLengthSize(): (chunk?: unknown) => number | undefined {
  return function (chunk: unknown = undefined) {
    if (isArrayBuffer(chunk)) {
      return ArrayBufferPrototypeByteLengthGet(chunk as ArrayBuffer);
    }
    if (isArrayBufferView(chunk)) {
      return viewByteLength(chunk as ArrayBufferView);
    }
    if (
      (typeof chunk === 'object' && chunk !== null) ||
      typeof chunk === 'function'
    ) {
      const byteLength: unknown = (chunk as { byteLength?: unknown })
        .byteLength;
      if (typeof byteLength === 'number') return byteLength >>> 0;
    }
    return undefined;
  };
}

// Converts init as WebIDL converts a QueuingStrategyInit dictionary, to its
// one member. The type is optional-shaped because user input is arbitrary;
// the required-member check is the explicit TypeError below. A dictionary
// with a required member cannot be converted from undefined or null.
// className and given (whether the constructor received an argument at
// all) choose the C++ text for an init that is not an object.
function convertQueuingStrategyInit(
  init: { highWaterMark?: number },
  className: string,
  given: boolean
): number {
  if (!isActualObject(init) && typeof init !== 'function') {
    // cpp-compat (QS-4): the text names the class or the dictionary.
    throw new TypeError(
      strategyInitNotObject(className, given && init == null)
    );
  }
  // Read once, as WebIDL dictionary conversion reads each member once.
  const highWaterMark: unknown = init.highWaterMark;
  // cpp-compat (QS-5): jsg converts a missing member as a double, to NaN.
  if (highWaterMark === undefined && !cppCompat) {
    throw new TypeError('init.highWaterMark is required');
  }
  // No range validation: per spec (and WPT), bogus values like NaN or -1
  // are accepted here and only rejected by ExtractHighWaterMark at stream
  // construction time.
  return +(highWaterMark as number);
}

let assertIsByteLengthQueuingStrategy: (
  value: ByteLengthQueuingStrategy
) => void;
let assertIsCountQueuingStrategy: (value: CountQueuingStrategy) => void;

class ByteLengthQueuingStrategy {
  #highWaterMark: number;

  static {
    assertIsByteLengthQueuingStrategy = function (
      self: ByteLengthQueuingStrategy
    ) {
      if (!isActualObject(self) || !(#highWaterMark in self))
        throw new TypeError('Illegal invocation');
    };
  }

  constructor(init: { highWaterMark?: number }) {
    markUncloneable(this);
    this.#highWaterMark = convertQueuingStrategyInit(
      init,
      'ByteLengthQueuingStrategy',
      arguments.length > 0
    );
  }

  get highWaterMark(): number {
    assertIsByteLengthQueuingStrategy(this);
    return this.#highWaterMark;
  }

  get size(): (chunk: ArrayBufferView) => number {
    assertIsByteLengthQueuingStrategy(this);
    if (cppCompat) {
      return newCppByteLengthSize() as (chunk: ArrayBufferView) => number;
    }
    return byteLengthSize;
  }
}

class CountQueuingStrategy {
  #highWaterMark: number;

  static {
    assertIsCountQueuingStrategy = function (self: CountQueuingStrategy) {
      if (!isActualObject(self) || !(#highWaterMark in self))
        throw new TypeError('Illegal invocation');
    };
  }

  constructor(init: { highWaterMark?: number }) {
    markUncloneable(this);
    this.#highWaterMark = convertQueuingStrategyInit(
      init,
      'CountQueuingStrategy',
      arguments.length > 0
    );
  }

  get highWaterMark(): number {
    assertIsCountQueuingStrategy(this);
    return this.#highWaterMark;
  }

  get size(): () => number {
    assertIsCountQueuingStrategy(this);
    if (cppCompat) return newCppCountSize();
    return countSize;
  }
}

ObjectDefineProperties(ByteLengthQueuingStrategy.prototype, {
  __proto__: kNullProtoObject,
  highWaterMark: kEnumerable,
  size: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('ByteLengthQueuingStrategy'),
});

ObjectDefineProperties(CountQueuingStrategy.prototype, {
  __proto__: kNullProtoObject,
  highWaterMark: kEnumerable,
  size: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('CountQueuingStrategy'),
});

module.exports = {
  ByteLengthQueuingStrategy,
  CountQueuingStrategy,
};
