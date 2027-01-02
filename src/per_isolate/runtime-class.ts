'use strict';

// Helpers that make a bootstrap class look as a JSG resource type does.

const {
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectFreeze,
  SymbolFor,
  SymbolToStringTag,
} = primordials;

const { getApiSymbol } = nativeOps('util');

const kInternalClass = SymbolFor('cloudflare:internal-class');
const kResourceTypeInspect = getApiSymbol('kResourceTypeInspect');
const kNoInspectProperties = ObjectFreeze({ __proto__: null });
// The marker's descriptor, as JSG defines it.
const kInternalClassDescriptor = ObjectFreeze({
  __proto__: null,
  value: kInternalClass,
  writable: false,
  enumerable: false,
  configurable: false,
});

// The message of the TypeError JSG throws for a member called with a receiver
// that is not an instance of its class.
const kIllegalInvocation =
  'Illegal invocation: function called with incorrect `this` reference. ' +
  'See https://developers.cloudflare.com/workers/observability/errors/' +
  '#illegal-invocation-errors for details.';

function setNameAndLength(fn: unknown, name: string, length: number): void {
  ObjectDefineProperties(fn, {
    __proto__: null,
    name: { __proto__: null, value: name },
    length: { __proto__: null, value: length },
  });
}

// What JSG puts on every resource type's prototype, in JSG's order: the tag;
// the marker tools use to recognize runtime classes; and util.inspect()'s
// formatting hook, which formats an instance from its accessors.
//
// The tag is writable, as JSG's is. WebIDL makes it non-writable, and the
// divergence is intentional: a bootstrap class stands in for a C++ one, and
// looks as it does. JSG sets the tag only under set_tostring_tag, but this
// sets it whatever the flags say, so that a class marked in the main phase,
// which must not depend on the flags, is the same in every context.
// removeToStringTagUnlessFlagged() takes it off again in a context without
// the flag.
function markAsRuntimeClass(proto: object, name: string): void {
  ObjectDefineProperties(proto, {
    __proto__: null,
    [SymbolToStringTag]: {
      __proto__: null,
      value: name,
      writable: true,
      enumerable: false,
      configurable: true,
    },
    [kInternalClass]: kInternalClassDescriptor,
    [kResourceTypeInspect]: {
      __proto__: null,
      value: kNoInspectProperties,
      writable: false,
      enumerable: false,
      configurable: true,
    },
  });
}

// Puts only markAsRuntimeClass()'s marker on `proto`, for a bootstrap class
// that defines its own tag and has no inspect hook, as the streams classes do.
function markAsInternalClass(proto: object): void {
  ObjectDefineProperty(proto, kInternalClass, kInternalClassDescriptor);
}

// Without set_tostring_tag JSG sets no tag, so this removes the one on
// `proto`. It reads the flags, so it may run only in the post-snapshot
// phase (main-post.ts) or in a module that loads after it.
function removeToStringTagUnlessFlagged(proto: object): void {
  if (nativeOps('bootstrap').getCompatFlags()['set_tostring_tag'] !== true) {
    delete (proto as Record<symbol, unknown>)[SymbolToStringTag];
  }
}

// Under immutable_api_prototypes JSG makes a constructor's `prototype`
// read-only, so this does the same to `ctor`'s. It reads the flags, as
// removeToStringTagUnlessFlagged() does.
function makePrototypeReadOnlyIfFlagged(ctor: object): void {
  if (
    nativeOps('bootstrap').getCompatFlags()['immutable_api_prototypes'] === true
  ) {
    ObjectDefineProperty(ctor, 'prototype', {
      __proto__: null,
      writable: false,
    } as PropertyDescriptor);
  }
}

export type RuntimeClassHelpers = {
  kIllegalInvocation: string;
  markAsInternalClass: typeof markAsInternalClass;
  markAsRuntimeClass: typeof markAsRuntimeClass;
  makePrototypeReadOnlyIfFlagged: typeof makePrototypeReadOnlyIfFlagged;
  removeToStringTagUnlessFlagged: typeof removeToStringTagUnlessFlagged;
  setNameAndLength: typeof setNameAndLength;
};

module.exports = {
  kIllegalInvocation,
  markAsInternalClass,
  markAsRuntimeClass,
  makePrototypeReadOnlyIfFlagged,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
};
