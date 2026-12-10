'use strict';

import type { RuntimeClassHelpers } from '../runtime-class';

const { markAsInternalClass, removeToStringTagUnlessFlagged } =
  require('runtime-class') as RuntimeClassHelpers;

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
} = require('webstreams/transform');

const {
  IdentityTransformStream,
  FixedLengthStream,
} = require('webstreams/identity');

const { TextEncoderStream, TextDecoderStream } = require('webstreams/encoding');

const {
  CompressionStream,
  DecompressionStream,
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
};
