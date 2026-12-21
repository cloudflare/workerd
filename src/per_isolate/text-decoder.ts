'use strict';

// The global TextDecoder, installed by main-post.ts under the TS_TEXT_DECODER
// autogate in place of the C++ class (api/encoding.h).
//
// This module is the WebIDL layer: the receiver checks and the argument
// conversions, in the C++ class's order and with its messages. The static
// methods of nativeOps('encoding').TextDecoderUtil
// (src/rust/encoding/text_decoder.rs) resolve labels and decode.
//
// DIFFERENCES FROM THE C++ IMPLEMENTATION
//
// - The constructor's `prototype` is non-writable even without
//   immutable_api_prototypes, and `constructor` is the prototype's first
//   property rather than the last of its members. Calling the constructor
//   without `new` throws the language's TypeError rather than JSG's, and
//   util.inspect() shows the constructor as a class.
// - Under workers_api_getters_setters_on_prototype, assigning to `encoding`,
//   `fatal`, or `ignoreBOM` in strict mode throws V8's TypeError for a
//   property with only a getter, rather than the one for a read-only property,
//   and the getters are non-constructible with no `prototype` property,
//   matching Web IDL rather than JSG's FunctionTemplate getters.
// - Non-CJK decoding off the fast paths (non-ASCII UTF-8, UTF-16, and
//   single-byte encodings other than windows-1252 and x-user-defined) moves
//   from ICU to encoding_rs. TS TextDecoderStream (webstreams/encoding.ts),
//   EventSource, and urlencoded use this TextDecoder when TS_TEXT_DECODER is
//   enabled; only the legacy C++ TextDecoderStream (when ts-web-streams is
//   off) keeps the C++ decoder.
// - After a non-flush fatal UTF-16 streaming error (for example, a pending
//   lead surrogate followed by a BMP code unit), the Rust decoder resets its
//   internal UTF-16 state (while preserving `bom_seen`) so subsequent aligned
//   chunks decode cleanly. C++ ICU can retain a partial byte from the failed
//   UTF-16BE code unit and misalign later chunks. Similarly, on a fresh fatal
//   streaming UTF-16LE decoder, an initial even-length lone trail surrogate
//   leaves BOM detection pending so the next chunk's leading BOM is stripped,
//   whereas C++'s UTF-16LE fast path marks `bomSeen` before throwing.
// - Decoding a stale fixed-length `SharedArrayBuffer` retained across
//   `WebAssembly.Memory.grow()` uses the buffer's JS `byteLength` (both with
//   and without options), rather than C++ JSG's grown backing-store length.
//
// C++ BEHAVIOUR COPIED ON PURPOSE
//
// - Without text_decoder_replace_surrogates, a streaming (non-flush) UTF-16LE
//   chunk that takes the fast path (even length, nothing pending from an
//   earlier chunk) replaces lone surrogates with U+FFFD, or throws when
//   fatal, if its last code unit has bit 0x400 clear, and passes them
//   through otherwise. A chunk that follows pending state always replaces
//   them, as in C++. See icu_is_surrogate_lead() in text_decoder.rs.

import type { RuntimeClassHelpers } from './runtime-class';
import type { SerializationHelpers } from './serialization';

const {
  ObjectDefineProperties,
  RangeError: RangeErrorCtor,
  SafeMap,
  TypeError: TypeErrorCtor,
  TypedArrayPrototypeGetByteLength,
  Uint8Array: Uint8ArrayCtor,
  uncurryThis,
} = primordials;

const { isArrayBuffer, isArrayBufferView, isSharedArrayBuffer } =
  nativeOps('types');

const textDecoderUtil = nativeOps('encoding').TextDecoderUtil;
if (textDecoderUtil === undefined) {
  throw new TypeErrorCtor('TextDecoderUtil is not available');
}
const {
  FLAG_FATAL: kFlagFatal,
  FLAG_IGNORE_BOM: kFlagIgnoreBom,
  FLAG_REPLACE_SURROGATES: kFlagReplaceSurrogates,
  FLAG_LEGACY_CJK: kFlagLegacyCjk,
  resolveLabel: nativeResolveLabel,
  encodingName: nativeEncodingName,
  decode: nativeDecode,
  createState: nativeCreateState,
} = textDecoderUtil;

type TextDecoderStateHandle = ReturnType<typeof nativeCreateState>;

const { kIllegalInvocation, markAsRuntimeClass, setNameAndLength } =
  require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;

const compatFlags = nativeOps('bootstrap').getCompatFlags();

const kSpecCompliantPropertyAttributes =
  compatFlags['spec_compliant_property_attributes'] === true;

// `encoding`, `fatal`, and `ignoreBOM` are own properties of each instance
// unless workers_api_getters_setters_on_prototype, as JSG places them.
const kInstanceProperty =
  compatFlags['workers_api_getters_setters_on_prototype'] !== true;

const kReplaceSurrogates =
  compatFlags['text_decoder_replace_surrogates'] === true;
