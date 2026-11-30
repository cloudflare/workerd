'use strict';

// Helpers that make a bootstrap class look as a JSG resource type does.

const { ObjectDefineProperties, ObjectFreeze, SymbolFor, SymbolToStringTag } =
  primordials;

const { getApiSymbol } = utils;

const kInternalClass = SymbolFor('cloudflare:internal-class');
const kResourceTypeInspect = getApiSymbol('kResourceTypeInspect');
const kNoInspectProperties = ObjectFreeze({ __proto__: null });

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

// What JSG puts on every resource type's prototype, in JSG's order: under
// set_tostring_tag, the tag; the marker tools use to recognize runtime
// classes; and util.inspect()'s formatting hook, which formats an instance
// from its accessors.
function markAsRuntimeClass(proto: object, name: string): void {
  if (compatFlags['set_tostring_tag'] === true) {
    ObjectDefineProperties(proto, {
      __proto__: null,
      [SymbolToStringTag]: {
        __proto__: null,
        value: name,
        writable: true,
        enumerable: false,
        configurable: true,
      },
    });
  }
  ObjectDefineProperties(proto, {
    __proto__: null,
    [kInternalClass]: {
      __proto__: null,
      value: kInternalClass,
      writable: false,
      enumerable: false,
      configurable: false,
    },
    [kResourceTypeInspect]: {
      __proto__: null,
      value: kNoInspectProperties,
      writable: false,
      enumerable: false,
      configurable: true,
    },
  });
}

export type RuntimeClassHelpers = {
  kIllegalInvocation: string;
  markAsRuntimeClass: typeof markAsRuntimeClass;
  setNameAndLength: typeof setNameAndLength;
};

module.exports = {
  kIllegalInvocation,
  markAsRuntimeClass,
  setNameAndLength,
};
