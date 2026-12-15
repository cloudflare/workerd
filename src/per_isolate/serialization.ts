'use strict';

// The protocol by which the classes implemented here take part in structured
// serialization (structuredClone(), postMessage(), RPC, Durable Object
// storage), modelled on Node.js's js_transferable. jsg/ser.h describes the
// C++ side and the format, and "Classes Implemented in JavaScript" in
// docs/jsg.md has a complete example of a cloneable class. A leaf module,
// which main.ts loads whatever the compatibility flags.
//
// An instance markUncloneable() marks throws DataCloneError when serialized,
// unless the serialization takes it as an external (a stream over RPC). Only
// a marked instance is offered as an external, so a class whose instances
// are externals must mark each one. One markCloneable() marks with its
// class's Cloneable, which makeCloneable() returns, is serialized as
// makeCloneable() says, whatever its prototype is by then:
//
// - deserializeInfo names the class's constructor as 'module:Export', an
//   export of a module the bootstrap loads. Serialized data, including
//   Durable Object storage, holds it, so it can never change: keep a renamed
//   class's old export as an alias. The deserializer finds only modules
//   already loaded, and can't load one (V8 runs no JavaScript while it
//   reads), so the module must be required while the bootstrap runs, not
//   lazily. The export must be a data property, as
//   `module.exports = { ... }` makes it: the deserializer can't call a
//   getter, so data naming one can't be read.
// - Whether the module is loaded, not what the compatibility flags expose,
//   decides whether a reader can read the class: data naming a class whose
//   module isn't loaded can't be read, and data from an untrusted source,
//   such as an RPC peer, can make an instance of any class whose module is.
//   A reader may have different flags from the writer. Load the module
//   whatever the flags if every reader must read the class, as when it
//   replaces a C++ class under a flag, so that data written either way can
//   be read either way. Load the module of a class that only some flags
//   expose, such as an experimental one, only under those flags, as
//   main-post.ts does CloneableTestBox's.
// - clone(instance) returns the instance's data: any serializable value,
//   which may refer to the instance itself.
// - deserialize(instance, data) initializes an instance from the data.
//
// Either mark is ignored on an object whose prototype is Object.prototype or
// null: to keep plain objects cheap, the serializer does not check them for
// one. Mark instances of a class, or of a prototype of the runtime's own.
// User code can give an instance either prototype, and so have it copied as a
// plain object, with its own enumerable string-keyed properties. Keep an
// instance's state out of those: in #private fields or a WeakMap for an
// uncloneable class, and under private symbols for a cloneable one.
// Either is ignored, too, on an instance of a built-in that V8 serializes
// itself, even of a subclass: an Array, ArrayBuffer, SharedArrayBuffer,
// typed array, DataView, Date, Map, Set, RegExp, or Boolean, Number or String
// object is cloned as the built-in. makeCloneable() rejects a class that
// inherits from one, and one that inherits from Error: the deserializer makes
// an ordinary object, never an error.
//
// The deserializer makes the instance from Export.prototype WITHOUT calling
// the constructor, marks it with the class's Cloneable, and calls
// deserialize() once the whole value has been read, in the order the
// instances were read. So:
//
// - Keep the state deserialize() restores under private symbols
//   (nativeOps('util').getPrivateSymbol), not #private fields, which an
//   instance made without the constructor lacks; and brand-check it the same
//   way, not with `#field in`.
// - Define the instance's other properties with ObjectDefineProperty(), not
//   `=`, which calls any setter on the prototype chain, where user code may
//   have installed one: on the class's prototype if user code can reach it,
//   or on Object.prototype. Assigning with a private symbol is safe: V8 never
//   looks one up the prototype chain.
// - Validate the data completely: it may come from an untrusted source, such
//   as an RPC peer, and need not be anything clone() returned. Check the type
//   of every value read from it: over RPC, a value in the data may be a stub,
//   which reports every property as present. Don't keep anything derived from
//   it that later reaches a native binding unchecked.
// - Use primordials only: deserialize() runs on an instance whose prototype
//   and globals user code may have changed. Read the data's properties with
//   getOwnDataProperty(), not `data.x` or destructuring, which look a
//   property the data lacks up on its prototype chain, where user code may
//   have installed a getter.
// - Don't use other objects in the data: their deserialize() may not have
//   run yet.

const {
  Array,
  ArrayBuffer,
  ArrayPrototypeIncludes,
  Boolean,
  DataView,
  Date,
  Error,
  Map,
  Number,
  ObjectFreeze,
  ObjectGetOwnPropertyDescriptor,
  ObjectGetPrototypeOf,
  ObjectHasOwn,
  ObjectSetPrototypeOf,
  RegExp,
  Set,
  String,
  SymbolToStringTag,
  TypedArrayPrototype,
  TypeError,
} = primordials;
const { getPrivateSymbol } = nativeOps('util');

const kSerializeMode = getPrivateSymbol('workerd:serializeMode');
const kCloneable = getPrivateSymbol('workerd:cloneable');

