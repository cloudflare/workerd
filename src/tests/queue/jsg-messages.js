// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The wording of the errors that C++ JSG, not queue.c++, gives for the
// binding: its type conversions, receiver checks and serializer. Users can
// see them, so the suite pins them verbatim, and a port of the binding gives
// the same messages. That includes the C++ struct names in "Cannot initialize
// ..." (SendResponse, SendMetadata, MessageSendRequest and the others), which
// a port reproduces although it has no such structs. They are gathered here
// so that a JSG-wide change of wording is one edit.

// A method called on anything but a binding.
export const ILLEGAL_INVOCATION =
  'Illegal invocation: function called with incorrect `this` reference. ' +
  'See https://developers.cloudflare.com/workers/observability/errors/' +
  '#illegal-invocation-errors for details.';

// The class called or constructed from JavaScript.
export const ILLEGAL_CONSTRUCTOR = 'Illegal constructor';

// structuredClone() of a resource that has no serializer.
export function notSerializable(type) {
  return (
    `Could not serialize object of type "${type}". This type does not ` +
    'support serialization.'
  );
}

// A number outside a C++ int's range.
export const OUT_OF_RANGE =
  'Value out of range. Must be between -2147483648 and 2147483647 (inclusive).';

// An argument of `method` that does not convert to `type`.
export function notOfType(method, parameter, type) {
  return (
    `Failed to execute '${method}' on 'WorkerQueue': parameter ` +
    `${parameter} is not of type '${type}'.`
  );
}

// null or undefined where the C++ struct `type` is expected.
export function nullStruct(type) {
  return (
    `Cannot initialize ${type} with required members from an undefined or ` +
    'null value.'
  );
}

// An element of a sequence that does not convert to the struct.
export const NOT_MESSAGE =
  "Incorrect type: the provided value is not of type 'MessageSendRequest'.";

// An iterator's next() that returns a non-object.
export const NOT_NEXT =
  "Callback returned incorrect type; expected 'GeneratorNext'";

// An iterator whose return is not callable, when it is called.
export const RETURN_NOT_CALLABLE = "Property 'return' is not a function";
