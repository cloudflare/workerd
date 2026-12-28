'use strict';

// C++ JSG's conversion of a jsg::Sequence<T> argument, for a bootstrap module
// that takes over an API whose C++ method takes one. Each step is one of
// jsg/iterator.h's, in its order: SequenceWrapper::tryUnwrap(),
// GeneratorWrapper::tryUnwrap(), Generator and GeneratorNext. So user code
// (@@iterator, the iterator's methods, the getters of each step and what the
// element converter reads) runs when and as often as under C++, and each
// error has C++'s text. It requires only is-object and webstreams/records,
// for its null-prototype records.
//
// jsg::Sequence is not ported to Rust JSG: an API whose TypeScript facade
// passes its arguments to a Rust handle converts a sequence here, before the
// call, and the handle takes the array.
//
// Like C++ JSG, it calls the iterator's `throw` with an error a step or an
// element's conversion raises, and calls `return` only when the iteration
// ends without the iterator reporting done, which is when `next` is not a
// function; an error that ends the iteration doesn't call it.
//
// This is not WebIDL's "create a sequence from an iterable", which reads
// neither `throw` nor `return`, and throws for a primitive string, which
// here is not a sequence, so that a caller taking a union can try the
// string's type next. A string object is iterated under both. An API that
// follows WebIDL rather than C++ JSG doesn't use this module.
//
// One difference from native JSG is visible: an error that a user's iterator
// method throws carries this module's frames in its stack, below the user's,
// where under C++ JSG the frame below the user's is the native method's. The
// TypeErrors the module raises itself start after `caller` (see
// tryConvertSequence()).

import type { IsObjectHelpers } from './is-object';
import type { RecordHelpers } from './webstreams/records';

const {
  ErrorCaptureStackTrace,
  FunctionPrototypeCall,
  ObjectDefineProperty,
  Symbol: SymbolCtor,
  SymbolIterator,
  TypeError: TypeErrorCtor,
} = primordials;

const { isObject } = require('is-object') as IsObjectHelpers;
const { kNullProtoObject, nullPrototypeRecord } =
  require('webstreams/records') as RecordHelpers;

// What an element converter returns for a value that is not of its type, as
// a C++ TypeWrapper's tryUnwrap() returns kj::none, and what
// tryConvertSequence() returns for a value that is not a sequence.
// Uses primordials.Symbol so this module stays safe even if loaded on first
// use after user code replaces globals.
const kNotOfType: unique symbol = SymbolCtor('not of type');

// Converts one element, as the TypeWrapper of the sequence's T unwraps it:
// the converted value, kNotOfType, or an exception thrown.
type ElementConverter<T> = (value: unknown) => T | typeof kNotOfType;

// A step that gives no element.
const kNone: unique symbol = SymbolCtor('none');

// The records below are internal and null-prototype, so that a Worker's
// Object.prototype can't reach their members.

// An iterator as Generator::State holds it.
class IteratorRecord {
  declare readonly iterator: object;
  declare readonly next: Function | undefined;
  declare readonly throwMethod: Function | undefined;
  declare readonly returnMethod: Function | undefined;
  // A `return` that is neither null, undefined nor a function, which throws
  // only when return_() runs.
  declare readonly returnNotCallable: boolean;
  declare done: boolean;
  constructor(
    iterator: object,
    next: Function | undefined,
    throwMethod: Function | undefined,
    returnMethod: Function | undefined,
    returnNotCallable: boolean
  ) {
    this.iterator = iterator;
    this.next = next;
    this.throwMethod = throwMethod;
    this.returnMethod = returnMethod;
    this.returnNotCallable = returnNotCallable;
    this.done = false;
  }
}
nullPrototypeRecord(IteratorRecord);

class Conversion<T> {
  declare readonly convert: ElementConverter<T>;
  // The name C++ JSG gives T in its "not of type" error.
  declare readonly elementType: string;
  // The function whose call the TypeErrors this module raises start their
  // stacks after, or undefined to keep the whole stack.
  declare readonly caller: Function | undefined;
  constructor(
    convert: ElementConverter<T>,
    elementType: string,
    caller: Function | undefined
  ) {
    this.convert = convert;
    this.elementType = elementType;
    this.caller = caller;
  }
}
nullPrototypeRecord(Conversion);

class Step<T> {
  declare readonly done: boolean;
  declare readonly element: T | typeof kNone;
  constructor(done: boolean, element: T | typeof kNone) {
    this.done = done;
    this.element = element;
  }
}
nullPrototypeRecord(Step);

// The descriptor each element is defined with, made once; its `value` is set
// just before each ObjectDefineProperty() call, which runs no user code, and
// cleared after, so that it holds no element.
const kElementDescriptor: {
  __proto__: object;
  value: unknown;
  writable: true;
  enumerable: true;
  configurable: true;
} = {
  __proto__: kNullProtoObject,
  value: undefined,
  writable: true,
  enumerable: true,
  configurable: true,
};

// A TypeError with `message`, whose stack starts after `conversion.caller`.
function typeError<T>(conversion: Conversion<T>, message: string): TypeError {
  const error = new TypeErrorCtor(message);
  if (conversion.caller !== undefined) {
    ErrorCaptureStackTrace(error, conversion.caller);
  }
  return error;
}

