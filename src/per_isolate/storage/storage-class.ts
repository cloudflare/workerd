'use strict';

// Makes the classes of storage look as those that JSG makes.

import type { RuntimeClassHelpers } from '../runtime-class';

const {
  ArrayPrototypeForEach,
  ObjectDefineProperty,
  ObjectGetOwnPropertyDescriptor,
  ObjectHasOwn,
  ReflectOwnKeys,
  TypeError: TypeErrorCtor,
} = primordials;

const {
  kIllegalInvocation,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
}: RuntimeClassHelpers = require('runtime-class');

const kSpecCompliantPropertyAttributes =
  nativeOps('bootstrap').getCompatFlags()[
    'spec_compliant_property_attributes'
  ] === true;

// The error for a method whose receiver is no instance of its class.
function illegalInvocation(): TypeError {
  return new TypeErrorCtor(kIllegalInvocation);
}

// The error for a class that only the runtime makes instances of.
function illegalConstructor(): TypeError {
  return new TypeErrorCtor('Illegal constructor');
}

// `lengths` has how many arguments each method requires, unless it is none. Its
// prototype is null: this can run after the application's code.
function defineStorageClass(
  constructor: { readonly prototype: object },
  name: string,
  lengths: {
    readonly __proto__: null;
    readonly [method: string]: number | null;
  }
): void {
  const { prototype } = constructor;
  ArrayPrototypeForEach(ReflectOwnKeys(prototype), (key: string | symbol) => {
    if (typeof key !== 'string' || key === 'constructor') return;
    const descriptor = ObjectGetOwnPropertyDescriptor(prototype, key);
    ObjectDefineProperty(prototype, key, {
      __proto__: null,
      enumerable: true,
    });
    // An accessor has no `value` of its own.
    if (descriptor === undefined || !ObjectHasOwn(descriptor, 'value')) return;
    if (typeof descriptor.value === 'function') {
      setNameAndLength(
        descriptor.value,
        key,
        kSpecCompliantPropertyAttributes ? (lengths[key] ?? 0) : 0
      );
    }
  });
  setNameAndLength(constructor, name, 0);
  markAsRuntimeClass(prototype, name);
  removeToStringTagUnlessFlagged(prototype);
}

export type StorageClassHelpers = {
  defineStorageClass: typeof defineStorageClass;
  illegalConstructor: typeof illegalConstructor;
  illegalInvocation: typeof illegalInvocation;
};

module.exports = {
  defineStorageClass,
  illegalConstructor,
  illegalInvocation,
};
