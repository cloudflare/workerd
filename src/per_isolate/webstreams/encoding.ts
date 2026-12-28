'use strict';

// TextEncoderStream and TextDecoderStream - WHATWG Encoding Standard
// stream wrappers, implemented purely in JS/TS over TextDecoder (the TS/Rust
// implementation when ts-text-decoder is enabled, else the captured C++
// TextDecoder) and nativeOps('encoding').TextEncoderUtil.encode. These are
// standard category-3 transforms (not elidable, not native-backed): the codec
// work dominates, and the readable side yields values (strings for TDS,
// Uint8Array for TES), not bytes - so they deliberately do NOT use the
// native-backed byte-stream path.
//
// The C++ stream wrappers these replace are legacy artifacts predating
// the per-isolate bootstrap; the codec primitives stay native (C++/Rust).

import type {
  ReadableStream as ReadableStreamType,
  WritableStream as WritableStreamType,
} from './types';
import type { CommonHelpers } from './common';
import type { CompatFlags } from './compat';
import type { Messages } from './messages';
import type { RuntimePrimordials } from '../runtime-primordials';
import type { SerializationHelpers } from '../serialization';
import type { TextDecoderHelpers } from '../text-decoder';

const {
  ObjectDefineProperties,
  ObjectFreeze,
  StringPrototypeCharCodeAt,
  StringPrototypeSlice,
  SymbolToStringTag,
  TypeError,
  getProtoGetter,
  uncurryThis,
} = primordials;

const runtimePrimordials: RuntimePrimordials = require('runtime-primordials');
const kCppTextDecoder: TextDecoderHelpers = {
  TextDecoder: runtimePrimordials.TextDecoder,
  TextDecoderDecode: runtimePrimordials.TextDecoderDecode,
  TextDecoderEncodingGet: runtimePrimordials.TextDecoderEncodingGet,
  TextDecoderFatalGet: runtimePrimordials.TextDecoderFatalGet,
  TextDecoderIgnoreBOMGet: runtimePrimordials.TextDecoderIgnoreBOMGet,
};

// text-decoder.ts is resolved on first use, so that it loads only once a
// TextDecoderStream is made.
let tsTextDecoder: TextDecoderHelpers | undefined;
function getTextDecoderHelpers(): TextDecoderHelpers {
  if (autogates['ts-text-decoder']) {
    if (tsTextDecoder === undefined) {
      const loaded: TextDecoderHelpers = require('text-decoder');
      tsTextDecoder = loaded;
    }
    return tsTextDecoder;
  }
  return kCppTextDecoder;
}

const { encode: encodeUtf8 } = nativeOps('encoding').TextEncoderUtil;
const { isArrayBuffer, isArrayBufferView, isSharedArrayBuffer } =
  nativeOps('types');

const {
  TransformStream,
  TransformStreamDefaultController,
} = require('webstreams/transform');
const {
  isActualObject,
  kEnumerable,
  kNullProtoObject,
  TransformerRecord,
  toStringTagProperty,
  legacyInstanceProperties,
  defineTransformSides,
} = require('webstreams/common') as CommonHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;
const { cppCompat, encoderSpecBackpressure, pedanticWpt } =
  require('webstreams/compat') as CompatFlags;
const { textDecoderChunkNotBufferSource } =
  require('webstreams/messages') as Messages;

// TextDecoderStream's options for every chunk's decode, made once.
const kDecodeStreamOptions = ObjectFreeze({
  __proto__: kNullProtoObject,
  stream: true,
}) as TextDecodeOptions;

const transformControllerEnqueue = uncurryThis(
  TransformStreamDefaultController.prototype.enqueue
) as (controller: object, chunk: unknown) => void;

// Capture TransformStream.prototype accessors at bootstrap time so
// internal reads do not go through the (user-patchable) prototype chain.
const transformStreamReadableGet = getProtoGetter<
  (stream: object) => ReadableStreamType<unknown>
>(TransformStream.prototype, 'readable');
const transformStreamWritableGet = getProtoGetter<
  (stream: object) => WritableStreamType<unknown>
>(TransformStream.prototype, 'writable');

let assertIsTextEncoderStream: (self: TextEncoderStream) => void;
let assertIsTextDecoderStream: (self: TextDecoderStream) => void;