// SequenceWrapper::tryUnwrap(): `value` converted to an array, or kNotOfType
// if it is not a sequence. A primitive string is not one, though it is
// iterable; anything else is one if it is an object whose @@iterator is a
// function that returns an object. Each element is converted as the iterator
// yields it, by `convert`, called with no `this`. The array is built with
// defineProperty, since an assignment could reach a setter on
// Array.prototype, so a caller reads it by index. The TypeErrors this module
// raises start their stacks after `caller`, the public function converting
// its argument, as a native method's do, when it is given.
function tryConvertSequence<T>(
  value: unknown,
  convert: ElementConverter<T>,
  elementType: string,
  caller?: Function
): T[] | typeof kNotOfType {
  if (!isObject(value)) return kNotOfType;
  const method = (value as Record<symbol, unknown>)[SymbolIterator];
  if (typeof method !== 'function') return kNotOfType;
  const object: unknown = FunctionPrototypeCall(method, value);
  if (!isObject(object)) return kNotOfType;

  const conversion = new Conversion(convert, elementType, caller);
  const iterator = iteratorOf(object);
  const elements: T[] = [];
  let count = 0;
  for (;;) {
    const element = next(conversion, iterator);
    if (element === kNone) {
      // What return_() gives is dropped.
      return_(conversion, iterator);
      return elements;
    }
    kElementDescriptor.value = element;
    ObjectDefineProperty(elements, count++, kElementDescriptor);
    kElementDescriptor.value = undefined;
  }
}

// Generator::State: reads `next`, `throw`, then `return`, once each. A method
// that is not a function is absent, but for a `return` that is neither null
// nor undefined.
function iteratorOf(object: object): IteratorRecord {
  const record = object as Record<string, unknown>;
  const next = record['next'];
  const throwMethod = record['throw'];
  const returnMethod = record['return'];
  const returnAbsent = returnMethod === undefined || returnMethod === null;
  return new IteratorRecord(
    object,
    typeof next === 'function' ? next : undefined,
    typeof throwMethod === 'function' ? throwMethod : undefined,
    typeof returnMethod === 'function' ? returnMethod : undefined,
    !returnAbsent && typeof returnMethod !== 'function'
  );
}

// GeneratorNext's tryUnwrap(), on what a method of the iterator returned:
// reads `done`, then `value`. The value of a step that is done may be absent
// or not of the element type, and then gives no element; that of a step that
// is not done must be of the element type.
function stepOf<T>(conversion: Conversion<T>, result: unknown): Step<T> {
  if (!isObject(result)) {
    throw typeError(
      conversion,
      "Callback returned incorrect type; expected 'GeneratorNext'"
    );
  }
  const record = result as Record<string, unknown>;
  const done = !!record['done'];
  const value = record['value'];
  // A local, so that the converter is called with no `this`.
  const convert = conversion.convert;
  if (done) {
    if (value === undefined) return new Step<T>(done, kNone);
    const element = convert(value);
    return new Step(done, element === kNotOfType ? kNone : element);
  }
  const element = convert(value);
  if (element === kNotOfType) {
    throw typeError(
      conversion,
      'Incorrect type: the provided value is not of type ' +
        `'${conversion.elementType}'.`
    );
  }
  return new Step(done, element);
}

// Generator::next(): the next element, or kNone once there is none.
function next<T>(
  conversion: Conversion<T>,
  it: IteratorRecord
): T | typeof kNone {
  if (it.done || it.next === undefined) return kNone;
  try {
    const step = stepOf(
      conversion,
      FunctionPrototypeCall(it.next, it.iterator)
    );
    if (step.done) it.done = true;
    return step.element;
  } catch (exception) {
    return throw_(conversion, it, exception);
  }
}

// Generator::return_(), with no value.
function return_<T>(
  conversion: Conversion<T>,
  it: IteratorRecord
): T | typeof kNone {
  if (it.done) return kNone;
  if (it.returnNotCallable) {
    throw typeError(conversion, "Property 'return' is not a function");
  }
  if (it.returnMethod !== undefined) {
    try {
      const step = stepOf(
        conversion,
        FunctionPrototypeCall(it.returnMethod, it.iterator, undefined)
      );
      if (step.done) it.done = true;
      return step.element;
    } catch (exception) {
      return throw_(conversion, it, exception);
    }
  }
  it.done = true;
  return kNone;
}

// Generator::throw_(): passes `exception` to the iterator's `throw`, whose
// step goes on as next()'s would, and otherwise throws it, or what `throw`
// threw, ending the iteration.
function throw_<T>(
  conversion: Conversion<T>,
  it: IteratorRecord,
  exception: unknown
): T | typeof kNone {
  if (it.done) throw exception;
  if (it.throwMethod !== undefined) {
    try {
      const step = stepOf(
        conversion,
        FunctionPrototypeCall(it.throwMethod, it.iterator, exception)
      );
      if (step.done) it.done = true;
      return step.element;
    } catch (thrown) {
      exception = thrown;
    }
  }
  it.done = true;
  throw exception;
}

export type JsgSequenceHelpers = {
  kNotOfType: typeof kNotOfType;
  tryConvertSequence: typeof tryConvertSequence;
};
export type { ElementConverter };

module.exports = { kNotOfType, tryConvertSequence };
