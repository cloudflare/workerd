// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// Copyright Joyent and Node contributors. All rights reserved. MIT license.

import {
  default as zlibUtil,
  type ZlibOptions,
  type BrotliOptions,
  type ZstdOptions,
} from 'node-internal:zlib';
import { Buffer } from 'node-internal:internal_buffer';
import { constants } from 'node-internal:internal_zlib_constants';
import { validateUint32 } from 'node-internal:validators';
import { ERR_INVALID_ARG_TYPE } from 'node-internal:internal_errors';
import { isAnyArrayBuffer } from 'node-internal:internal_types';
import { emitWarning } from 'node-internal:internal_process';
import {
  Zlib,
  Brotli,
  Zstd,
  zstdInitCParamsArray,
  zstdInitDParamsArray,
  kMaxZstdCParam,
  kMaxZstdDParam,
  type ZlibBase,
} from 'node-internal:internal_zlib_base';

type ZlibResult = Buffer | { buffer: Buffer; engine: ZlibBase };
type CompressCallback = (err: Error | null, result?: ZlibResult) => void;

const {
  DEFLATE,
  DEFLATERAW,
  INFLATE,
  INFLATERAW,
  GUNZIP,
  GZIP,
  UNZIP,
  BROTLI_DECODE,
  BROTLI_ENCODE,
  ZSTD_ENCODE,
  ZSTD_DECODE,
} = constants;

const enableNodejsProcessV2 =
  !!Cloudflare.compatibilityFlags['enable_nodejs_process_v2'];

// Node encodes string input with Buffer.from(data, 'utf8'), which writes a
// lone surrogate as U+FFFD. Without the flag the string goes to C++ as is,
// which writes it as the surrogate's three bytes (WTF-8).
const utf8StringInput =
  !!Cloudflare.compatibilityFlags['zlib_string_utf8_standard'];

function toInput(data: ArrayBufferView | string): ArrayBufferView | string {
  return utf8StringInput && typeof data === 'string'
    ? Buffer.from(data, 'utf8')
    : data;
}

const ZlibMode = {
  DEFLATE: 1,
  INFLATE: 2,
  GZIP: 3,
  GUNZIP: 4,
  DEFLATERAW: 5,
  INFLATERAW: 6,
  UNZIP: 7,
};

export function crc32(
  data: ArrayBufferView | string,
  value: number = 0
): number {
  validateUint32(value, 'value');
  return zlibUtil.crc32(toInput(data), value);
}

function validateInput(
  data: ArrayBufferView | string
): ArrayBufferView | string {
  if (
    typeof data !== 'string' &&
    !ArrayBuffer.isView(data) &&
    !isAnyArrayBuffer(data)
  ) {
    throw new ERR_INVALID_ARG_TYPE(
      'buffer',
      ['string', 'Buffer', 'TypedArray', 'DataView', 'ArrayBuffer'],
      data
    );
  }
  return toInput(data);
}

function processChunk(
  engine: ZlibBase,
  data: ArrayBufferView | string
): ZlibResult {
  return {
    engine,
    // TODO(soon): What is the proper way to deal with ArrayBufferView to Buffer typing issues?
    buffer: engine._processChunk(
      typeof data === 'string' ? Buffer.from(data) : (data as Buffer),
      engine._finishFlushFlag
    ),
  };
}

function zlibSyncImpl(
  data: ArrayBufferView | string,
  options: ZlibOptions | null | undefined,
  mode: (typeof ZlibMode)[keyof typeof ZlibMode]
): ZlibResult {
  data = validateInput(data);
  options ??= {};
  if (!options.info) {
    // Fast path, where we send the data directly to C++
    return Buffer.from(zlibUtil.zlibSync(data, options, mode));
  }

  // Else, use the Engine class in sync mode
  // eslint-disable-next-line @typescript-eslint/no-non-null-assertion
  return processChunk(new CLASS_BY_MODE[mode]!(options), data);
}

export function inflateSync(
  data: ArrayBufferView | string,
  options?: ZlibOptions | null
): ZlibResult {
  return zlibSyncImpl(data, options, INFLATE);
}