// The transformer of an encoder's TransformStream. The implementation's own
// transforms are made from records, which the flags that govern a user's
// TransformStream leave standard. cpp-compat (EN-9, EN-10): C++ builds both
// encoders through its TransformStream constructor, so those flags apply:
// without transformstream_enable_standard_constructor, the encoder is an
// identity stream and the constructor warns; without
// streams_enable_constructors, it throws the ReadableStream constructor's
// Error. A null-prototype transformer, which is no record, meets them too.
function encoderTransformer(
  flush: (controller: object) => void,
  transform: (chunk: unknown, controller: object) => void
): object {
  if (cppCompat) return { __proto__: null, flush, transform };
  return new TransformerRecord(
    undefined, // cancel
    undefined, // expectedLength
    flush, // flush
    undefined, // readableType
    undefined, // start
    transform, // transform
    undefined // writableType
  );
}
// The readable strategy of an encoder's TransformStream. cpp-compat:
// without encoder_stream_spec_compliant_backpressure, C++ passes its
// TransformStream constructor an empty readable strategy, which gives the
// readable a high-water mark of 1 (TF-26), so the first write settles
// without a read.
function encoderReadableStrategy(): object | undefined {
  if (cppCompat && !encoderSpecBackpressure) return { __proto__: null };
  return undefined;
}

let isTextEncoderStream: (value: unknown) => boolean;
let isTextDecoderStream: (value: unknown) => boolean;

// ---------------------------------------------------------------------------
// TextEncoderStream
//
// Spec: https://encoding.spec.whatwg.org/#interface-textencoderstream
//
// Encodes strings to UTF-8. Stateful: a lone high surrogate at the end
// of a chunk is held and paired with the next chunk's leading low
// surrogate (spec section 10.1.1 "encode and enqueue a chunk"). If the stream
// closes with a pending high surrogate, it's replaced with U+FFFD.

class TextEncoderStream {
  #transform: InstanceType<typeof TransformStream>;
  #pendingHighSurrogate: string = '';

  static {
    isTextEncoderStream = (value) =>
      isActualObject(value) && #transform in value;
    assertIsTextEncoderStream = function (self: TextEncoderStream) {
      if (!isTextEncoderStream(self)) throw new TypeError('Illegal invocation');
    };
  }

  constructor() {
    markUncloneable(this);
    const self = this;
    const transform = (chunk: unknown, controller: object): void => {
      // Spec: "encode and enqueue a chunk" ToString-coerces the input.
      // Template literal = ToString exactly: user toString honored for
      // objects, TypeError for symbols (String() would stringify them).
      const str = typeof chunk === 'string' ? chunk : `${chunk}`;
      const text = self.#pendingHighSurrogate + str;
      const len = text.length;
      if (len === 0) return;

      // Check if the last code unit is a lone high surrogate
      // (0xD800-0xDBFF). If so, hold it for the next chunk.
      const last = StringPrototypeCharCodeAt(text, len - 1) as number;
      if (last >= 0xd800 && last <= 0xdbff) {
        self.#pendingHighSurrogate = StringPrototypeSlice(
          text,
          len - 1
        ) as string;
        const prefix = StringPrototypeSlice(text, 0, len - 1) as string;
        if (prefix.length > 0) {
          transformControllerEnqueue(controller, encodeUtf8(prefix));
        }
      } else {
        self.#pendingHighSurrogate = '';
        transformControllerEnqueue(controller, encodeUtf8(text));
      }
    };
    const flush = (controller: object): void => {
      // A pending high surrogate at end-of-stream is replaced with
      // U+FFFD (the replacement character).
      if (self.#pendingHighSurrogate !== '') {
        transformControllerEnqueue(controller, encodeUtf8('\uFFFD'));
        self.#pendingHighSurrogate = '';
      }
    };
    this.#transform = new TransformStream(
      encoderTransformer(flush, transform),
      undefined,
      encoderReadableStrategy()
    );
    if (legacyInstanceProperties) {
      defineTransformSides(
        this,
        transformStreamReadableGet(this.#transform),
        transformStreamWritableGet(this.#transform)
      );
    }
  }

  get encoding(): string {
    assertIsTextEncoderStream(this);
    return 'utf-8';
  }

  get readable(): ReadableStreamType<Uint8Array> {
    assertIsTextEncoderStream(this);
    return transformStreamReadableGet(
      this.#transform
    ) as ReadableStreamType<Uint8Array>;
  }

  get writable(): WritableStreamType<string> {
    assertIsTextEncoderStream(this);
    return transformStreamWritableGet(
      this.#transform
    ) as WritableStreamType<string>;
  }
}

// ---------------------------------------------------------------------------
// TextDecoderStream
//
// Spec: https://encoding.spec.whatwg.org/#interface-textdecoderstream
//
// Decodes bytes to strings. Wraps a stateful TextDecoder with
// {stream: true} in transform and a final decode() in flush to catch
// incomplete multi-byte sequences.

interface TextDecoderStreamOptions {
  fatal?: boolean;
  ignoreBOM?: boolean;
}

