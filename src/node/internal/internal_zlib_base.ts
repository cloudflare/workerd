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
import { Buffer, kMaxLength } from 'node-internal:internal_buffer';
import {
  checkRangesOrGetDefault,
  checkFiniteNumber,
} from 'node-internal:validators';
import {
  ERR_OUT_OF_RANGE,
  ERR_BUFFER_TOO_LARGE,
  ERR_INVALID_ARG_TYPE,
  ERR_BROTLI_INVALID_PARAM,
  ERR_ZSTD_INVALID_PARAM,
  ERR_ZLIB_INITIALIZATION_FAILED,
  NodeError,
} from 'node-internal:internal_errors';
import { Transform, type DuplexOptions } from 'node-internal:streams_transform';
import { eos as finished } from 'node-internal:streams_end_of_stream';
import {
  isArrayBufferView,
  isAnyArrayBuffer,
} from 'node-internal:internal_types';
import { constants } from 'node-internal:internal_zlib_constants';
import { kNullProtoObject } from 'node-internal:internal_utils';

// Explicitly import `ok()` to avoid typescript error requiring every name in the call target to
// be annotated with an explicit type annotation.
import assert, { ok } from 'node-internal:internal_assert';

const {
  INFLATE,
  GUNZIP,
  GZIP,
  UNZIP,
  Z_DEFAULT_CHUNK,
  Z_DEFAULT_STRATEGY,
  Z_DEFAULT_MEMLEVEL,
  Z_DEFAULT_WINDOWBITS,
  Z_DEFAULT_COMPRESSION,
  Z_FIXED,
  Z_MAX_LEVEL,
  Z_MAX_MEMLEVEL,
  Z_MAX_WINDOWBITS,
  Z_MIN_LEVEL,
  Z_MIN_MEMLEVEL,
  Z_MIN_WINDOWBITS,
  Z_SYNC_FLUSH,
  Z_NO_FLUSH,
  Z_BLOCK,
  Z_MIN_CHUNK,
  Z_PARTIAL_FLUSH,
  Z_FULL_FLUSH,
  Z_FINISH,
  BROTLI_ENCODE,
  BROTLI_DECODE,
  BROTLI_OPERATION_PROCESS,
  BROTLI_OPERATION_EMIT_METADATA,
  BROTLI_OPERATION_FINISH,
  BROTLI_OPERATION_FLUSH,
  ZSTD_ENCODE,
  ZSTD_DECODE,
  ZSTD_e_continue,
  ZSTD_e_end,
  ZSTD_e_flush,
} = constants;

// This type contains all possible handler types.
type ZlibHandleType =
  | zlibUtil.ZlibStream
  | zlibUtil.BrotliEncoder
  | zlibUtil.BrotliDecoder
  | zlibUtil.ZstdEncoder
  | zlibUtil.ZstdDecoder;
export const owner_symbol = Symbol('owner');

const FLUSH_BOUND_IDX_NORMAL: number = 0;
const FLUSH_BOUND_IDX_BROTLI: number = 1;
const FLUSH_BOUND_IDX_ZSTD: number = 2;
const FLUSH_BOUND: [[number, number], [number, number], [number, number]] = [
  [Z_NO_FLUSH, Z_BLOCK],
  [BROTLI_OPERATION_PROCESS, BROTLI_OPERATION_EMIT_METADATA],
  [ZSTD_e_continue, ZSTD_e_end],
];

const kFlushFlag = Symbol('kFlushFlag');
const kError = Symbol('kError');