const kCjkDecoder = compatFlags['text_decoder_cjk_decoder'] === true;

const utf8Id = nativeResolveLabel('utf-8');
if (utf8Id === undefined) {
  throw new TypeErrorCtor('Failed to resolve utf-8 encoding');
}
const kUtf8Id = utf8Id;

// Lazily populated map from encodingId to its canonical lowercase name, so
// repeated non-UTF-8 constructors reuse one V8 string without duplicating the
// 39-entry table in JS.
const kResolvedNames: Map<number, string> = new SafeMap();
kResolvedNames.set(kUtf8Id, 'utf-8');

const kInvalidCtorOptions =
  "Failed to construct 'TextDecoder': constructor parameter 2 is not of " +
  "type 'ConstructorOptions'.";
const kInvalidDecodeInput =
  "Failed to execute 'decode' on 'TextDecoder': parameter 1 is not of " +
  "type 'BufferSource or ArrayBuffer or ArrayBufferView'.";
const kInvalidDecodeOptions =
  "Failed to execute 'decode' on 'TextDecoder': parameter 2 is not of " +
  "type 'DecodeOptions'.";

let internalGetEncoding: (decoder: TextDecoder) => string;
let internalGetFatal: (decoder: TextDecoder) => boolean;
let internalGetIgnoreBOM: (decoder: TextDecoder) => boolean;
let internalDecode: (
  decoder: TextDecoder,
  input?: BufferSource,
  options?: TextDecodeOptions
) => string;

class TextDecoder {
  #encodingId: number;
  #encoding: string;
  #fatal: boolean;
  #ignoreBOM: boolean;
  #flags: number;
  // Lazily created on first streaming decode and reused across streams so
  // repeated streaming calls do not re-allocate the native wrapper. Its Rust
  // SnapshotTransfer allows idle instances across startup snapshots and refuses
  // mid-stream ones, matching C++ TextDecoder::snapshotClone().
  #state: TextDecoderStateHandle | undefined = undefined;
  #inStream = false;

  static #require(receiver: unknown): TextDecoder {
    if (
      ((typeof receiver !== 'object' || receiver === null) &&
        typeof receiver !== 'function') ||
      !(#encodingId in receiver)
    ) {
      throw new TypeErrorCtor(kIllegalInvocation);
    }
    return receiver;
  }

  constructor(label?: unknown, options?: unknown) {
    // Convert arguments in JSG's order: label (ToString), then options struct,
    // before validating the label.
    const rawLabel = label === undefined ? undefined : `${label}`;

    // Web IDL converts null, like undefined, to an empty dictionary.
    let fatal = false;
    let ignoreBOM = false;
    if (options !== undefined && options !== null) {
      if (typeof options !== 'object' && typeof options !== 'function') {
        throw new TypeErrorCtor(kInvalidCtorOptions);
      }
      fatal = !!(options as { fatal?: unknown }).fatal;
      ignoreBOM = !!(options as { ignoreBOM?: unknown }).ignoreBOM;
    }

    let encodingId: number;
    let encoding: string;
    if (
      rawLabel === undefined ||
      rawLabel === 'utf-8' ||
      rawLabel === 'UTF-8' ||
      rawLabel === 'utf8'
    ) {
      encodingId = kUtf8Id;
      encoding = 'utf-8';
    } else {
      const resolvedId = nativeResolveLabel(rawLabel);
      if (resolvedId === undefined) {
        throw new RangeErrorCtor(`"${rawLabel}" is not a valid encoding.`);
      }
      encodingId = resolvedId;
      const cachedName = kResolvedNames.get(encodingId);
      if (cachedName !== undefined) {
        encoding = cachedName;
      } else {
        encoding = nativeEncodingName(encodingId);
        kResolvedNames.set(encodingId, encoding);
      }
    }

    this.#encodingId = encodingId;
    this.#encoding = encoding;
    this.#fatal = fatal;
    this.#ignoreBOM = ignoreBOM;
    this.#flags =
      (fatal ? kFlagFatal : 0) |
      (ignoreBOM ? kFlagIgnoreBom : 0) |
      (kReplaceSurrogates ? kFlagReplaceSurrogates : 0) |
      (kCjkDecoder ? 0 : kFlagLegacyCjk);

    markUncloneable(this);
    if (kInstanceProperty) {
      // Match C++ JSG_READONLY_INSTANCE_PROPERTY order: V8's
      // ObjectTemplate::SetNativeDataProperty prepends properties in reverse
      // registration order.
      ObjectDefineProperties(this, {
        __proto__: null,
        ignoreBOM: {
          __proto__: null,
          value: ignoreBOM,
          writable: false,
          enumerable: true,
          configurable: true,
        },
        fatal: {
          __proto__: null,
          value: fatal,
          writable: false,
          enumerable: true,
          configurable: true,
        },
        encoding: {
          __proto__: null,
          value: encoding,
          writable: false,
          enumerable: true,
          configurable: true,
        },
      });
    }
  }