export function deflateSync(
  data: ArrayBufferView | string,
  options?: ZlibOptions | null
): ZlibResult {
  return zlibSyncImpl(data, options, DEFLATE);
}

export function gunzipSync(
  data: ArrayBufferView | string,
  options?: ZlibOptions | null
): ZlibResult {
  return zlibSyncImpl(data, options, GUNZIP);
}

export function gzipSync(
  data: ArrayBufferView | string,
  options?: ZlibOptions | null
): ZlibResult {
  return zlibSyncImpl(data, options, GZIP);
}

export function inflateRawSync(
  data: ArrayBufferView | string,
  options?: ZlibOptions | null
): ZlibResult {
  return zlibSyncImpl(data, options, INFLATERAW);
}

export function deflateRawSync(
  data: ArrayBufferView | string,
  options?: ZlibOptions | null
): ZlibResult {
  return zlibSyncImpl(data, options, DEFLATERAW);
}

export function unzipSync(
  data: ArrayBufferView | string,
  options?: ZlibOptions | null
): ZlibResult {
  return zlibSyncImpl(data, options, UNZIP);
}

export function brotliDecompressSync(
  data: ArrayBufferView | string,
  options?: BrotliOptions | null
): ZlibResult {
  data = validateInput(data);
  options ??= {};
  if (!options.info) {
    // Fast path, where we send the data directly to C++
    return Buffer.from(zlibUtil.brotliDecompressSync(data, options));
  }

  // Else, use the Engine class in sync mode
  return processChunk(new BrotliDecompress(options), data);
}

export function brotliCompressSync(
  data: ArrayBufferView | string,
  options?: BrotliOptions | null
): ZlibResult {
  data = validateInput(data);
  options ??= {};
  if (!options.info) {
    // Fast path, where we send the data directly to C++
    return Buffer.from(zlibUtil.brotliCompressSync(data, options));
  }

  // Else, use the Engine class in sync mode
  return processChunk(new BrotliCompress(options), data);
}

function normalizeArgs(
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): [ZlibOptions, CompressCallback] {
  if (typeof options === 'function') {
    return [{}, options];
  } else if (typeof callback === 'function') {
    return [options ?? {}, callback];
  }

  throw new ERR_INVALID_ARG_TYPE('callback', 'Function', callback);
}

function processChunkCaptureError(
  engine: ZlibBase,
  data: ArrayBufferView | string,
  cb: CompressCallback
): void {
  try {
    const res = processChunk(engine, data);
    queueMicrotask(() => {
      cb(null, res);
    });
  } catch (err: unknown) {
    if (err instanceof Error) {
      queueMicrotask(() => {
        cb(err);
      });
      return;
    }

    const unreachable = new Error('Unreachable');
    unreachable.cause = err;
    throw unreachable;
  }
}

function zlibImpl(
  mode: (typeof ZlibMode)[keyof typeof ZlibMode],
  data: ArrayBufferView | string,
  optionsOrCallback: ZlibOptions | CompressCallback | null | undefined,
  callbackOrUndefined?: CompressCallback
): void {
  const [options, callback] = normalizeArgs(
    optionsOrCallback,
    callbackOrUndefined
  );
  data = validateInput(data);

  if (!options.info) {
    // Fast path
    zlibUtil.zlib(data, options, mode, (res) => {
      queueMicrotask(() => {
        if (res instanceof Error) {
          callback(res);
        } else {
          callback(null, Buffer.from(res));
        }
      });
    });

    return;
  }

  // eslint-disable-next-line @typescript-eslint/no-non-null-assertion
  processChunkCaptureError(new CLASS_BY_MODE[mode]!(options), data, callback);
}

export function inflate(
  data: ArrayBufferView | string,
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): void {
  zlibImpl(INFLATE, data, options, callback);
}

export function unzip(
  data: ArrayBufferView | string,
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): void {
  zlibImpl(UNZIP, data, options, callback);
}

export function inflateRaw(
  data: ArrayBufferView | string,
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): void {
  zlibImpl(INFLATERAW, data, options, callback);
}