function processCallback(this: ZlibHandleType): void {
  // This callback's context (`this`) is the `_handle` (ZCtx) object. It is
  // important to null out the values once they are no longer needed since
  // `_handle` can stay in memory long after the buffer is needed.
  // eslint-disable-next-line @typescript-eslint/no-this-alias
  const handle = this;
  const self = this[owner_symbol];
  ok(self, 'Owner symbol should exist');
  const state = self._writeState;

  if (self.destroyed) {
    this.buffer = null;
    this.cb();
    return;
  }

  const availOutAfter = state[0] as number;
  const availInAfter = state[1] as number;

  const inDelta = handle.availInBefore - availInAfter;
  self.bytesWritten += inDelta;

  const have = handle.availOutBefore - availOutAfter;
  let streamBufferIsFull = false;
  if (have > 0) {
    const out = self._outBuffer.slice(self._outOffset, self._outOffset + have);
    self._outOffset += have;
    streamBufferIsFull = !self.push(out);
  } else {
    assert.strictEqual(have, 0, 'have should not go down');
  }

  /* eslint-disable-next-line @typescript-eslint/no-unnecessary-condition */
  if (self.destroyed) {
    this.cb();
    return;
  }

  // Exhausted the output buffer, or used all the input create a new one.
  if (availOutAfter === 0 || self._outOffset >= self._chunkSize) {
    handle.availOutBefore = self._chunkSize;
    self._outOffset = 0;
    self._outBuffer = Buffer.allocUnsafe(self._chunkSize);
  }

  if (availOutAfter === 0) {
    // Not actually done. Need to reprocess.
    // Also, update the availInBefore to the availInAfter value,
    // so that if we have to hit it a third (fourth, etc.) time,
    // it'll have the correct byte counts.
    handle.inOff += inDelta;
    handle.availInBefore = availInAfter;

    if (!streamBufferIsFull) {
      ok(this.buffer, 'Buffer should not have been null');
      this.write(
        handle.flushFlag,
        this.buffer, // in
        handle.inOff, // in_off
        handle.availInBefore, // in_len
        self._outBuffer, // out
        self._outOffset, // out_off
        self._chunkSize
      ); // out_len
    } else {
      // eslint-disable-next-line @typescript-eslint/unbound-method
      const oldRead = self._read;
      self._read = (n): void => {
        ok(this.buffer, 'Buffer should not have been null');
        self._read = oldRead;
        this.write(
          handle.flushFlag,
          this.buffer, // in
          handle.inOff, // in_off
          handle.availInBefore, // in_len
          self._outBuffer, // out
          self._outOffset, // out_off
          self._chunkSize // out_len
        );
        self._read(n);
      };
    }
    return;
  }

  if (availInAfter > 0) {
    // If we have more input that should be written, but we also have output
    // space available, that means that the compression library was not
    // interested in receiving more data, and in particular that the input
    // stream has ended early.
    // This applies to streams where we don't check data past the end of
    // what was consumed; that is, everything except Gunzip/Unzip.
    self.push(null);
  }

  // Finished with the chunk.
  this.buffer = null;
  this.cb();
}

// If a flush is scheduled while another flush is still pending, a way to figure
// out which one is the "stronger" flush is needed.
// This is currently only used to figure out which flush flag to use for the
// last chunk.
// Roughly, the following holds:
// Z_NO_FLUSH (< Z_TREES) < Z_BLOCK < Z_PARTIAL_FLUSH <
//     Z_SYNC_FLUSH < Z_FULL_FLUSH < Z_FINISH
const flushiness: number[] = [];
const kFlushFlagList: number[] = [
  Z_NO_FLUSH,
  Z_BLOCK,
  Z_PARTIAL_FLUSH,
  Z_SYNC_FLUSH,
  Z_FULL_FLUSH,
  Z_FINISH,
];
for (let i = 0; i < kFlushFlagList.length; i++) {
  flushiness[kFlushFlagList[i] as number] = i;
}

function maxFlush(a: number, b: number): number {
  return (flushiness[a] as number) > (flushiness[b] as number) ? a : b;
}

