// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import perfHooks from 'node:perf_hooks';

export const Performance = perfHooks.Performance;
export const PerformanceEntry = perfHooks.PerformanceEntry;
export const PerformanceMeasure = perfHooks.PerformanceMeasure;
export const PerformanceMark = perfHooks.PerformanceMark;
export const PerformanceObserver = perfHooks.PerformanceObserver;
export const PerformanceObserverEntryList =
  perfHooks.PerformanceObserverEntryList;
export const PerformanceResourceTiming = perfHooks.PerformanceResourceTiming;

export const kResourceTypeInspect: unique symbol;

// MIME types for internal_mime.ts. `params` holds `paramCount` names and values:
// the name of parameter `i` at index `2 * i`, its value next.
export function parseMimeType(input: string): string[] | undefined;
export function serializeMimeType(
  type: string,
  subtype: string,
  params: Record<number, string>,
  paramCount: number
): string;
export function serializeMimeParams(
  params: Record<number, string>,
  paramCount: number
): string;
export function isMimeToken(s: string): boolean;
export function isMimeParamValue(s: string): boolean;

export const ALL_PROPERTIES: 0;
export const ONLY_ENUMERABLE: 1;
export function getOwnNonIndexProperties(
  value: unknown,
  filter: typeof ALL_PROPERTIES | typeof ONLY_ENUMERABLE
): PropertyKey[];

export const kPending: 0;
export const kFulfilled: 1;
export const kRejected: 2;
export interface PromiseDetails {
  state: typeof kPending | typeof kFulfilled | typeof kRejected;
  result: unknown;
}
export function getPromiseDetails(value: unknown): PromiseDetails | undefined;

export interface ProxyDetails {
  target: unknown;
  handler: unknown;
}
export function getProxyDetails(value: unknown): ProxyDetails | undefined;

export interface PreviewedEntries {
  entries: unknown[];
  isKeyValue: boolean;
}
export function previewEntries(value: unknown): PreviewedEntries | undefined;

export function getConstructorName(value: unknown): string;

export function isStringOneByteRepresentation(content: string): boolean;

// Makes serializing `value` throw DataCloneError.
export function markUncloneable(value: object): void;
// The per-isolate bootstrap's runtime-class and serialization helpers
// (src/per_isolate/runtime-class.ts and serialization.ts).
export const runtimeClass: {
  readonly kIllegalInvocation: string;
  markAsRuntimeClass: (proto: object, name: string) => void;
  removeToStringTagUnlessFlagged: (proto: object) => void;
};
export const serialization: {
  markUncloneable: (instance: object) => void;
};

export function isArrayBufferView(value: unknown): value is ArrayBufferView;
export function isArgumentsObject(value: unknown): value is IArguments;
export function isArrayBuffer(value: unknown): value is ArrayBuffer;
/* eslint-disable-next-line @typescript-eslint/no-unsafe-function-type */
export function isAsyncFunction(value: unknown): value is Function;
export function isBigInt64Array(value: unknown): value is BigInt64Array;
export function isBigIntObject(value: unknown): value is bigint;
export function isBigUint64Array(value: unknown): value is BigUint64Array;
export function isBooleanObject(value: unknown): value is boolean;
export function isDataView(value: unknown): value is DataView;
export function isDate(value: unknown): value is Date;
export function isExternal(value: unknown): boolean;
export function isFloat16Array(value: unknown): value is Float16Array;
export function isFloat32Array(value: unknown): value is Float32Array;
export function isFloat64Array(value: unknown): value is Float64Array;
export function isGeneratorFunction(value: unknown): value is GeneratorFunction;
export function isGeneratorObject(value: unknown): value is Generator;
export function isInt8Array(value: unknown): value is Int8Array;
export function isInt16Array(value: unknown): value is Int16Array;
export function isInt32Array(value: unknown): value is Int32Array;
export function isMap(value: unknown): value is Map<unknown, unknown>;
export function isMapIterator(
  value: unknown
): value is IterableIterator<unknown>;
export function isModuleNamespaceObject(value: unknown): boolean;
export function isNativeError(value: unknown): value is Error;
export function isNumberObject(value: unknown): value is number;
export function isPromise(value: unknown): value is Promise<unknown>;
export function isProxy(value: unknown): boolean;
export function isRegExp(value: unknown): value is RegExp;
export function isSet(value: unknown): value is Set<unknown>;
export function isSetIterator(
  value: unknown
): value is IterableIterator<unknown>;
export function isSharedArrayBuffer(value: unknown): value is SharedArrayBuffer;
export function isStringObject(value: unknown): value is string;
export function isSymbolObject(value: unknown): value is symbol;
export function isTypedArray(value: unknown): value is NodeJS.TypedArray;
export function isUint8Array(value: unknown): value is Uint8Array;
export function isUint8ClampedArray(value: unknown): value is Uint8ClampedArray;
export function isUint16Array(value: unknown): value is Uint16Array;
export function isUint32Array(value: unknown): value is Uint32Array;
export function isWeakMap(value: unknown): value is WeakMap<unknown, unknown>;
export function isWeakSet(value: unknown): value is WeakSet<unknown>;
export function isAnyArrayBuffer(
  value: unknown
): value is ArrayBuffer | SharedArrayBuffer;
export function isBoxedPrimitive(
  value: unknown
): value is number | string | boolean | bigint | symbol;
export function getCallSites(frames?: number): Record<string, string>[];