export function gunzip(
  data: ArrayBufferView | string,
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): void {
  zlibImpl(GUNZIP, data, options, callback);
}

export function deflate(
  data: ArrayBufferView | string,
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): void {
  zlibImpl(DEFLATE, data, options, callback);
}

export function deflateRaw(
  data: ArrayBufferView | string,
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): void {
  zlibImpl(DEFLATERAW, data, options, callback);
}

export function gzip(
  data: ArrayBufferView | string,
  options: ZlibOptions | CompressCallback | null | undefined,
  callback?: CompressCallback
): void {
  zlibImpl(GZIP, data, options, callback);
}

export function brotliDecompress(
  data: ArrayBufferView | string,
  optionsOrCallback: BrotliOptions | CompressCallback | null | undefined,
  callbackOrUndefined?: CompressCallback
): void {
  const [options, callback] = normalizeArgs(
    optionsOrCallback,
    callbackOrUndefined
  );
  data = validateInput(data);

  if (!options.info) {
    // Fast path
    zlibUtil.brotliDecompress(data, options, (res) => {
      queueMicrotask(() => {
        if (res instanceof Error) {
          callback(res);
        } else {
          callback(null, Buffer.from(res));
        }
      });
    });

    return;
  }

  processChunkCaptureError(new BrotliDecompress(options), data, callback);
}

export function brotliCompress(
  data: ArrayBufferView | string,
  optionsOrCallback: BrotliOptions | CompressCallback | null | undefined,
  callbackOrUndefined?: CompressCallback
): void {
  const [options, callback] = normalizeArgs(
    optionsOrCallback,
    callbackOrUndefined
  );
  data = validateInput(data);

  if (!options.info) {
    // Fast path
    zlibUtil.brotliCompress(data, options, (res) => {
      queueMicrotask(() => {
        if (res instanceof Error) {
          callback(res);
        } else {
          callback(null, Buffer.from(res));
        }
      });
    });

    return;
  }

  processChunkCaptureError(new BrotliCompress(options), data, callback);
}

export function zstdDecompressSync(
  data: ArrayBufferView | string,
  options?: ZstdOptions | null
): ZlibResult {
  data = validateInput(data);
  options ??= {};
  if (!options.info) {
    // Fast path, where we send the data directly to C++
    return Buffer.from(zlibUtil.zstdDecompressSync(data, options));
  }

  // Else, use the Engine class in sync mode
  return processChunk(new ZstdDecompress(options), data);
}

export function zstdCompressSync(
  data: ArrayBufferView | string,
  options?: ZstdOptions | null
): ZlibResult {
  data = validateInput(data);
  options ??= {};
  if (!options.info) {
    // Fast path, where we send the data directly to C++
    return Buffer.from(zlibUtil.zstdCompressSync(data, options));
  }

  // Else, use the Engine class in sync mode
  return processChunk(new ZstdCompress(options), data);
}

export function zstdDecompress(
  data: ArrayBufferView | string,
  optionsOrCallback: ZstdOptions | CompressCallback | null | undefined,
  callbackOrUndefined?: CompressCallback
): void {
  const [options, callback] = normalizeArgs(
    optionsOrCallback,
    callbackOrUndefined
  );
  data = validateInput(data);

  if (!options.info) {
    // Fast path
    zlibUtil.zstdDecompress(data, options, (res) => {
      queueMicrotask(() => {
        if (res instanceof Error) {
          callback(res);
        } else {
          callback(null, Buffer.from(res));
        }
      });
    });

    return;
  }

  processChunkCaptureError(new ZstdDecompress(options), data, callback);
}