// Set up a list of 'special' buffers that can be written using .write()
// from the .flush() code as a way of introducing flushing operations into the
// write sequence. Each is allocated on its own rather than as a view of one
// shared zero-length ArrayBuffer: every Worker that imports node:zlib keeps
// these, and V8 restores a startup snapshot's off-heap typed array over a
// zero-length ArrayBuffer by copying its zero bytes to a null pointer, which is
// undefined behavior (see the Failures section of docs/startup-snapshot.md).
// Buffer.alloc(0) keeps its bytes on the V8 heap.
const kFlushBuffers: (Buffer & { [kFlushFlag]: number })[] = [];
for (const flushFlag of kFlushFlagList) {
  const buf = Buffer.alloc(0) as Buffer & { [kFlushFlag]: number };
  buf[kFlushFlag] = flushFlag;
  kFlushBuffers[flushFlag] = buf;
}

function zlibOnError(
  this: ZlibHandleType,
  errno: number,
  code: string,
  message: string
): void {
  const self = this[owner_symbol];
  ok(self, 'Owner symbol should exist');
  const error = new NodeError(code, message);
  // @ts-expect-error Err number is expected.
  error.errno = errno;
  self.destroy(error);
  self[kError] = error;
}

function processChunkSync(
  self: Zlib,
  chunk: Buffer,
  flushFlag: number
): Buffer | Uint8Array {
  let availInBefore = chunk.byteLength;
  let availOutBefore = self._chunkSize - self._outOffset;
  let inOff = 0;
  let availOutAfter;
  let availInAfter;

  const buffers: (Buffer | Uint8Array)[] = [];
  let nread = 0;
  let inputRead = 0;
  const state = self._writeState;
  const handle = self._handle;
  let buffer = self._outBuffer;
  let offset = self._outOffset;
  const chunkSize = self._chunkSize;

  let error: Error | undefined;
  self.on('error', function onError(er) {
    error = er;
  });

  /* eslint-disable-next-line @typescript-eslint/no-unnecessary-condition */
  while (true) {
    ok(handle, 'Handle should have been defined');
    handle.writeSync(
      flushFlag,
      chunk, // in
      inOff, // in_off
      availInBefore, // in_len
      buffer, // out
      offset, // out_off
      availOutBefore // out_len
    );
    if (error) throw error;
    else if (self[kError]) throw self[kError];

    [availOutAfter, availInAfter] = state as unknown as [number, number];

    const inDelta = availInBefore - availInAfter;
    inputRead += inDelta;

    const have = availOutBefore - availOutAfter;
    if (have > 0) {
      const out = buffer.slice(offset, offset + have);
      offset += have;
      buffers.push(out);
      nread += out.byteLength;

      if (nread > self._maxOutputLength) {
        _close(self);
        throw new ERR_BUFFER_TOO_LARGE(self._maxOutputLength);
      }
    } else {
      assert.strictEqual(have, 0, 'have should not go down');
    }

    // Exhausted the output buffer, or used all the input create a new one.
    if (availOutAfter === 0 || offset >= chunkSize) {
      availOutBefore = chunkSize;
      offset = 0;
      buffer = Buffer.allocUnsafe(chunkSize);
    }

    if (availOutAfter === 0) {
      // Not actually done. Need to reprocess.
      // Also, update the availInBefore to the availInAfter value,
      // so that if we have to hit it a third (fourth, etc.) time,
      // it'll have the correct byte counts.
      inOff += inDelta;
      availInBefore = availInAfter;
    } else {
      break;
    }
  }

  self.bytesWritten = inputRead;
  _close(self);

  if (nread === 0) return Buffer.alloc(0);

  return buffers.length === 1
    ? (buffers[0] as Buffer)
    : Buffer.concat(buffers, nread);
}

function _close(engine: ZlibBase): void {
  engine._handle?.close();
  engine._handle = null;
}

type ZlibDefaultOptions = {
  flush: number;
  finishFlush: number;
  fullFlush: number;
};

const zlibDefaultOptions = {
  flush: Z_NO_FLUSH,
  finishFlush: Z_FINISH,
  fullFlush: Z_FULL_FLUSH,
};