  decode(input?: unknown, options?: unknown): string {
    TextDecoder.#require(this);

    // Validate input type before converting options, without reading an
    // ArrayBuffer/view's bytes yet so an options getter that detaches it leaves
    // empty input.
    let bareSab: SharedArrayBuffer | undefined;
    if (
      input !== undefined &&
      !isArrayBufferView(input) &&
      !isArrayBuffer(input)
    ) {
      if (isSharedArrayBuffer(input)) {
        bareSab = input;
      } else {
        throw new TypeErrorCtor(kInvalidDecodeInput);
      }
    }

    let stream = false;
    if (options !== undefined && options !== null) {
      if (typeof options !== 'object' && typeof options !== 'function') {
        throw new TypeErrorCtor(kInvalidDecodeOptions);
      }
      // Capture a fixed-length view before options.stream can grow the buffer.
      if (bareSab !== undefined) {
        input = new Uint8ArrayCtor(
          bareSab,
          0,
          TypedArrayPrototypeGetByteLength(new Uint8ArrayCtor(bareSab))
        );
      }
      stream = !!(options as { stream?: unknown }).stream;
    }

    if (!stream && !this.#inStream) {
      return nativeDecode(this.#encodingId, this.#flags, input);
    }

    let state = this.#state;
    if (state === undefined) {
      state = nativeCreateState(this.#encodingId, this.#flags);
      this.#state = state;
    }
    if (!stream) {
      // Clear #inStream before flushing so even a fatal throw leaves the
      // decoder idle (matching state.reset() in Rust).
      this.#inStream = false;
      return state.decode(input, true);
    }
    this.#inStream = true;
    return state.decode(input, false);
  }

  // Match JSG's prototype layout: enumerable members, JSG's names and lengths
  // (getters have empty names unless spec_compliant_property_attributes), and
  // runtime class marks.
  static {
    setNameAndLength(TextDecoder, 'TextDecoder', 0);
    setNameAndLength(TextDecoder.prototype.decode, 'decode', 0);
    ObjectDefineProperties(TextDecoder.prototype, {
      __proto__: null,
      decode: { __proto__: null, enumerable: true },
    });
    if (!kInstanceProperty) {
      // Concise methods are non-constructible and have no .prototype, matching Web IDL and
      // other per-isolate classes.
      const { getEncoding, getFatal, getIgnoreBOM } = {
        getEncoding(this: unknown): string {
          return TextDecoder.#require(this).#encoding;
        },
        getFatal(this: unknown): boolean {
          return TextDecoder.#require(this).#fatal;
        },
        getIgnoreBOM(this: unknown): boolean {
          return TextDecoder.#require(this).#ignoreBOM;
        },
      };
      setNameAndLength(
        getEncoding,
        kSpecCompliantPropertyAttributes ? 'get encoding' : '',
        0
      );
      setNameAndLength(
        getFatal,
        kSpecCompliantPropertyAttributes ? 'get fatal' : '',
        0
      );
      setNameAndLength(
        getIgnoreBOM,
        kSpecCompliantPropertyAttributes ? 'get ignoreBOM' : '',
        0
      );
      ObjectDefineProperties(TextDecoder.prototype, {
        __proto__: null,
        encoding: {
          __proto__: null,
          get: getEncoding,
          enumerable: true,
          configurable: true,
        },
        fatal: {
          __proto__: null,
          get: getFatal,
          enumerable: true,
          configurable: true,
        },
        ignoreBOM: {
          __proto__: null,
          get: getIgnoreBOM,
          enumerable: true,
          configurable: true,
        },
      });
    }
    markAsRuntimeClass(TextDecoder.prototype, 'TextDecoder');
    internalGetEncoding = (decoder: TextDecoder): string => decoder.#encoding;
    internalGetFatal = (decoder: TextDecoder): boolean => decoder.#fatal;
    internalGetIgnoreBOM = (decoder: TextDecoder): boolean =>
      decoder.#ignoreBOM;
    internalDecode = uncurryThis(TextDecoder.prototype.decode);
  }
}

export interface TextDecoderHelpers {
  TextDecoder: new (
    label?: string,
    options?: TextDecoderOptions
  ) => globalThis.TextDecoder;
  TextDecoderDecode: (
    decoder: globalThis.TextDecoder,
    input?: BufferSource,
    options?: TextDecodeOptions
  ) => string;
  TextDecoderEncodingGet: (decoder: globalThis.TextDecoder) => string;
  TextDecoderFatalGet: (decoder: globalThis.TextDecoder) => boolean;
  TextDecoderIgnoreBOMGet: (decoder: globalThis.TextDecoder) => boolean;
}

module.exports = {
  TextDecoder,
  TextDecoderDecode: internalDecode,
  TextDecoderEncodingGet: internalGetEncoding,
  TextDecoderFatalGet: internalGetFatal,
  TextDecoderIgnoreBOMGet: internalGetIgnoreBOM,
};
