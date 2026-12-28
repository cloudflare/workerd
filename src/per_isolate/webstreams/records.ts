'use strict';

// Null-prototype objects for internal use: the frozen null-prototype object
// and the record classes made with nullPrototypeRecord(). A leaf module: it
// requires nothing and reads no flags, so a module loaded in the main phase,
// such as jsg-sequence.ts, can require it.

const { ObjectFreeze, ObjectSetPrototypeOf } = primordials;

// What an omitted (or null) dictionary argument stands for. Null-prototype:
// WebIDL reads nothing for an omitted dictionary, so neither may we.
const kNullProtoObject: object = ObjectFreeze({ __proto__: null });

// Makes a class's instances null-prototype records: detaches its prototype
// from Object.prototype, deletes its `constructor` and freezes it, once, so a
// record that reached user code could not be used to give every record a
// member. For internal objects only: a record has no Object.prototype
// methods, and its prototype is shared by every record of the class.
//
// An object literal with a __proto__ member (`{ __proto__: kNullProtoObject,
// ... }`) sets its prototype with a runtime call every time it is evaluated,
// and `{ __proto__: null, ... }` creates a dictionary-mode object. A record
// class costs no more to instantiate than a plain literal, and its instances
// keep fast, in-object properties, so it is the shape for internal objects
// created per chunk, per operation or per stream. Its constructor must set
// every member, undefined when absent, so the shape is stable and no member
// is looked up on the prototype. Declare the fields with `declare`, so the
// class has no field initializers to run before the constructor's stores.
function nullPrototypeRecord<
  C extends abstract new (...args: never[]) => object,
>(recordClass: C): C {
  const prototype = recordClass.prototype as { constructor?: unknown };
  ObjectSetPrototypeOf(prototype, null);
  delete prototype.constructor;
  ObjectFreeze(prototype);
  return recordClass;
}

export type RecordHelpers = {
  kNullProtoObject: typeof kNullProtoObject;
  nullPrototypeRecord: typeof nullPrototypeRecord;
};

module.exports = { kNullProtoObject, nullPrototypeRecord };