// ZlibBase, Zlib and Brotli are function constructors rather than
// ES classes, as in Node.js, so that `Deflate.call(this, options)` can
// initialize an object made by a constructor that inherits from them.
// @ts-expect-error TS2323 Cannot redeclare.
export declare class ZlibBase extends Transform {
  bytesWritten: number;
  bytesRead: number;

  _maxOutputLength: number;
  _outBuffer: Buffer;
  _outOffset: number;
  _chunkSize: number;
  _defaultFlushFlag: number;
  _finishFlushFlag: number;
  _defaultFullFlushFlag: number;
  _info: boolean;
  _handle: ZlibHandleType | null;
  _writeState: Uint32Array;
  _writesInProgress: number;
  _hadWrites: boolean;

  [kError]: NodeError | undefined;

  constructor(
    opts: ZlibOptions & DuplexOptions,
    mode: number,
    handle: ZlibHandleType,
    defaultOptions?: ZlibDefaultOptions
  );

  // @ts-expect-error TS2611 Property/accessor mismatch with Transform._closed
  get _closed(): boolean;

  reset(): void;
  override _flush(callback: () => void): void;
  override _final(callback: () => void): void;
  flush(kind: number, callback: () => void): void;
  flush(callback?: () => void): void;
  close(callback?: () => void): void;
  override _destroy<T extends Error>(err: T, callback: (err: T) => never): void;
  override _transform(
    chunk: Buffer & { [kFlushFlag]?: number },
    _encoding: BufferEncoding,
    cb: () => void
  ): void;
  _processChunk(chunk: Buffer, flushFlag: number, cb?: undefined): Buffer;
  _processChunk(chunk: Buffer, flushFlag: number, cb: () => void): undefined;
}

// @ts-expect-error TS2323 Cannot redeclare.
export function ZlibBase(
  this: ZlibBase,
  opts: ZlibOptions & DuplexOptions,
  mode: number,
  handle: ZlibHandleType,
  { flush, finishFlush, fullFlush }: ZlibDefaultOptions = zlibDefaultOptions
): void {
  let chunkSize = Z_DEFAULT_CHUNK;
  let maxOutputLength = kMaxLength;

  let flushBoundIdx;
  if (mode === BROTLI_ENCODE || mode === BROTLI_DECODE) {
    flushBoundIdx = FLUSH_BOUND_IDX_BROTLI;
  } else if (mode === ZSTD_ENCODE || mode === ZSTD_DECODE) {
    flushBoundIdx = FLUSH_BOUND_IDX_ZSTD;
  } else {
    flushBoundIdx = FLUSH_BOUND_IDX_NORMAL;
  }

  /* eslint-disable-next-line @typescript-eslint/no-unnecessary-condition */
  if (opts) {
    if (opts.chunkSize != null) {
      chunkSize = opts.chunkSize;
    }
    if (!checkFiniteNumber(chunkSize, 'options.chunkSize')) {
      chunkSize = Z_DEFAULT_CHUNK;
    } else if (chunkSize < Z_MIN_CHUNK) {
      throw new ERR_OUT_OF_RANGE(
        'options.chunkSize',
        `>= ${Z_MIN_CHUNK}`,
        chunkSize
      );
    }

    flush = checkRangesOrGetDefault(
      opts.flush,
      'options.flush',
      FLUSH_BOUND[flushBoundIdx]?.[0] as number,
      FLUSH_BOUND[flushBoundIdx]?.[1] as number,
      flush
    );

    finishFlush = checkRangesOrGetDefault(
      opts.finishFlush,
      'options.finishFlush',
      FLUSH_BOUND[flushBoundIdx]?.[0] as number,
      FLUSH_BOUND[flushBoundIdx]?.[1] as number,
      finishFlush
    );

    maxOutputLength = checkRangesOrGetDefault(
      opts.maxOutputLength,
      'options.maxOutputLength',
      1,
      kMaxLength,
      kMaxLength
    );

    if (opts.encoding || opts.objectMode || opts.writableObjectMode) {
      opts = { ...opts };
      opts.encoding = undefined;
      opts.objectMode = false;
      opts.writableObjectMode = false;
    }
  }

  Reflect.apply(Transform, this, [{ autoDestroy: true, ...opts }]);

  this.bytesWritten = 0;
  this._writesInProgress = 0;
  this._hadWrites = false;

  // Error handler by processCallback() and zlibOnError()
  handle.setErrorHandler(zlibOnError.bind(handle));
  handle[owner_symbol] = this as never;
  this._handle = handle;
  this._outBuffer = Buffer.allocUnsafe(chunkSize);
  this._outOffset = 0;
  this._chunkSize = chunkSize;
  this._defaultFlushFlag = flush;
  this._finishFlushFlag = finishFlush;
  this._defaultFullFlushFlag = fullFlush;
  this._info = Boolean(opts.info);
  this._maxOutputLength = maxOutputLength;
}
Object.setPrototypeOf(ZlibBase.prototype, Transform.prototype);
Object.setPrototypeOf(ZlibBase, Transform);