export function zstdCompress(
  data: ArrayBufferView | string,
  optionsOrCallback: ZstdOptions | CompressCallback | null | undefined,
  callbackOrUndefined?: CompressCallback
): void {
  const [options, callback] = normalizeArgs(
    optionsOrCallback,
    callbackOrUndefined
  );
  data = validateInput(data);

  if (!options.info) {
    // Fast path
    zlibUtil.zstdCompress(data, options, (res) => {
      queueMicrotask(() => {
        if (res instanceof Error) {
          callback(res);
        } else {
          callback(null, Buffer.from(res));
        }
      });
    });

    return;
  }

  processChunkCaptureError(new ZstdCompress(options), data, callback);
}
// Node.js deprecated calling these constructors without `new` (DEP0184),
// and warns once the first time it happens.
let warnedInstantiation = false;
function warnInstantiation(name: string): void {
  if (warnedInstantiation || !enableNodejsProcessV2) return;
  warnedInstantiation = true;
  emitWarning(
    `Instantiating ${name} without the 'new' keyword has been deprecated.`,
    'DeprecationWarning',
    'DEP0184'
  );
}

// The zlib and Brotli classes are function constructors, as in Node.js, so
// they can be called without `new` and can initialize an object made by a
// constructor that inherits from them. The zstd classes are ES classes, as
// they are in Node.js.

