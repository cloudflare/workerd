'use strict';

import type { CompatFlags } from './compat';
import type { NativeStreamInternals } from './native';

const {
  FunctionPrototypeCall,
  ObjectCreate,
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectGetPrototypeOf,
  ObjectKeys,
} = primordials;

let installed = false;

// Installs `classes` as globals. As Web IDL has them, they are non-enumerable
// own properties of the global.
//
// cpp-compat (RS-46): without spec_compliant_streams, they go where
// JSG_NESTED_TYPE puts C++'s: on the global's prototype with all three
// attributes true, and, under spec_compliant_property_attributes, also on the
// global itself as above. See installGlobalNestedTypes() in main-post.ts.
function defineGlobalClasses(classes: { [name: string]: unknown }): void {
  const { cppCompat, specCompliantPropertyAttributes } =
    require('webstreams/compat') as CompatFlags;
  const names = ObjectKeys(classes);
  const define = (target: object, enumerable: boolean): void => {
    for (let i = 0; i < names.length; i++) {
      const name = names[i] as string;
      ObjectDefineProperty(target, name, {
        __proto__: null,
        configurable: true,
        enumerable,
        writable: true,
        value: classes[name],
      } as PropertyDescriptor);
    }
  };
  if (cppCompat) define(ObjectGetPrototypeOf(globalThis) as object, true);
  if (!cppCompat || specCompliantPropertyAttributes) define(globalThis, false);
}

// Without spec_compliant_streams, the controller and BYOB request classes
// are globals only under streams_enable_constructors, as JSG installs C++'s.
// Reads the flags; main-post.ts calls this.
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

  // In the order main-post.ts installs C++'s, which enumeration shows.
  defineGlobalClasses({
    ReadableStreamDefaultReader,
    ReadableStreamBYOBReader,
    ReadableStream,
    WritableStream,
    WritableStreamDefaultWriter,
    TransformStream,
    ByteLengthQueuingStrategy,
    CountQueuingStrategy,
    CompressionStream,
    DecompressionStream,
    TextEncoderStream,
    TextDecoderStream,
    FixedLengthStream,
    IdentityTransformStream,
  });
  // cpp-compat (RS-39, WS-20, ID-U11): C++ makes the controller and BYOB
  // request classes globals only under streams_enable_constructors.
  const { cppCompat, streamsEnableConstructors } =
    require('webstreams/compat') as CompatFlags;
  if (!cppCompat || streamsEnableConstructors) {
    defineGlobalClasses({
      ReadableStreamBYOBRequest,
      ReadableStreamDefaultController,
      ReadableByteStreamController,
      WritableStreamDefaultController,
      TransformStreamDefaultController,
    });
  }

  // Bootstrap the cpp exports module
  const cppExports = require('webstreams/cpp_exports');
  warmNativeBodyPath(ReadableStream, cppExports);

  // DigestStream subclasses WritableStream, so the C++ one inherits from the
  // wrong class once the TypeScript streams are installed. The replacement has
  // the attributes JSG_NESTED_TYPE installs (all three true), so the swap is
  // invisible to property introspection, and loads on first use.
  const { Crypto } = nativeOps('globals').getGlobalNestedTypes();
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

  // main-post.ts has put the C++ class on the global's prototype. Without
  // spec_compliant_streams, the TypeScript one takes its place there; with
  // it, that one goes on the global only.
  const { cppCompat } = require('webstreams/compat') as CompatFlags;
  if (!cppCompat) {
    delete (ObjectGetPrototypeOf(globalThis) as Record<string, unknown>)[
      'FileSystemWritableFileStream'
    ];
  }
  defineGlobalClasses({
    FileSystemWritableFileStream,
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
  defineGlobalClasses({
    ReadableStreamDrainingReader,
  });
}

module.exports = {
  installWebStreams,
  maybeInstallWebFileSystemStreams,
  maybeInstallDrainingReader,
};