// Note: This intentionally shadows the property from Transform.
Object.defineProperty(ZlibBase.prototype, '_closed', {
  // @ts-expect-error TS2353 Required for __proto__
  __proto__: kNullProtoObject,
  configurable: true,
  enumerable: true,
  get(this: ZlibBase): boolean {
    return this._handle == null;
  },
});

// @deprecated Use `bytesWritten` instead.
Object.defineProperty(ZlibBase.prototype, 'bytesRead', {
  // @ts-expect-error TS2353 Required for __proto__
  __proto__: kNullProtoObject,
  configurable: true,
  enumerable: true,
  get(this: ZlibBase): number {
    return this.bytesWritten;
  },
  set(this: ZlibBase, value: number): void {
    this.bytesWritten = value;
  },
});

ZlibBase.prototype.reset = function (this: ZlibBase): void {
  ok(this._handle, 'zlib binding closed');
  this._handle.reset();
};

// This is the _flush function called by the transform class,
// internally, when the last chunk has been written.
ZlibBase.prototype._flush = function (
  this: ZlibBase,
  callback: () => void
): void {
  // If there are writes in progress, wait for them to complete
  if (this._writesInProgress > 0) {
    // eslint-disable-next-line @typescript-eslint/no-confusing-void-expression
    queueMicrotask(() => this._flush(callback));
    return;
  }

  // If there were writes, add extra microtask to ensure data from processCallback has been pushed
  if (this._hadWrites) {
    queueMicrotask(() => {
      const chunk = Buffer.alloc(0) as Buffer & { [kFlushFlag]?: number };
      chunk[kFlushFlag] = this._finishFlushFlag;
      this._transform(chunk, 'utf8', callback);
    });
  } else {
    // No writes occurred, flush immediately
    const chunk = Buffer.alloc(0) as Buffer & { [kFlushFlag]?: number };
    chunk[kFlushFlag] = this._finishFlushFlag;
    this._transform(chunk, 'utf8', callback);
  }
};

// Force Transform compat behavior.
ZlibBase.prototype._final = function (callback: () => void): void {
  callback();
};

ZlibBase.prototype.flush = function (
  this: ZlibBase,
  kind?: number | (() => void),
  callback?: () => void
): void {
  if (typeof kind === 'function' || (kind === undefined && !callback)) {
    callback = kind as (() => void) | undefined;
    kind = this._defaultFullFlushFlag;
  }

  if (this.writableFinished) {
    if (callback) {
      queueMicrotask(callback);
    }
  } else if (this.writableEnded) {
    if (callback) {
      this.once('end', callback);
    }
  } else {
    this.write(kFlushBuffers[kind as number], 'utf8', callback);
  }
};

ZlibBase.prototype.close = function (
  this: ZlibBase,
  callback?: () => void
): void {
  if (callback) {
    finished(this, callback);
  }
  this.destroy();
};

ZlibBase.prototype._destroy = function <T extends Error>(
  this: ZlibBase,
  err: T,
  callback: (err: T) => never
): void {
  _close(this);
  callback(err);
};