// The mark of an uncloneable instance, JS_SERIALIZE_MODE_UNCLONEABLE in
// jsg/ser.h. Any mark but a Cloneable or a string would do: a string mark is
// the DataCloneError's message (see markUncloneable()).
const kUncloneable = 0;

// The prototypes of the built-ins that V8 serializes itself, never offering
// an instance to the serializer, which would read its mark. SharedArrayBuffer
// is recognized by isSharedArrayBufferPrototype() instead.
const kNativelySerializedPrototypes: readonly object[] = [
  Array.prototype,
  ArrayBuffer.prototype,
  TypedArrayPrototype,
  DataView.prototype,
  Date.prototype,
  Map.prototype,
  Set.prototype,
  RegExp.prototype,
  Boolean.prototype,
  Number.prototype,
  String.prototype,
];

// How the instances of a class are serialized: the class's descriptor in
// jsg/ser.h, whose own properties C++ reads. A null-prototype record, so that
// reading it finds no Object.prototype property, which makeCloneable()
// freezes: the serializer reads a descriptor's properties once, and rejects
// one whose clone or deserializeInfo could change.
class Cloneable<T extends object> {
  declare deserializeInfo: string;
  declare clone: (instance: T) => unknown;
  declare deserialize: (instance: T, data: unknown) => void;
  constructor(
    deserializeInfo: string,
    clone: (instance: T) => unknown,
    deserialize: (instance: T, data: unknown) => void
  ) {
    this.deserializeInfo = deserializeInfo;
    this.clone = clone;
    this.deserialize = deserialize;
  }
}
ObjectSetPrototypeOf(Cloneable.prototype, null);
delete (Cloneable.prototype as { constructor?: unknown }).constructor;
ObjectFreeze(Cloneable.prototype);

// Marks `instance` as not serializable. Serializing it throws DataCloneError
// with `message`, if given, as its message: the mark is then the message.
function markUncloneable(instance: object, message?: string): void {
  (instance as Record<symbol, unknown>)[kSerializeMode] =
    message ?? kUncloneable;
}

// Marks `instance` as serializable as `cloneable` says.
function markCloneable<T extends object>(
  instance: T,
  cloneable: Cloneable<T>
): void {
  (instance as Record<symbol, unknown>)[kSerializeMode] = cloneable;
}

// Whether `proto` is SharedArrayBuffer.prototype, recognized by its own
// @@toStringTag. Not by the SharedArrayBuffer global: a zygote preparing a
// startup snapshot fails when the bootstrap touches it, as V8 adds it only
// once the snapshot is restored, and a list built without it would be baked
// into the snapshot.
function isSharedArrayBufferPrototype(proto: object): boolean {
  return (
    ObjectGetOwnPropertyDescriptor(proto, SymbolToStringTag)?.value ===
    'SharedArrayBuffer'
  );
}

// Returns the Cloneable with which the constructor of `ctor` marks each
// instance: see the top of this file. An instance of a subclass is
// serialized as one of `ctor`. Throws if `ctor` inherits from a built-in that
// V8 serializes itself, or from Error.
function makeCloneable<T extends object>(
  ctor: abstract new (...args: never[]) => T,
  deserializeInfo: string,
  clone: (instance: T) => unknown,
  deserialize: (instance: T, data: unknown) => void
): Cloneable<T> {
  for (
    let proto: object | null = ctor.prototype;
    proto !== null;
    proto = ObjectGetPrototypeOf(proto)
  ) {
    if (
      ArrayPrototypeIncludes(kNativelySerializedPrototypes, proto) ||
      isSharedArrayBufferPrototype(proto)
    ) {
      throw new TypeError(
        `${deserializeInfo} inherits from a built-in that V8 serializes ` +
          'itself, so it cannot be cloneable.'
      );
    }
    if (proto === Error.prototype) {
      throw new TypeError(
        `${deserializeInfo} inherits from Error, so it cannot be cloneable.`
      );
    }
  }
  const cloneable = ObjectFreeze(
    new Cloneable(deserializeInfo, clone, deserialize)
  );
  (ctor.prototype as Record<symbol, unknown>)[kCloneable] = cloneable;
  return cloneable;
}

// Returns the value of `data`'s own data property `key`, or undefined if it
// has none, or has an accessor instead. Reads neither the prototype chain nor
// the property descriptor's, and calls no getter. Runs no user code unless
// `data` is a Proxy, which deserialized data never is. Over RPC, it can return
// a stub whatever `key` is, so check the type of what it returns.
function getOwnDataProperty(data: object, key: string): unknown {
  const descriptor = ObjectGetOwnPropertyDescriptor(data, key);
  if (descriptor === undefined || !ObjectHasOwn(descriptor, 'value')) {
    return undefined;
  }
  return descriptor.value;
}

export type { Cloneable };

export type SerializationHelpers = {
  markUncloneable: typeof markUncloneable;
  markCloneable: typeof markCloneable;
  makeCloneable: typeof makeCloneable;
  getOwnDataProperty: typeof getOwnDataProperty;
};

module.exports = ObjectFreeze({
  markUncloneable,
  markCloneable,
  makeCloneable,
  getOwnDataProperty,
} satisfies SerializationHelpers);
