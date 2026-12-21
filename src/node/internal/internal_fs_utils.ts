// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Copyright Joyent, Inc. and other Node contributors.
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

import {
  ERR_BUFFER_OUT_OF_BOUNDS,
  ERR_INVALID_ARG_TYPE,
  ERR_INVALID_ARG_VALUE,
  ERR_OUT_OF_RANGE,
} from 'node-internal:internal_errors';
import {
  validateAbortSignal,
  validateObject,
  validateBoolean,
  validateInteger,
  validateInt32,
  validateUint32,
  validateEncoding,
  parseFileMode,
} from 'node-internal:validators';
import { isArrayBufferView } from 'node-internal:internal_types';
import {
  F_OK,
  W_OK,
  R_OK,
  X_OK,
  COPYFILE_EXCL,
  COPYFILE_FICLONE,
  O_RDONLY,
  O_APPEND,
  O_CREAT,
  O_RDWR,
  O_EXCL,
  O_SYNC,
  O_TRUNC,
  O_WRONLY,
  S_IFCHR,
  S_IFDIR,
  S_IFREG,
  S_IFLNK,
  S_IFMT,
  S_IFSOCK,
  S_IFIFO,
  S_IFBLK,
  UV_FS_COPYFILE_FICLONE_FORCE,
} from 'node-internal:internal_fs_constants';

import { strictEqual } from 'node-internal:internal_assert';

import { Buffer } from 'node-internal:internal_buffer';
import processImpl from 'node-internal:process';
import { getPathFromURLPosix } from 'node-internal:internal_url';
export type FilePath = string | URL | Buffer;

import type {
  MakeDirectoryOptions,
  OpenDirOptions,
  ReadOptions,
  RmDirOptions as NodeRmDirOptions,
  RmOptions,
  WriteFileOptions,
} from 'node:fs';

// Extended RmDirOptions that includes deprecated properties we still support
// eslint-disable-next-line @typescript-eslint/no-deprecated
export type RmDirOptions = NodeRmDirOptions & {
  /** @deprecated Use `fs.rm()` with `recursive` option instead */
  maxRetries?: number | undefined;
  /** @deprecated Use `fs.rm()` with `recursive` option instead */
  recursive?: boolean | undefined;
  /** @deprecated Use `fs.rm()` with `recursive` option instead */
  retryDelay?: number | undefined;
};

export type ValidEncoding = BufferEncoding | 'buffer' | null;

// Like Node, treats null options as no options and a string as the
// encoding. Anything else is returned as is for the caller to validate.
export function toEncodingOptions<
  T extends { encoding?: string | null | undefined },
>(options: T | string | null | undefined): Partial<T> {
  if (options == null) return {};
  if (typeof options === 'string') return { encoding: options } as Partial<T>;
  return options;
}

// Like Node, a null or missing encoding means utf8.
export function getValidEncoding(encoding: unknown): BufferEncoding | 'buffer' {
  encoding ??= 'utf8';
  if (encoding === 'buffer') return encoding;
  if (typeof encoding === 'string' && Buffer.isEncoding(encoding)) {
    // Buffer.isEncoding() only narrows to string, but it has checked the name.
    return encoding as BufferEncoding;
  }
  throw new ERR_INVALID_ARG_VALUE('options.encoding', encoding);
}

import type {
  OpenOptions,
  Stat as InternalStat,
} from 'cloudflare-internal:filesystem';

// A non-public symbol used to ensure that certain constructors cannot
// be called from user-code
export const kBadge = Symbol('kBadge');
export const kFileHandle = Symbol('kFileHandle');

export function isFileHandle(object: unknown): boolean {
  if (typeof object !== 'object' || object === null) return false;
  return Reflect.has(object, kFileHandle);
}

export type RawTime = string | number | bigint;
export type SymlinkType = 'dir' | 'file' | 'junction' | null | undefined;