ZlibBase.prototype._transform = function (
  this: ZlibBase,
  chunk: Buffer & { [kFlushFlag]?: number },
  _encoding: BufferEncoding,
  cb: () => void
): void {
  let flushFlag = this._defaultFlushFlag;
  // We use a 'fake' zero-length chunk to carry information about flushes from
  // the public API to the actual stream implementation.
  if (typeof chunk[kFlushFlag] === 'number') {
    flushFlag = chunk[kFlushFlag];
  }

  // For the last chunk, also apply `_finishFlushFlag`.
  if (this.writableEnded && this.writableLength === chunk.byteLength) {
    flushFlag = maxFlush(flushFlag, this._finishFlushFlag);
  }
  processChunk(this, chunk, flushFlag, cb);
};

// This function is left for backwards compatibility.
// @ts-expect-error TS2322 One implementation for both overloads.
ZlibBase.prototype._processChunk = function (
  this: ZlibBase,
  chunk: Buffer,
  flushFlag: number,
  cb?: () => void
): Buffer | Uint8Array | undefined {
  if (cb != null && typeof cb === 'function') {
    processChunk(this, chunk, flushFlag, cb);
    return;
  }
  return processChunkSync(this as never, chunk, flushFlag);
};

function processChunk(
  self: ZlibBase,
  chunk: Buffer,
  flushFlag: number,
  cb: () => void
): void {
  if (!self._handle) {
    queueMicrotask(cb);
    return;
  }

  // Track that we have a write in progress
  if (chunk.byteLength > 0) {
    self._hadWrites = true;
  }
  self._writesInProgress++;
  const wrappedCb = (): void => {
    self._writesInProgress--;
    cb();
  };

  self._handle.buffer = chunk;
  self._handle.cb = wrappedCb;
  self._handle.availOutBefore = self._chunkSize - self._outOffset;
  self._handle.availInBefore = chunk.byteLength;
  self._handle.inOff = 0;
  self._handle.flushFlag = flushFlag;

  self._handle.write(
    flushFlag,
    chunk, // in
    0, // in_off
    self._handle.availInBefore, // in_len
    self._outBuffer, // out
    self._outOffset, // out_off
    self._handle.availOutBefore // out_len
  );
}

// @ts-expect-error TS2323 Cannot redeclare.
export declare class Zlib extends ZlibBase {
  _level: number;
  _strategy: number;

  constructor(options: ZlibOptions | null | undefined, mode: number);

  params(level: number, strategy: number, callback: () => void): void;
}

