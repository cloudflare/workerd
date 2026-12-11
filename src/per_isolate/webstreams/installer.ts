'use strict';

import type { NativeStreamInternals } from './native';

const { FunctionPrototypeCall, ObjectCreate, ObjectDefineProperties } =
  primordials;

let installed = false;

function getDescriptor(value: unknown) {
  return {
    __proto__: null,
    configurable: true,
    enumerable: false,
    writable: true,
    value,
  };
}

function installWebStreams() {
  if (installed) return;

  const {
    ReadableStream,
    ReadableStreamDefaultReader,
    ReadableStreamBYOBReader,
    ReadableStreamDefaultController,
    ReadableByteStreamController,
    ReadableStreamBYOBRequest,
    ByteLengthQueuingStrategy,
    CountQueuingStrategy,
    WritableStream,
    WritableStreamDefaultWriter,
    WritableStreamDefaultController,
    TransformStream,
    TransformStreamDefaultController,
    IdentityTransformStream,
    FixedLengthStream,
    TextEncoderStream,
    TextDecoderStream,
    CompressionStream,
    DecompressionStream,
  } = require('webstreams/streams');

  ObjectDefineProperties(globalThis, {
    __proto__: null,
    ReadableStream: getDescriptor(ReadableStream),
    ReadableStreamDefaultReader: getDescriptor(ReadableStreamDefaultReader),
    ReadableStreamBYOBReader: getDescriptor(ReadableStreamBYOBReader),
    ReadableStreamDefaultController: getDescriptor(
      ReadableStreamDefaultController
    ),
    ReadableByteStreamController: getDescriptor(ReadableByteStreamController),
    ReadableStreamBYOBRequest: getDescriptor(ReadableStreamBYOBRequest),
    ByteLengthQueuingStrategy: getDescriptor(ByteLengthQueuingStrategy),
    CountQueuingStrategy: getDescriptor(CountQueuingStrategy),
    WritableStream: getDescriptor(WritableStream),
    WritableStreamDefaultWriter: getDescriptor(WritableStreamDefaultWriter),
    WritableStreamDefaultController: getDescriptor(
      WritableStreamDefaultController
    ),
    TransformStream: getDescriptor(TransformStream),
    TransformStreamDefaultController: getDescriptor(
      TransformStreamDefaultController
    ),
    IdentityTransformStream: getDescriptor(IdentityTransformStream),
    FixedLengthStream: getDescriptor(FixedLengthStream),
    TextEncoderStream: getDescriptor(TextEncoderStream),
    TextDecoderStream: getDescriptor(TextDecoderStream),
    CompressionStream: getDescriptor(CompressionStream),
    DecompressionStream: getDescriptor(DecompressionStream),
  });

  // Bootstrap the cpp exports module
  const cppExports = require('webstreams/cpp_exports');
  warmNativeBodyPath(ReadableStream, cppExports);

  // DigestStream subclasses WritableStream, so the C++ one inherits from the
  // wrong class once the TypeScript streams are installed. The replacement has
  // the attributes JSG_NESTED_TYPE installs (all three true), so the swap is
  // invisible to property introspection, and loads on first use.
  const { Crypto } = globalThis as unknown as {
    Crypto: { prototype: object };
  };
  nativeOps('bootstrap').defineLazyDataProperty(
    Crypto.prototype,
    'DigestStream',
    'crypto/digest-stream',
    true
  );

  installed = true;
}

// V8 compiles a function the first time it runs. Without this, the first
// request in each isolate that returns a Response with a string or buffer
// body would compile the functions below, and that CPU time counts against
// the Worker's CPU limit. Running the path once here compiles them at
// isolate startup instead. For such a body, C++ constructs a native-backed
// stream (newBackingStream() in js-readable-stream.c++). Sending it checks the
// stream, reading its source for the length and encoding of a compressed
// response, and pumpTo() then extracts the source to pump it in C++. This
// makes the same calls, over a source that is never read: extraction neither
// pulls nor cancels it. A startup snapshot is created keeping compiled code
// (FunctionCodeHandling::kKeep), so this also covers isolates restored from
// one.
function warmNativeBodyPath(
  ReadableStream: new (source: object) => { [key: symbol]: unknown },
  cppExports: {
    getReadableStreamIsDisturbed: (stream: object) => boolean;
    getReadableStreamExpectedLength: (stream: object) => unknown;
    getReadableStreamNativeSource: (stream: object) => unknown;
    isReadableStreamLocked: (stream: object) => boolean;
  }
) {
  const {
    nativeStreamInternals,
  }: {
    nativeStreamInternals: NativeStreamInternals;
  } = require('webstreams/native');
  const { kNativeSource, kExtractNativeSource } = nativeStreamInternals;
  const source: {
    [key: symbol]: unknown;
    pull?: () => void;
    cancel?: () => void;
    expectedLength?: bigint;
  } = ObjectCreate(null);
  source.pull = () => {};
  source.cancel = () => {};
  source.expectedLength = 0n;
  source[kNativeSource] = true;
  const stream = new ReadableStream(source);
  cppExports.getReadableStreamIsDisturbed(stream);
  cppExports.getReadableStreamExpectedLength(stream);
  cppExports.getReadableStreamNativeSource(stream);
  cppExports.isReadableStreamLocked(stream);
  const extract = stream[kExtractNativeSource];
  if (typeof extract !== 'function') {
    throw new TypeError('A native-backed ReadableStream has no extractor');
  }
  FunctionPrototypeCall(extract, stream);
}

// FileSystemWritableFileStream is the other WritableStream subclass, and has
// the same problem DigestStream does. Its instances come from
// FileSystemFileHandle.createWritable() rather than a constructor, so both the
// global and that method have to be replaced for the swap to take effect.
//
// The web file system is opt-in, so these globals only exist under
// enable_web_file_system; without it there is nothing to replace. That makes
// this depend on the flags, so only main-post.ts calls it, after
// installWebStreams().
function maybeInstallWebFileSystemStreams() {
  const { FileSystemFileHandle, FileSystemWritableFileStream: NativeStream } =
    globalThis as unknown as {
      FileSystemFileHandle?: { prototype: object };
      FileSystemWritableFileStream?: unknown;
    };
  if (FileSystemFileHandle === undefined || NativeStream === undefined) {
    return;
  }

  const {
    FileSystemWritableFileStream,
    createWritable,
  } = require('webfs/writable-file-stream');

  ObjectDefineProperties(globalThis, {
    __proto__: null,
    FileSystemWritableFileStream: getDescriptor(FileSystemWritableFileStream),
  });

  // The attributes match what JSG_METHOD installs (all three true), so the
  // swap is invisible to property introspection.
  ObjectDefineProperties(FileSystemFileHandle.prototype, {
    __proto__: null,
    createWritable: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: createWritable,
    },
  });
}

// Internal-only: expose the DrainingReader for testing expectedLength
// pass-through (Content-Length integration). Gated by a separate
// experimental flag that may never lose its experimental annotation.
function maybeInstallDrainingReader() {
  if (!nativeOps('bootstrap').getCompatFlags()['expose_draining_reader'])
    return;

  const { ReadableStreamDrainingReader } = require('webstreams/streams');
  ObjectDefineProperties(globalThis, {
    __proto__: null,
    ReadableStreamDrainingReader: getDescriptor(ReadableStreamDrainingReader),
  });
}

module.exports = {
  installWebStreams,
  maybeInstallWebFileSystemStreams,
  maybeInstallDrainingReader,
};
