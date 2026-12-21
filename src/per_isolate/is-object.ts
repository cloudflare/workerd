'use strict';

// Whether a value is an ECMAScript Object, functions included: what WebIDL
// and the ECMAScript spec mean by "is an Object" and what Type(value) is
// Object tests. A leaf module: it requires nothing.

function isObject(value: unknown): value is object {
  return (
    (typeof value === 'object' && value !== null) || typeof value === 'function'
  );
}

export type IsObjectHelpers = {
  isObject: typeof isObject;
};

module.exports = { isObject };