// @ts-expect-error TS2323 Cannot redeclare.
export function Zlib(
  this: Zlib,
  options: ZlibOptions | null | undefined,
  mode: number
): void {
  let windowBits = Z_DEFAULT_WINDOWBITS;
  let level = Z_DEFAULT_COMPRESSION;
  let memLevel = Z_DEFAULT_MEMLEVEL;
  let strategy = Z_DEFAULT_STRATEGY;
  let dictionary: ZlibOptions['dictionary'];

  if (options != null) {
    // Special case:
    // - Compression: 0 is an invalid case.
    // - Decompression: 0 indicates zlib to use the window size in the header of the compressed stream.
    if (
      (options.windowBits == null || options.windowBits === 0) &&
      (mode === INFLATE || mode === GUNZIP || mode === UNZIP)
    ) {
      windowBits = 0;
    } else {
      // `{ windowBits: 8 }` is valid for DEFLATE but not for GZIP.
      const min = Z_MIN_WINDOWBITS + (mode === GZIP ? 1 : 0);
      windowBits = checkRangesOrGetDefault(
        options.windowBits,
        'options.windowBits',
        min,
        Z_MAX_WINDOWBITS,
        Z_DEFAULT_WINDOWBITS
      );
    }

    level = checkRangesOrGetDefault(
      options.level,
      'options.level',
      Z_MIN_LEVEL,
      Z_MAX_LEVEL,
      Z_DEFAULT_COMPRESSION
    );
    memLevel = checkRangesOrGetDefault(
      options.memLevel,
      'options.memLevel',
      Z_MIN_MEMLEVEL,
      Z_MAX_MEMLEVEL,
      Z_DEFAULT_MEMLEVEL
    );
    strategy = checkRangesOrGetDefault(
      options.strategy,
      'options.strategy',
      Z_DEFAULT_STRATEGY,
      Z_FIXED,
      Z_DEFAULT_STRATEGY
    );
    dictionary = options.dictionary;

    if (dictionary !== undefined && !isArrayBufferView(dictionary)) {
      if (isAnyArrayBuffer(dictionary)) {
        dictionary = Buffer.from(dictionary);
      } else {
        throw new ERR_INVALID_ARG_TYPE(
          'options.dictionary',
          ['Buffer', 'TypedArray', 'DataView', 'ArrayBuffer'],
          dictionary
        );
      }
    }
  }

  const writeState = new Uint32Array(2);
  const handle = new zlibUtil.ZlibStream(mode);

  handle.initialize(
    windowBits,
    level,
    memLevel,
    strategy,
    writeState,

    () => {
      queueMicrotask(processCallback.bind(handle));
    },
    dictionary
  );
  Reflect.apply(ZlibBase, this, [options ?? {}, mode, handle]);
  this._level = level;
  this._strategy = strategy;
  this._writeState = writeState;
}
Object.setPrototypeOf(Zlib.prototype, ZlibBase.prototype);
Object.setPrototypeOf(Zlib, ZlibBase);

Zlib.prototype.params = function (
  this: Zlib,
  level: number,
  strategy: number,
  callback: () => void
): void {
  checkRangesOrGetDefault(level, 'level', Z_MIN_LEVEL, Z_MAX_LEVEL);
  checkRangesOrGetDefault(strategy, 'strategy', Z_DEFAULT_STRATEGY, Z_FIXED);

  if (this._level !== level || this._strategy !== strategy) {
    this.flush(
      Z_SYNC_FLUSH,
      paramsAfterFlushCallback.bind(null, this, level, strategy, callback)
    );
  } else {
    queueMicrotask(callback);
  }
};

// This callback is used by `.params()` to wait until a full flush happened
// before adjusting the parameters. In particular, the call to the native
// `params()` function should not happen while a write is currently in progress
// on the threadpool.
function paramsAfterFlushCallback(
  self: Zlib,
  level: number,
  strategy: number,
  callback?: () => void
): void {
  ok(self._handle, 'zlib binding closed');
  self._handle.params(level, strategy);
  if (!self.destroyed) {
    self._level = level;
    self._strategy = strategy;
    callback?.();
  }
}

const kMaxBrotliParam = Math.max(
  ...Object.entries(constants).map(([key, value]) =>
    key.startsWith('BROTLI_PARAM_') ? value : 0
  )
);
const brotliInitParamsArray = new Uint32Array(kMaxBrotliParam + 1);
const brotliDefaultOptions: ZlibDefaultOptions = {
  flush: BROTLI_OPERATION_PROCESS,
  finishFlush: BROTLI_OPERATION_FINISH,
  fullFlush: BROTLI_OPERATION_FLUSH,
};

// @ts-expect-error TS2323 Cannot redeclare.
export declare class Brotli extends ZlibBase {
  constructor(options: BrotliOptions | undefined | null, mode: number);
}

