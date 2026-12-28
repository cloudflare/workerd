'use strict';

import type { CommonHelpers } from './common';
import type { CompatFlags } from './compat';
import type { RuntimeClassHelpers } from '../runtime-class';

const {
  ObjectDefineProperties,
  ObjectDefineProperty,
  ReflectDeleteProperty,
  SymbolToStringTag,
  TypeError,
} = primordials;

const { markAsInternalClass, removeToStringTagUnlessFlagged } =
  require('runtime-class') as RuntimeClassHelpers;
const { cppCompat, setToStringTag, specCompliantPropertyAttributes } =
  require('webstreams/compat') as CompatFlags;
const { legacyInstanceProperties } =
  require('webstreams/common') as CommonHelpers;

const {
  ReadableStream,
  ReadableStreamDefaultReader,
  ReadableStreamBYOBReader,
  ReadableStreamDefaultController,
  ReadableByteStreamController,
  ReadableStreamBYOBRequest,
  ReadableStreamDrainingReader,
  ReadableStreamAsyncIteratorPrototype,
} = require('webstreams/readable');

const {
  ByteLengthQueuingStrategy,
  CountQueuingStrategy,
} = require('webstreams/strategies');

const {
  WritableStream,
  WritableStreamDefaultWriter,
  WritableStreamDefaultController,
} = require('webstreams/writable');

const {
  TransformStream,
  TransformStreamDefaultController,
  inheritTransformStream,
} = require('webstreams/transform');

const {
  IdentityTransformStream,
  FixedLengthStream,
  isIdentityTransformStream,
} = require('webstreams/identity');

const {
  TextEncoderStream,
  TextDecoderStream,
  isTextEncoderStream,
  isTextDecoderStream,
} = require('webstreams/encoding');

const {
  CompressionStream,
  DecompressionStream,
  isCompressionStream,
  isDecompressionStream,
} = require('webstreams/compression');

// JSG marks every runtime class as one, so that tools such as Miniflare can
// recognize it; see markAsRuntimeClass(). These classes stand in for C++ ones
// and carry the mark too. ReadableStreamDrainingReader stands in for none.
const kRuntimeClasses = [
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
];
for (let i = 0; i < kRuntimeClasses.length; i++) {
  markAsInternalClass(kRuntimeClasses[i].prototype);
}

// Without set_tostring_tag, JSG gives none of the classes these stand in for
// a Symbol.toStringTag, nor the C++ async iterator, so this removes theirs.
// It reads the flags, which these modules load before, so main-post.ts calls
// it.
function removeToStringTagsUnlessFlagged(): void {
  for (let i = 0; i < kRuntimeClasses.length; i++) {
    removeToStringTagUnlessFlagged(kRuntimeClasses[i].prototype);
  }
  removeToStringTagUnlessFlagged(ReadableStreamAsyncIteratorPrototype);
}

// Without spec_compliant_streams, gives the classes the shapes JSG gives the
// C++ ones. It reads the flags, so main-post.ts calls it, after
// removeToStringTagsUnlessFlagged().
function matchCppClassShapesUnlessSpecCompliant(): void {
  if (!cppCompat) return;
  // cpp-compat (RS-13): JSG's async iterator is a resource type, whose
  // prototype has a constructor, which throws as JSG's do for a class with
  // none, and, under set_tostring_tag, a writable tag that names the class.
  const proto = ReadableStreamAsyncIteratorPrototype as object;
  const ReadableStreamAsyncIterator = function (): never {
    throw new TypeError('Illegal constructor');
  };
  ObjectDefineProperties(ReadableStreamAsyncIterator, {
    __proto__: null,
    name: { __proto__: null, value: 'ReadableStreamAsyncIterator' },
    prototype: { __proto__: null, value: proto, writable: false },
  });
  ObjectDefineProperty(proto, 'constructor', {
    __proto__: null,
    value: ReadableStreamAsyncIterator,
    writable: true,
    enumerable: false,
    configurable: true,
  });
  if (setToStringTag) {
    ObjectDefineProperty(proto, SymbolToStringTag, {
      __proto__: null,
      value: 'ReadableStreamAsyncIterator',
      writable: true,
      enumerable: false,
      configurable: true,
    });
  }
  // cpp-compat (ID-4, ID-5, CP-5, EN-2, EN-3): C++ derives these from
  // TransformStream. FixedLengthStream follows IdentityTransformStream.
  inheritTransformStream(IdentityTransformStream, isIdentityTransformStream);
  inheritTransformStream(TextEncoderStream, isTextEncoderStream);
  inheritTransformStream(TextDecoderStream, isTextDecoderStream);
  inheritTransformStream(CompressionStream, isCompressionStream);
  inheritTransformStream(DecompressionStream, isDecompressionStream);
  // cpp-compat (CP-6): JSG's constructors declare no parameters, unless
  // spec_compliant_property_attributes gives them their required-argument
  // count, the classes' own length.
  if (!specCompliantPropertyAttributes) {
    ObjectDefineProperty(CompressionStream, 'length', {
      __proto__: null,
      value: 0,
    });
    ObjectDefineProperty(DecompressionStream, 'length', {
      __proto__: null,
      value: 0,
    });
  }
  if (legacyInstanceProperties) {
    // cpp-compat: without workers_api_getters_setters_on_prototype, these
    // attributes are own properties of each instance, which the classes
    // define, and no prototype has them (see legacyInstanceProperties). By
    // now every module has captured the getters it uses.
    ReflectDeleteProperty(ReadableStream.prototype, 'locked');
    ReflectDeleteProperty(ReadableStreamDefaultReader.prototype, 'closed');
    ReflectDeleteProperty(ReadableStreamBYOBReader.prototype, 'closed');
    ReflectDeleteProperty(WritableStream.prototype, 'locked');
    ReflectDeleteProperty(WritableStreamDefaultWriter.prototype, 'closed');
    ReflectDeleteProperty(WritableStreamDefaultWriter.prototype, 'ready');
    ReflectDeleteProperty(WritableStreamDefaultWriter.prototype, 'desiredSize');
    ReflectDeleteProperty(TransformStream.prototype, 'readable');
    ReflectDeleteProperty(TransformStream.prototype, 'writable');
  }
}

module.exports = {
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
  // Internal-only reader (the C++ bridge's bulk-read surface). Installed on
  // globalThis by main-post.ts ONLY under the internal-testing
  // expose_draining_reader flag, for exercising expectedLength pass-through
  // and draining reads from JS tests.
  ReadableStreamDrainingReader,
  removeToStringTagsUnlessFlagged,
  matchCppClassShapesUnlessSpecCompliant,
};
