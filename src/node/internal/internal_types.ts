// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Adapted from Node.js. Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

import internal from 'node-internal:util';

import { kHandle } from 'node-internal:crypto_handle';

export function isCryptoKey(value: unknown): boolean {
  return value instanceof CryptoKey;
}

export function isKeyObject(_value: unknown): boolean {
  return _value != null && typeof _value === 'object' && kHandle in _value;
}

export const isAsyncFunction: typeof internal.isAsyncFunction = (value) =>
  internal.isAsyncFunction(value);
export const isGeneratorFunction: typeof internal.isGeneratorFunction = (
  value
) => internal.isGeneratorFunction(value);
export const isGeneratorObject: typeof internal.isGeneratorObject = (value) =>
  internal.isGeneratorObject(value);
export const isAnyArrayBuffer: typeof internal.isAnyArrayBuffer = (value) =>
  internal.isAnyArrayBuffer(value);
export const isArrayBuffer: typeof internal.isArrayBuffer = (value) =>
  internal.isArrayBuffer(value);
export const isArgumentsObject: typeof internal.isArgumentsObject = (value) =>
  internal.isArgumentsObject(value);
export const isBoxedPrimitive: typeof internal.isBoxedPrimitive = (value) =>
  internal.isBoxedPrimitive(value);
export const isDataView: typeof internal.isDataView = (value) =>
  internal.isDataView(value);
export const isExternal: typeof internal.isExternal = (value) =>
  internal.isExternal(value);
export const isMap: typeof internal.isMap = (value) => internal.isMap(value);
export const isMapIterator: typeof internal.isMapIterator = (value) =>
  internal.isMapIterator(value);
export const isModuleNamespaceObject: typeof internal.isModuleNamespaceObject =
  (value) => internal.isModuleNamespaceObject(value);
export const isNativeError: typeof internal.isNativeError = (value) =>
  internal.isNativeError(value);
export const isPromise: typeof internal.isPromise = (value) =>
  internal.isPromise(value);
export const isProxy: typeof internal.isProxy = (value) =>
  internal.isProxy(value);
export const isSet: typeof internal.isSet = (value) => internal.isSet(value);
export const isSetIterator: typeof internal.isSetIterator = (value) =>
  internal.isSetIterator(value);
export const isSharedArrayBuffer: typeof internal.isSharedArrayBuffer = (
  value
) => internal.isSharedArrayBuffer(value);
export const isWeakMap: typeof internal.isWeakMap = (value) =>
  internal.isWeakMap(value);
export const isWeakSet: typeof internal.isWeakSet = (value) =>
  internal.isWeakSet(value);
export const isRegExp: typeof internal.isRegExp = (value) =>
  internal.isRegExp(value);
export const isDate: typeof internal.isDate = (value) => internal.isDate(value);
export const isStringObject: typeof internal.isStringObject = (value) =>
  internal.isStringObject(value);
export const isSymbolObject: typeof internal.isSymbolObject = (value) =>
  internal.isSymbolObject(value);
export const isNumberObject: typeof internal.isNumberObject = (value) =>
  internal.isNumberObject(value);
export const isBooleanObject: typeof internal.isBooleanObject = (value) =>
  internal.isBooleanObject(value);
export const isBigIntObject: typeof internal.isBigIntObject = (value) =>
  internal.isBigIntObject(value);
export const isArrayBufferView: typeof internal.isArrayBufferView = (value) =>
  internal.isArrayBufferView(value);
export const isBigInt64Array: typeof internal.isBigInt64Array = (value) =>
  internal.isBigInt64Array(value);
export const isBigUint64Array: typeof internal.isBigUint64Array = (value) =>
  internal.isBigUint64Array(value);
export const isFloat16Array: typeof internal.isFloat16Array = (value) =>
  internal.isFloat16Array(value);
export const isFloat32Array: typeof internal.isFloat32Array = (value) =>
  internal.isFloat32Array(value);
export const isFloat64Array: typeof internal.isFloat64Array = (value) =>
  internal.isFloat64Array(value);
export const isInt8Array: typeof internal.isInt8Array = (value) =>
  internal.isInt8Array(value);
export const isInt16Array: typeof internal.isInt16Array = (value) =>
  internal.isInt16Array(value);
export const isInt32Array: typeof internal.isInt32Array = (value) =>
  internal.isInt32Array(value);
export const isTypedArray: typeof internal.isTypedArray = (value) =>
  internal.isTypedArray(value);
export const isUint8Array: typeof internal.isUint8Array = (value) =>
  internal.isUint8Array(value);
export const isUint8ClampedArray: typeof internal.isUint8ClampedArray = (
  value
) => internal.isUint8ClampedArray(value);
export const isUint16Array: typeof internal.isUint16Array = (value) =>
  internal.isUint16Array(value);
export const isUint32Array: typeof internal.isUint32Array = (value) =>
  internal.isUint32Array(value);

export default {
  isCryptoKey,
  isKeyObject,

  isAsyncFunction,
  isGeneratorFunction,
  isGeneratorObject,
  isAnyArrayBuffer,
  isArrayBuffer,
  isArgumentsObject,
  isBoxedPrimitive,
  isDataView,
  isMap,
  isMapIterator,
  isModuleNamespaceObject,
  isNativeError,
  isPromise,
  isProxy,
  isSet,
  isSetIterator,
  isSharedArrayBuffer,
  isWeakMap,
  isWeakSet,
  isRegExp,
  isDate,
  isStringObject,
  isSymbolObject,
  isNumberObject,
  isBooleanObject,
  isBigIntObject,
  isArrayBufferView,
  isBigInt64Array,
  isBigUint64Array,
  isFloat16Array,
  isFloat32Array,
  isFloat64Array,
  isInt8Array,
  isInt16Array,
  isInt32Array,
  isTypedArray,
  isUint8Array,
  isUint8ClampedArray,
  isUint16Array,
  isUint32Array,
  isExternal,
};