// @ts-expect-error TS2323 Cannot redeclare.
export function Brotli(
  this: Brotli,
  options: BrotliOptions | undefined | null,
  mode: number
): void {
  ok(mode === BROTLI_DECODE || mode === BROTLI_ENCODE);
  brotliInitParamsArray.fill(-1);

  if (options?.params) {
    for (const [origKey, value] of Object.entries(options.params)) {
      const key = +origKey;
      if (
        Number.isNaN(key) ||
        key < 0 ||
        key > kMaxBrotliParam ||
        ((brotliInitParamsArray[key] as number) | 0) !== -1
      ) {
        throw new ERR_BROTLI_INVALID_PARAM(origKey);
      }

      if (typeof value !== 'number' && typeof value !== 'boolean') {
        throw new ERR_INVALID_ARG_TYPE('options.params[key]', 'number', value);
      }
      // as number is required to avoid force type coercion on runtime.
      // boolean has number representation, but typescript doesn't understand it.
      brotliInitParamsArray[key] = value as number;
    }
  }

  const handle =
    mode === BROTLI_DECODE
      ? new zlibUtil.BrotliDecoder(mode)
      : new zlibUtil.BrotliEncoder(mode);

  const _writeState = new Uint32Array(2);

  // TODO(addaleax): Sometimes we generate better error codes in C++ land,
  // e.g. ERR_BROTLI_PARAM_SET_FAILED -- it's hard to access them with
  // the current bindings setup, though.
  if (
    !handle.initialize(
      brotliInitParamsArray,
      _writeState,
      processCallback.bind(handle)
    )
  ) {
    throw new ERR_ZLIB_INITIALIZATION_FAILED();
  }

  Reflect.apply(ZlibBase, this, [
    options ?? {},
    mode,
    handle,
    brotliDefaultOptions,
  ]);
  this._writeState = _writeState;
}
Object.setPrototypeOf(Brotli.prototype, ZlibBase.prototype);
Object.setPrototypeOf(Brotli, ZlibBase);

export const kMaxZstdCParam = Math.max(
  ...Object.entries(constants).map(([key, value]) =>
    key.startsWith('ZSTD_c_') ? value : 0
  )
);
export const zstdInitCParamsArray = new Int32Array(kMaxZstdCParam + 1);

export const kMaxZstdDParam = Math.max(
  ...Object.entries(constants).map(([key, value]) =>
    key.startsWith('ZSTD_d_') ? value : 0
  )
);
export const zstdInitDParamsArray = new Int32Array(kMaxZstdDParam + 1);

const zstdDefaultOptions: ZlibDefaultOptions = {
  flush: ZSTD_e_continue,
  finishFlush: ZSTD_e_end,
  fullFlush: ZSTD_e_flush,
};

export class Zstd extends ZlibBase {
  constructor(
    options: ZstdOptions | undefined | null,
    mode: number,
    initParamsArray: Int32Array,
    maxParam: number
  ) {
    ok(mode === ZSTD_DECODE || mode === ZSTD_ENCODE);
    initParamsArray.fill(-1);

    if (options?.params) {
      for (const [origKey, value] of Object.entries(options.params)) {
        const key = +origKey;
        if (
          Number.isNaN(key) ||
          key < 0 ||
          key > maxParam ||
          ((initParamsArray[key] as number) | 0) !== -1
        ) {
          throw new ERR_ZSTD_INVALID_PARAM(origKey);
        }

        if (typeof value !== 'number' && typeof value !== 'boolean') {
          throw new ERR_INVALID_ARG_TYPE(
            'options.params[key]',
            'number',
            value
          );
        }
        // as number is required to avoid force type coercion on runtime.
        // boolean has number representation, but typescript doesn't understand it.
        initParamsArray[key] = value as number;
      }
    }

    const handle =
      mode === ZSTD_DECODE
        ? new zlibUtil.ZstdDecoder(mode)
        : new zlibUtil.ZstdEncoder(mode);

    const _writeState = new Uint32Array(2);

    const pledgedSrcSize = options?.pledgedSrcSize;

    if (
      !handle.initialize(
        initParamsArray,
        _writeState,
        () => {
          queueMicrotask(processCallback.bind(handle));
        },
        pledgedSrcSize
      )
    ) {
      throw new ERR_ZLIB_INITIALIZATION_FAILED();
    }

    super(options ?? {}, mode, handle, zstdDefaultOptions);
    this._writeState = _writeState;
  }
}