// @ts-expect-error TS2323 Cannot redeclare.
export declare class Gzip extends Zlib {
  constructor(options?: ZlibOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function Gzip(this: Gzip, options?: ZlibOptions): Gzip {
  if (!(this instanceof Gzip)) {
    warnInstantiation('Gzip');
    return new Gzip(options);
  }
  Reflect.apply(Zlib, this, [options, GZIP]);
  return this;
}
Object.setPrototypeOf(Gzip.prototype, Zlib.prototype);
Object.setPrototypeOf(Gzip, Zlib);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class Gunzip extends Zlib {
  constructor(options?: ZlibOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function Gunzip(this: Gunzip, options?: ZlibOptions): Gunzip {
  if (!(this instanceof Gunzip)) {
    warnInstantiation('Gunzip');
    return new Gunzip(options);
  }
  Reflect.apply(Zlib, this, [options, GUNZIP]);
  return this;
}
Object.setPrototypeOf(Gunzip.prototype, Zlib.prototype);
Object.setPrototypeOf(Gunzip, Zlib);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class Deflate extends Zlib {
  constructor(options?: ZlibOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function Deflate(this: Deflate, options?: ZlibOptions): Deflate {
  if (!(this instanceof Deflate)) {
    warnInstantiation('Deflate');
    return new Deflate(options);
  }
  Reflect.apply(Zlib, this, [options, DEFLATE]);
  return this;
}
Object.setPrototypeOf(Deflate.prototype, Zlib.prototype);
Object.setPrototypeOf(Deflate, Zlib);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class DeflateRaw extends Zlib {
  constructor(options?: ZlibOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function DeflateRaw(
  this: DeflateRaw,
  options?: ZlibOptions
): DeflateRaw {
  if (options?.windowBits === 8) {
    options.windowBits = 9;
  }
  if (!(this instanceof DeflateRaw)) {
    warnInstantiation('DeflateRaw');
    return new DeflateRaw(options);
  }
  Reflect.apply(Zlib, this, [options, DEFLATERAW]);
  return this;
}
Object.setPrototypeOf(DeflateRaw.prototype, Zlib.prototype);
Object.setPrototypeOf(DeflateRaw, Zlib);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class Inflate extends Zlib {
  constructor(options?: ZlibOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function Inflate(this: Inflate, options?: ZlibOptions): Inflate {
  if (!(this instanceof Inflate)) {
    warnInstantiation('Inflate');
    return new Inflate(options);
  }
  Reflect.apply(Zlib, this, [options, INFLATE]);
  return this;
}
Object.setPrototypeOf(Inflate.prototype, Zlib.prototype);
Object.setPrototypeOf(Inflate, Zlib);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class InflateRaw extends Zlib {
  constructor(options?: ZlibOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function InflateRaw(
  this: InflateRaw,
  options?: ZlibOptions
): InflateRaw {
  if (!(this instanceof InflateRaw)) {
    warnInstantiation('InflateRaw');
    return new InflateRaw(options);
  }
  Reflect.apply(Zlib, this, [options, INFLATERAW]);
  return this;
}
Object.setPrototypeOf(InflateRaw.prototype, Zlib.prototype);
Object.setPrototypeOf(InflateRaw, Zlib);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class Unzip extends Zlib {
  constructor(options?: ZlibOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function Unzip(this: Unzip, options?: ZlibOptions): Unzip {
  if (!(this instanceof Unzip)) {
    warnInstantiation('Unzip');
    return new Unzip(options);
  }
  Reflect.apply(Zlib, this, [options, UNZIP]);
  return this;
}
Object.setPrototypeOf(Unzip.prototype, Zlib.prototype);
Object.setPrototypeOf(Unzip, Zlib);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class BrotliCompress extends Brotli {
  constructor(options?: BrotliOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function BrotliCompress(
  this: BrotliCompress,
  options?: BrotliOptions
): BrotliCompress {
  if (!(this instanceof BrotliCompress)) {
    warnInstantiation('BrotliCompress');
    return new BrotliCompress(options);
  }
  Reflect.apply(Brotli, this, [options, BROTLI_ENCODE]);
  return this;
}
Object.setPrototypeOf(BrotliCompress.prototype, Brotli.prototype);
Object.setPrototypeOf(BrotliCompress, Brotli);

// @ts-expect-error TS2323 Cannot redeclare.
export declare class BrotliDecompress extends Brotli {
  constructor(options?: BrotliOptions);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function BrotliDecompress(
  this: BrotliDecompress,
  options?: BrotliOptions
): BrotliDecompress {
  if (!(this instanceof BrotliDecompress)) {
    warnInstantiation('BrotliDecompress');
    return new BrotliDecompress(options);
  }
  Reflect.apply(Brotli, this, [options, BROTLI_DECODE]);
  return this;
}
Object.setPrototypeOf(BrotliDecompress.prototype, Brotli.prototype);
Object.setPrototypeOf(BrotliDecompress, Brotli);

export class ZstdCompress extends Zstd {
  constructor(options: ZstdOptions) {
    super(options, ZSTD_ENCODE, zstdInitCParamsArray, kMaxZstdCParam);
  }
}

export class ZstdDecompress extends Zstd {
  constructor(options: ZstdOptions) {
    super(options, ZSTD_DECODE, zstdInitDParamsArray, kMaxZstdDParam);
  }
}

const CLASS_BY_MODE: Record<
  (typeof ZlibMode)[keyof typeof ZlibMode],
  | typeof Deflate
  | typeof Inflate
  | typeof InflateRaw
  | typeof Unzip
  | typeof BrotliCompress
  | typeof BrotliDecompress
> = {
  [ZlibMode.DEFLATE]: Deflate,
  [ZlibMode.INFLATE]: Inflate,
  [ZlibMode.DEFLATERAW]: DeflateRaw,
  [ZlibMode.INFLATERAW]: InflateRaw,
  [ZlibMode.GZIP]: Gzip,
  [ZlibMode.GUNZIP]: Gunzip,
  [ZlibMode.UNZIP]: Unzip,
};

export function createGzip(options: ZlibOptions): Gzip {
  return new Gzip(options);
}

export function createGunzip(options: ZlibOptions): Gunzip {
  return new Gunzip(options);
}

export function createDeflate(options: ZlibOptions): Deflate {
  return new Deflate(options);
}

export function createDeflateRaw(options: ZlibOptions): DeflateRaw {
  return new DeflateRaw(options);
}

export function createInflate(options: ZlibOptions): Inflate {
  return new Inflate(options);
}

export function createInflateRaw(options: ZlibOptions): InflateRaw {
  return new InflateRaw(options);
}

export function createUnzip(options: ZlibOptions): Unzip {
  return new Unzip(options);
}

export function createBrotliCompress(options: BrotliOptions): BrotliCompress {
  return new BrotliCompress(options);
}

export function createBrotliDecompress(
  options: BrotliOptions
): BrotliDecompress {
  return new BrotliDecompress(options);
}

export function createZstdCompress(options: ZstdOptions): ZstdCompress {
  return new ZstdCompress(options);
}

export function createZstdDecompress(options: ZstdOptions): ZstdDecompress {
  return new ZstdDecompress(options);
}