// Normalizes the input time to a Date object.
export function getDate(time: RawTime | Date): Date {
  if (typeof time === 'number') {
    return new Date(time);
  } else if (typeof time === 'bigint') {
    return new Date(Number(time));
  } else if (typeof time === 'string') {
    return new Date(time);
  } else if (time instanceof Date) {
    return time;
  }
  throw new ERR_INVALID_ARG_TYPE(
    'time',
    ['string', 'number', 'bigint', 'Date'],
    time
  );
}

// Normalizes the input file path to a URL object. A relative path resolves
// against `base` when given, otherwise against the current working directory.
export function normalizePath(
  path: FilePath,
  encoding: string = 'utf8',
  base?: URL
): URL {
  // We treat all of our virtual file system paths as file URLs
  // as a way of normalizing them. Because our file system is
  // fully virtual, we don't need to worry about a number of the
  // issues that real file system paths have and don't need to
  // worry quite as much about strictly checking for null bytes
  // in the path. The URL parsing will take care of those details.
  // We do, however, need to be sensitive to the fact that there
  // are two different URL impls in the runtime that are selected
  // based on compat flags. A worker that is using the legacy URL
  // implementation will end up seeing slightly different behavior
  // here but that's not something we need to worry about for now.
  if (typeof path === 'string') {
    // fallthrough for typical case
  } else if (path instanceof URL) {
    // The file system percent-decodes the pathname. getPathFromURLPosix()
    // throws Node's errors for a host, an encoded / and invalid UTF-8. Other
    // schemes are rejected by the file system.
    if (path.protocol === 'file:' && getPathFromURLPosix(path).includes('\0')) {
      throw new ERR_INVALID_ARG_VALUE(
        'path',
        path,
        'must not contain null bytes'
      );
    }
    return path;
  } else if (Buffer.isBuffer(path)) {
    path = path.toString(encoding);
  } else {
    throw new ERR_INVALID_ARG_TYPE('path', ['string', 'Buffer', 'URL'], path);
  }

  if (path.indexOf('\0') !== -1) {
    throw new ERR_INVALID_ARG_VALUE(
      'path',
      path,
      'must not contain null bytes'
    );
  }

  path = encodePathChars(path);

  // Node.js will also ignore empty path segments (e.g. `//` in the path).
  // Let's normalize those out here as well.
  path = path.replace(/\/\//g, '/');

  return new URL(
    path,
    path.startsWith('/')
      ? 'file://'
      : (base ?? `file://${encodePathChars(processImpl.getCwd())}/`)
  );
}

// Percent-encodes the characters the URL parser would otherwise decode, strip
// or treat as a delimiter (including leading and trailing C0 controls and
// spaces), so the file system sees the name as written.
function encodePathChars(path: string): string {
  // eslint-disable-next-line no-control-regex
  return path.replace(/[%#?\\\x00-\x20]/g, encodeURIComponent);
}

export const kMaxUserId = 2 ** 32 - 1;

// In Node.js async callback APIs, input arguments are always validated
// with input validation errors thrown synchronously. Only errors that
// occur during the actual operation (e.g. file not found) are reported
// via the callback. The validateAccessArgs function is used by both the
// accessSync and access-with-callback APIs to validate the input args.
export function validateAccessArgs(
  rawPath: FilePath,
  mode: number
): { path: URL; mode: number } {
  return {
    path: normalizePath(rawPath),
    mode: validateMode(mode),
  };
}

export function validateChownArgs(
  pathOrFd: FilePath | number,
  uid: number,
  gid: number
): { pathOrFd: URL | number; uid: number; gid: number } {
  validateInteger(uid, 'uid', -1, kMaxUserId);
  validateInteger(gid, 'gid', -1, kMaxUserId);
  if (typeof pathOrFd === 'number') {
    return {
      pathOrFd: getValidatedFd(pathOrFd, 'fd'),
      uid,
      gid,
    };
  }
  return {
    pathOrFd: normalizePath(pathOrFd),
    uid,
    gid,
  };
}

export function validateStatArgs(
  path: number | FilePath,
  options: {
    bigint?: boolean | undefined;
    throwIfNoEntry?: boolean | undefined;
  } = {},
  isfstat = false
): { pathOrFd: number | URL; bigint: boolean; throwIfNoEntry: boolean } {
  validateObject(options, 'options');
  const { bigint = false, throwIfNoEntry = true } = options;
  validateBoolean(bigint, 'options.bigint');
  validateBoolean(throwIfNoEntry, 'options.throwIfNoEntry');
  if (typeof path === 'number') {
    return {
      pathOrFd: getValidatedFd(path, 'fd'),
      bigint,
      throwIfNoEntry,
    };
  }
  if (isfstat) {
    throw new ERR_INVALID_ARG_TYPE('fd', 'number', path);
  }
  return {
    pathOrFd: normalizePath(path),
    bigint,
    throwIfNoEntry,
  };
}
export function validateChmodArgs(
  pathOrFd: FilePath | number,
  mode: number | string
): { pathOrFd: URL | number; mode: number } {
  const actualMode = parseFileMode(mode, 'mode');
  if (typeof pathOrFd === 'number') {
    return {
      pathOrFd: getValidatedFd(pathOrFd, 'fd'),
      mode: actualMode,
    };
  }
  return {
    pathOrFd: normalizePath(pathOrFd),
    mode: actualMode,
  };
}

export function validateMkDirArgs(
  path: FilePath,
  options: number | string | MakeDirectoryOptions | null | undefined
): { path: URL; recursive: boolean } {
  const { recursive = false, mode = 0o777 } = ((): MakeDirectoryOptions => {
    if (typeof options === 'number' || typeof options === 'string') {
      return { mode: options };
    } else if (options == null) {
      return {};
    } else {
      validateObject(options, 'options');
      return options;
    }
  })();

  validateBoolean(recursive, 'options.recursive');

  // We don't implement the mode option in any meaningful way. We just validate it.
  parseFileMode(mode, 'mode');

  return {
    path: normalizePath(path),
    recursive,
  };
}

export function validateRmArgs(
  path: FilePath,
  options: RmOptions
): { path: URL; recursive: boolean; force: boolean } {
  validateObject(options, 'options');
  const {
    force = false,
    maxRetries = 0,
    recursive = false,
    retryDelay = 0,
  } = options;
  // We do not implement the maxRetries or retryDelay options in any meaningful
  // way. We just validate them.
  validateBoolean(force, 'options.force');
  validateUint32(maxRetries, 'options.maxRetries');
  validateBoolean(recursive, 'options.recursive');
  validateUint32(retryDelay, 'options.retryDelay');
  return {
    path: normalizePath(path),
    recursive,
    force,
  };
}

export function validateRmDirArgs(
  path: FilePath,
  options: RmDirOptions
): { path: URL; recursive: boolean } {
  validateObject(options, 'options');
  const { maxRetries = 0, recursive = false, retryDelay = 0 } = options; // eslint-disable-line @typescript-eslint/no-deprecated
  // We do not implement the maxRetries or retryDelay options in any meaningful
  // way. We just validate them.
  validateUint32(maxRetries, 'options.maxRetries');
  validateBoolean(recursive, 'options.recursive');
  validateUint32(retryDelay, 'options.retryDelay');
  return {
    path: normalizePath(path),
    recursive,
  };
}

// We could use the @types/node definition here but it's a bit overly
// complex for our needs here.
export type ReadDirOptions = {
  encoding?: ValidEncoding | undefined;
  withFileTypes?: boolean | undefined;
  recursive?: boolean | undefined;
};

export function validateReaddirArgs(
  path: FilePath,
  options: ReadDirOptions | ValidEncoding | undefined
): {
  path: URL;
  encoding: ValidEncoding;
  withFileTypes: boolean;
  recursive: boolean;
} {
  const opts = toEncodingOptions(options);
  validateObject(opts, 'options');
  const { withFileTypes = false, recursive = false } = opts;
  const encoding = getValidEncoding(opts.encoding);
  validateBoolean(withFileTypes, 'options.withFileTypes');
  validateBoolean(recursive, 'options.recursive');
  return {
    path: normalizePath(path),
    encoding,
    withFileTypes,
    recursive,
  };
}

export function validateOpendirArgs(
  path: FilePath,
  options: OpenDirOptions | null | undefined
): {
  path: URL;
  encoding: ValidEncoding;
  recursive: boolean;
} {
  options ??= {};
  validateObject(options, 'options');
  const { bufferSize = 32, recursive = false } = options;
  const encoding = getValidEncoding(options.encoding);

  // We don't implement the bufferSize option in any meaningful way but we
  // do at least validate it.
  validateUint32(bufferSize, 'options.bufferSize');
  validateBoolean(recursive, 'options.recursive');
  return {
    path: normalizePath(path),
    encoding,
    recursive,
  };
}

export type WriteSyncOptions = {
  offset?: number | undefined;
  length?: number | undefined;
  position?: Position | undefined;
};

// Node ignores an options object given with a string to fs.write() or
// filehandle.write(), but workerd has always applied it as the buffer form's
// options, so those two keep turning the string into a Buffer for it.
export function stringWithWriteOptionsToBuffer(
  buffer: NodeJS.ArrayBufferView | string,
  offsetOrOptions: WriteSyncOptions | Position | undefined,
  encoding: number | ValidEncoding | undefined
): NodeJS.ArrayBufferView | string {
  return typeof buffer === 'string' &&
    typeof offsetOrOptions === 'object' &&
    offsetOrOptions !== null
    ? Buffer.from(buffer, typeof encoding === 'string' ? encoding : undefined)
    : buffer;
}

export function validateWriteArgs(
  fd: number,
  buffer: NodeJS.ArrayBufferView | string,
  offsetOrOptions: WriteSyncOptions | Position | undefined,
  length: number | ValidEncoding | undefined,
  position: Position | undefined
): { fd: number; buffer: Buffer[]; position: unknown } {
  fd = getValidatedFd(fd);

  let offset: number | undefined | null = offsetOrOptions as number;
  if (isArrayBufferView(buffer)) {
    if (typeof offsetOrOptions === 'object' && offsetOrOptions != null) {
      ({ offset = 0, length, position } = offsetOrOptions as WriteSyncOptions);
      offset ??= 0;
      validateInteger(offset, 'offset', 0);
    } else {
      // eslint-disable-next-line @typescript-eslint/no-unnecessary-condition
      if (offset != null) {
        validateInteger(offset, 'offset', 0);
      }
      offset ??= 0;
    }

    if (offset > buffer.byteLength) {
      throw new ERR_BUFFER_OUT_OF_BOUNDS('offset');
    }
    length ??= buffer.byteLength - offset;
    validateInteger(length, 'length', 0);
    if (length > buffer.byteLength - offset) {
      throw new ERR_BUFFER_OUT_OF_BOUNDS('length');
    }

    return {
      fd,
      buffer: [Buffer.from(buffer.buffer, buffer.byteOffset + offset, length)],
      position,
    };
  }

  if (typeof buffer !== 'string') {
    throw new ERR_INVALID_ARG_TYPE(
      'buffer',
      ['string', 'Buffer', 'TypedArray', 'DataView'],
      buffer
    );
  }

  // In this instance, buffer is a string and the length arg specifies
  // the encoding to use.
  validateEncoding(buffer, length as string);
  return {
    fd,
    buffer: [Buffer.from(buffer, length as string /* encoding */)],
    // For a string, offsetOrOptions is the position. writevSync() maps any
    // value other than a non-negative safe integer to the current position.
    position: offsetOrOptions,
  };
}

export function validateWriteFileArgs(
  path: number | FilePath,
  data: string | ArrayBufferView,
  options: ValidEncoding | WriteFileOptions
): {
  path: number | URL;
  data: NodeJS.ArrayBufferView;
  openOptions: OpenOptions;
} {
  if (typeof path === 'number') {
    path = getValidatedFd(path);
  } else {
    path = normalizePath(path);
  }

  const opts = toEncodingOptions(options);
  validateObject(opts, 'options');
  const { mode = 0o666, flush = false } = opts;
  // Like Node, a falsy flag means the default one.
  const flag = opts.flag || 'w';
  const encoding = getValidEncoding(opts.encoding);
  validateBoolean(flush, 'options.flush');
  parseFileMode(mode, 'options.mode', 0o666);
  const openOptions = flagsToOpenOptions(stringToFlags(flag));

  if (typeof data === 'string') {
    data = Buffer.from(data, encoding);
  }

  if (!isArrayBufferView(data)) {
    throw new ERR_INVALID_ARG_TYPE(
      'data',
      ['string', 'Buffer', 'TypedArray', 'DataView'],
      data
    );
  }

  return {
    path,
    data: data as NodeJS.ArrayBufferView,
    openOptions,
  };
}

export function validateReadArgs(
  fd: number,
  buffer: NodeJS.ArrayBufferView,
  offsetOrOptions: ReadOptions | number | null,
  length: number | undefined,
  position: Position | undefined
): { fd: number; buffer: Buffer[]; length: number; position: Position } {
  fd = getValidatedFd(fd);

  // Great fun with polymorphism here. We're going to normalize the arguments
  // to match the first signature (fd, buffer, offset, length, position).
  //
  // If the third argument is an object, then we will pull the offset, length,
  // and position from it, ignoring the remaining arguments. If the third
  // argument is a number, then we will use it as the offset and pull the
  // length and position from the fourth and fifth arguments. If the third
  // position is any other type, then we will throw an error.

  if (!isArrayBufferView(buffer)) {
    throw new ERR_INVALID_ARG_TYPE(
      'buffer',
      ['Buffer', 'TypedArray', 'DataView'],
      buffer
    );
  }

  let actualOffset: number;
  let actualLength: number;
  let actualPosition = position;

  // Handle the case where the third argument is an options object
  if (offsetOrOptions != null && typeof offsetOrOptions === 'object') {
    const {
      offset = 0,
      length = buffer.byteLength - offset,
      position = null,
    } = offsetOrOptions;
    actualOffset = offset;
    actualLength = length;
    actualPosition = position;
  }
  // Handle the case where the third argument is a number (offset)
  else if (typeof offsetOrOptions === 'number') {
    actualOffset = offsetOrOptions;
    actualLength = length ?? buffer.byteLength - offsetOrOptions;
    actualPosition = position;
  } else {
    throw new ERR_INVALID_ARG_TYPE(
      'offset',
      ['number', 'object'],
      offsetOrOptions
    );
  }

  validateUint32(actualOffset, 'offset');
  validateUint32(actualLength, 'length');
  validateReadPosition(actualPosition, 'position');

  // As in Node, a zero-length read is a no-op regardless of offset.
  if (actualLength === 0) {
    return { fd, buffer: [], length: 0, position: actualPosition };
  }

  if (actualOffset + actualLength > buffer.byteLength) {
    throw new ERR_OUT_OF_RANGE(
      'length',
      `<= ${buffer.byteLength - actualOffset}`,
      actualLength
    );
  }

  return {
    fd,
    buffer: [
      Buffer.from(
        buffer.buffer,
        buffer.byteOffset + actualOffset,
        actualLength
      ),
    ],
    length: actualLength,
    position: actualPosition,
  };
}

// Validate the mode argument for either copyFile or access operations.
// The mode argument is a bitmask that can be used to specify the access
// permissions for a file. The valid modes depend on the operation type:
// - For copyFile, the valid modes are COPYFILE_EXCL, COPYFILE_FICLONE, and
//   COPYFILE_FICLONE_FORCE, with a default of 0.
// - For access, the valid modes are F_OK, R_OK, W_OK, and X_OK, with a
//   default of F_OK.
// In either case, the mode must be a valid bitmask integer within the
// a given range. If the mode is not provided, the default value is used.
// Throws ERR_INVALID_ARG_TYPE if the mode is not a valid integer, or
// ERR_OUT_OF_RANGE if the mode is outside the valid range.
function validateMode(
  mode: number | undefined,
  type: 'copyFile' | 'access' = 'access'
): number {
  // The access modes can be any of F_OK, R_OK, W_OK or X_OK. Some might not be
  // available on specific systems. They can be used in combination as well
  // (F_OK | R_OK | W_OK | X_OK).
  let min = Math.min(F_OK, W_OK, R_OK, X_OK);
  let max = F_OK | W_OK | R_OK | X_OK;
  let def = F_OK;
  if (type === 'copyFile') {
    // The copy modes can be any of COPYFILE_EXCL, COPYFILE_FICLONE or
    // COPYFILE_FICLONE_FORCE. They can be used in combination as well
    // (COPYFILE_EXCL | COPYFILE_FICLONE | COPYFILE_FICLONE_FORCE).
    min = Math.min(
      0,
      COPYFILE_EXCL,
      COPYFILE_FICLONE,
      UV_FS_COPYFILE_FICLONE_FORCE
    );
    max = COPYFILE_EXCL | COPYFILE_FICLONE | UV_FS_COPYFILE_FICLONE_FORCE;
    def = mode || 0;
  } else {
    strictEqual(type, 'access');
  }
  mode ??= def;
  validateInteger(mode, 'mode', min, max);
  return mode;
}

function assertEncoding(encoding: unknown): asserts encoding is string {
  if (
    encoding &&
    encoding !== 'buffer' &&
    !Buffer.isEncoding(encoding as string)
  ) {
    const reason = 'is invalid encoding';
    throw new ERR_INVALID_ARG_VALUE('encoding', encoding, reason);
  }
}

export function getOptions(
  options: string | Record<string, unknown> | null,
  defaultOptions: Record<string, unknown> = {}
): Record<string, unknown> {
  if (options == null || typeof options === 'function') {
    return defaultOptions;
  }

  if (typeof options === 'string') {
    defaultOptions = { ...defaultOptions };
    defaultOptions.encoding = options;
    options = defaultOptions;
  } else if (typeof options !== 'object') {
    throw new ERR_INVALID_ARG_TYPE('options', ['string', 'Object'], options);
  }

  if (options.encoding !== 'buffer') assertEncoding(options.encoding);

  if (options.signal !== undefined) {
    validateAbortSignal(options.signal, 'options.signal');
  }

  return options;
}

export function stringToFlags(
  flags: number | null | undefined | string,
  name: string = 'flags'
): number {
  if (typeof flags === 'number') {
    validateInt32(flags, name);
    return flags;
  }

  if (flags == null) {
    return O_RDONLY;
  }

  switch (flags) {
    case 'r':
      return O_RDONLY;
    case 'rs': // Fall through.
    case 'sr':
      return O_RDONLY | O_SYNC;
    case 'r+':
      return O_RDWR;
    case 'rs+': // Fall through.
    case 'sr+':
      return O_RDWR | O_SYNC;

    case 'w':
      return O_TRUNC | O_CREAT | O_WRONLY;
    case 'wx': // Fall through.
    case 'xw':
      return O_TRUNC | O_CREAT | O_WRONLY | O_EXCL;

    case 'w+':
      return O_TRUNC | O_CREAT | O_RDWR;
    case 'wx+': // Fall through.
    case 'xw+':
      return O_TRUNC | O_CREAT | O_RDWR | O_EXCL;

    case 'a':
      return O_APPEND | O_CREAT | O_WRONLY;
    case 'ax': // Fall through.
    case 'xa':
      return O_APPEND | O_CREAT | O_WRONLY | O_EXCL;
    case 'as': // Fall through.
    case 'sa':
      return O_APPEND | O_CREAT | O_WRONLY | O_SYNC;

    case 'a+':
      return O_APPEND | O_CREAT | O_RDWR;
    case 'ax+': // Fall through.
    case 'xa+':
      return O_APPEND | O_CREAT | O_RDWR | O_EXCL;
    case 'as+': // Fall through.
    case 'sa+':
      return O_APPEND | O_CREAT | O_RDWR | O_SYNC;
  }

  throw new ERR_INVALID_ARG_VALUE('flags', flags);
}

// Turns open(2)-style flags, as returned by stringToFlags, into the options
// cffs.open() takes.
export function flagsToOpenOptions(flags: number): OpenOptions {
  return {
    read: !(flags & O_WRONLY) || Boolean(flags & O_RDWR),
    write: Boolean(flags & (O_WRONLY | O_RDWR)),
    append: Boolean(flags & O_APPEND),
    create: Boolean(flags & O_CREAT),
    exclusive: Boolean(flags & O_EXCL),
    truncate: Boolean(flags & O_TRUNC),
    followSymlinks: true,
  };
}

export type Position = number | null | bigint;

// A null or -1 position reads at the fd's current position and moves it on.
// Node.js' read() validates its position like this, while write(), writev()
// and readv() take any position (see toFsPosition()).
export function validateReadPosition(
  position: unknown,
  name: string
): asserts position is Position {
  if (typeof position === 'number') {
    if (position === -1) return;
    validateUint32(position, name);
  } else if (typeof position === 'bigint') {
    if (position < -1n) {
      throw new ERR_OUT_OF_RANGE(name, '>= -1', position);
    }
  } else if (position !== null) {
    throw new ERR_INVALID_ARG_TYPE(
      name,
      ['integer', 'bigint', 'null'],
      position
    );
  }
}

// Turns any position other than a non-negative safe integer or bigint into
// null, which cffs.read() and cffs.write() take as the fd's current
// position. Node.js does the same for every number that isn't a safe
// integer, and for every other type.
export function toFsPosition(position: unknown): Position {
  if (typeof position === 'bigint') {
    return position < 0n ? null : position;
  }
  if (Number.isSafeInteger(position) && (position as number) >= 0) {
    return position as number;
  }
  return null;
}

export function getValidatedFd(fd: number, propName: string = 'fd'): number {
  if (Object.is(fd, -0)) {
    return 0;
  }

  validateInt32(fd, propName, 0);

  return fd;
}

export function validateBufferArray(
  buffers: unknown,
  propName: string = 'buffer'
): ArrayBufferView[] {
  if (!Array.isArray(buffers))
    throw new ERR_INVALID_ARG_TYPE(propName, 'ArrayBufferView[]', buffers);

  for (let i = 0; i < buffers.length; i++) {
    if (!isArrayBufferView(buffers[i]))
      throw new ERR_INVALID_ARG_TYPE(propName, 'ArrayBufferView[]', buffers);
  }

  return buffers as ArrayBufferView[];
}

// Our implementation of the Stats class differs a bit from Node.js' in that
// the one in Node.js uses the older function-style class. However, use of
// new fs.Stats(...) has been deprecated in Node.js for quite some time and
// users really aren't supposed to be trying to create their own Stats objects.
// Therefore, we intentionally use a class-style object here and make it an
// error to try to create your own Stats object using the constructor.
export class Stats {
  dev: number | bigint;
  ino: number | bigint;
  mode: number | bigint;
  nlink: number | bigint;
  uid: number | bigint;
  gid: number | bigint;
  rdev: number | bigint;
  size: number | bigint;
  blksize: number | bigint;
  blocks: number | bigint;
  atimeMs: number | bigint;
  mtimeMs: number | bigint;
  ctimeMs: number | bigint;
  birthtimeMs: number | bigint;
  atimeNs?: bigint;
  mtimeNs?: bigint;
  ctimeNs?: bigint;
  birthtimeNs?: bigint;
  atime: Date;
  mtime: Date;
  ctime: Date;
  birthtime: Date;

  constructor(badge: symbol, stat: InternalStat, options: { bigint: boolean }) {
    // The kBadge symbol is never exported for users. We use it as an internal
    // marker to ensure that only internal code can create a Stats object using
    // the constructor.
    if (badge !== kBadge) {
      throw new TypeError('Illegal constructor');
    }

    // All nodes are always readable
    this.mode = 0o444;
    if (stat.writable) {
      this.mode |= 0o222; // writable
    }

    if (stat.device) {
      this.mode |= S_IFCHR;
    } else {
      switch (stat.type) {
        case 'file':
          this.mode |= S_IFREG;
          break;
        case 'directory':
          this.mode |= S_IFDIR;
          break;
        case 'symlink':
          this.mode |= S_IFLNK;
          break;
      }
    }

    if (options.bigint) {
      this.dev = BigInt(stat.device);
      this.size = BigInt(stat.size);

      this.mode = BigInt(this.mode);
      this.atimeNs = 0n;
      this.mtimeNs = stat.lastModified;
      this.ctimeNs = stat.lastModified;
      this.birthtimeNs = stat.created;
      this.atimeMs = this.atimeNs / 1_000_000n;
      this.mtimeMs = this.mtimeNs / 1_000_000n;
      this.ctimeMs = this.ctimeNs / 1_000_000n;
      this.birthtimeMs = this.birthtimeNs / 1_000_000n;
      this.atime = new Date(Number(this.atimeMs));
      this.mtime = new Date(Number(this.mtimeMs));
      this.ctime = new Date(Number(this.ctimeMs));
      this.birthtime = new Date(Number(this.birthtimeMs));

      // We have no meaningful definition of these values.
      this.ino = 0n;
      this.nlink = 1n;
      this.uid = 0n;
      this.gid = 0n;
      this.rdev = 0n;
      this.blksize = 0n;
      this.blocks = 0n;
    } else {
      this.dev = Number(stat.device);
      this.size = stat.size;

      this.atimeMs = 0;
      this.mtimeMs = Number(stat.lastModified) / 1_000_000;
      this.ctimeMs = Number(stat.lastModified) / 1_000_000;
      this.birthtimeMs = Number(stat.created) / 1_000_000;
      this.atime = new Date(this.atimeMs);
      this.mtime = new Date(this.mtimeMs);
      this.ctime = new Date(this.ctimeMs);
      this.birthtime = new Date(this.birthtimeMs);

      // We have no meaningful definition of these values.
      this.ino = 0;
      this.nlink = 1;
      this.uid = 0;
      this.gid = 0;
      this.rdev = 0;
      this.blksize = 0;
      this.blocks = 0;
    }
  }

  isBlockDevice(): boolean {
    return (Number(this.mode) & S_IFMT) === S_IFBLK;
  }

  isCharacterDevice(): boolean {
    return (Number(this.mode) & S_IFMT) === S_IFCHR;
  }

  isDirectory(): boolean {
    return (Number(this.mode) & S_IFMT) === S_IFDIR;
  }

  isFIFO(): boolean {
    return (Number(this.mode) & S_IFMT) === S_IFIFO;
  }

  isFile(): boolean {
    return (Number(this.mode) & S_IFMT) === S_IFREG;
  }

  isSocket(): boolean {
    return (Number(this.mode) & S_IFMT) === S_IFSOCK;
  }

  isSymbolicLink(): boolean {
    return (Number(this.mode) & S_IFMT) === S_IFLNK;
  }
}