// cpp-compat (EN-1): C++ takes a present options bag, null included, as a
// dictionary whose `fatal` defaults to true, or to false under pedantic_wpt;
// without a bag both options default to false, as in the spec. It reads
// `fatal`, then `ignoreBOM`, once each. A bag that is not an object goes to
// the decoder, which rejects it. A function is an object here, as to JSG.
function cppDecoderOptions(options: unknown): unknown {
  if (options === undefined) return undefined;
  if (
    options !== null &&
    typeof options !== 'function' &&
    !isActualObject(options)
  ) {
    return options;
  }
  const bag = options as TextDecoderStreamOptions | null;
  const fatal = bag === null ? undefined : bag.fatal;
  const ignoreBOM = bag === null ? undefined : bag.ignoreBOM;
  return {
    __proto__: kNullProtoObject,
    fatal: fatal === undefined ? !pedanticWpt : fatal,
    ignoreBOM,
  };
}

class TextDecoderStream {
  #transform: InstanceType<typeof TransformStream>;
  #decoder: TextDecoder;

  static {
    isTextDecoderStream = (value) => isActualObject(value) && #decoder in value;
    assertIsTextDecoderStream = function (self: TextDecoderStream) {
      if (!isTextDecoderStream(self)) throw new TypeError('Illegal invocation');
    };
  }

  constructor(label: string = 'utf-8', options?: TextDecoderStreamOptions) {
    markUncloneable(this);
    const { TextDecoder, TextDecoderDecode } = getTextDecoderHelpers();
    // Converted before the options are read, as C++ converts its arguments.
    if (cppCompat) label = `${label}`;
    const decoder = new TextDecoder(
      label,
      (cppCompat ? cppDecoderOptions(options) : options) as
        TextDecoderStreamOptions | undefined
    );
    this.#decoder = decoder;

    const transform = (chunk: unknown, controller: object): void => {
      // The writable accepts an AllowSharedBufferSource (Encoding
      // Standard), so a bare SharedArrayBuffer decodes like an
      // ArrayBuffer. cpp-compat (EN-8): C++ refuses a bare
      // SharedArrayBuffer, though it decodes a view of one.
      if (
        !isArrayBufferView(chunk) &&
        !isArrayBuffer(chunk) &&
        (cppCompat || !isSharedArrayBuffer(chunk))
      ) {
        // cpp-compat (EN-4): C++'s text.
        throw new TypeError(textDecoderChunkNotBufferSource);
      }
      const decoded = TextDecoderDecode(
        decoder,
        chunk as BufferSource,
        kDecodeStreamOptions
      );
      if (decoded.length > 0) {
        transformControllerEnqueue(controller, decoded);
      }
    };
    const flush = (controller: object): void => {
      // Final decode: flushes any incomplete multi-byte sequences.
      // In fatal mode this throws if the sequence is incomplete.
      const decoded = TextDecoderDecode(decoder);
      if (decoded.length > 0) {
        transformControllerEnqueue(controller, decoded);
      }
    };
    this.#transform = new TransformStream(
      encoderTransformer(flush, transform),
      undefined,
      encoderReadableStrategy()
    );
    if (legacyInstanceProperties) {
      defineTransformSides(
        this,
        transformStreamReadableGet(this.#transform),
        transformStreamWritableGet(this.#transform)
      );
    }
  }

  get encoding(): string {
    assertIsTextDecoderStream(this);
    return getTextDecoderHelpers().TextDecoderEncodingGet(this.#decoder);
  }

  get fatal(): boolean {
    assertIsTextDecoderStream(this);
    return getTextDecoderHelpers().TextDecoderFatalGet(this.#decoder);
  }

  get ignoreBOM(): boolean {
    assertIsTextDecoderStream(this);
    return getTextDecoderHelpers().TextDecoderIgnoreBOMGet(this.#decoder);
  }

  get readable(): ReadableStreamType<string> {
    assertIsTextDecoderStream(this);
    return transformStreamReadableGet(
      this.#transform
    ) as ReadableStreamType<string>;
  }

  get writable(): WritableStreamType<BufferSource> {
    assertIsTextDecoderStream(this);
    return transformStreamWritableGet(
      this.#transform
    ) as WritableStreamType<BufferSource>;
  }
}

ObjectDefineProperties(TextEncoderStream.prototype, {
  __proto__: kNullProtoObject,
  encoding: kEnumerable,
  readable: kEnumerable,
  writable: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('TextEncoderStream'),
});

ObjectDefineProperties(TextDecoderStream.prototype, {
  __proto__: kNullProtoObject,
  encoding: kEnumerable,
  fatal: kEnumerable,
  ignoreBOM: kEnumerable,
  readable: kEnumerable,
  writable: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('TextDecoderStream'),
});

module.exports = {
  TextEncoderStream,
  TextDecoderStream,
  isTextEncoderStream,
  isTextDecoderStream,
};
