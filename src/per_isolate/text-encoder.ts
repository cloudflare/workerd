'use strict';

// The global TextEncoder, installed by main-post.ts.
//
// This module is the WebIDL layer: the receiver checks and the argument
// conversions. The static methods of nativeOps('encoding').TextEncoderUtil
// (src/rust/encoding/text_encoder.rs) encode.

import type { RuntimeClassHelpers } from './runtime-class';
import type { SerializationHelpers } from './serialization';

const {
  ObjectDefineProperties,
  ObjectGetOwnPropertyDescriptor,
  ReflectDeleteProperty,
  TypeError: TypeErrorCtor,
  TypedArrayCtorByName,
  TypedArrayPrototypeGetSymbolToStringTag,
} = primordials;

const { encode: nativeEncode, encodeInto: nativeEncodeInto } =
  nativeOps('encoding').TextEncoderUtil;
const { kIllegalInvocation, markAsRuntimeClass, setNameAndLength } =
  require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;

const compatFlags = nativeOps('bootstrap').getCompatFlags();

// What nativeEncodeInto() writes: the code units read and bytes written. One
// array serves every call.
const kEncodeIntoCounts = new TypedArrayCtorByName.Uint32Array(2);

const kSpecCompliantPropertyAttributes =
  compatFlags['spec_compliant_property_attributes'] === true;

// `encoding` is an own property of each instance unless
// workers_api_getters_setters_on_prototype, as JSG places it.
const kInstanceProperty =
  compatFlags['workers_api_getters_setters_on_prototype'] !== true;
const kInstanceDescriptors = {
  __proto__: null,
  encoding: {
    __proto__: null,
    value: 'utf-8',
    writable: false,
    enumerable: true,
    configurable: true,
  },
} as unknown as PropertyDescriptorMap;

const kSourceNotString =
  "Failed to execute 'encodeInto' on 'TextEncoder': parameter 1 is not of " +
  "type 'String'.";
const kDestinationNotUint8Array =
  "Failed to execute 'encodeInto' on 'TextEncoder': parameter 2 is not of " +
  "type 'Uint8Array'.";

interface TextEncoderEncodeIntoResult {
  read: number;
  written: number;
}

let requireTextEncoder: (receiver: unknown) => void;

class TextEncoder {
  #isTextEncoder = true;

  constructor() {
    markUncloneable(this);
    if (kInstanceProperty) {
      ObjectDefineProperties(this, kInstanceDescriptors);
    }
  }

  static {
    requireTextEncoder = (receiver: unknown): void => {
      if (
        ((typeof receiver !== 'object' || receiver === null) &&
          typeof receiver !== 'function') ||
        !(#isTextEncoder in receiver)
      ) {
        throw new TypeErrorCtor(kIllegalInvocation);
      }
    };
  }

  encode(input?: string): Uint8Array<ArrayBuffer>;
  encode(input?: unknown): Uint8Array<ArrayBuffer> {
    requireTextEncoder(this);
    return nativeEncode(input === undefined ? '' : `${input}`);
  }

  encodeInto(input: string, buffer: Uint8Array): TextEncoderEncodeIntoResult;
  encodeInto(
    source: unknown,
    destination: unknown
  ): TextEncoderEncodeIntoResult {
    requireTextEncoder(this);
    if (arguments.length === 0) {
      throw new TypeErrorCtor(kSourceNotString);
    }
    const string = `${source}`;
    if (TypedArrayPrototypeGetSymbolToStringTag(destination) !== 'Uint8Array') {
      throw new TypeErrorCtor(kDestinationNotUint8Array);
    }
    nativeEncodeInto(string, destination as Uint8Array, kEncodeIntoCounts);
    return {
      read: kEncodeIntoCounts[0] as number,
      written: kEncodeIntoCounts[1] as number,
    };
  }

  // Published as a prototype getter at every compatibility date, though
  // without workers_api_getters_setters_on_prototype it is an own read-only
  // property of each instance instead.
  get encoding(): string {
    requireTextEncoder(this);
    return 'utf-8';
  }
}

// The rest makes the class's members enumerable and sets function names and
// lengths, which count arguments only under spec_compliant_property_attributes.
setNameAndLength(TextEncoder.prototype.encode, 'encode', 0);
setNameAndLength(
  TextEncoder.prototype.encodeInto,
  'encodeInto',
  kSpecCompliantPropertyAttributes ? 2 : 0
);
ObjectDefineProperties(TextEncoder.prototype, {
  __proto__: null,
  encode: { __proto__: null, enumerable: true },
  encodeInto: { __proto__: null, enumerable: true },
});
if (kInstanceProperty) {
  ReflectDeleteProperty(TextEncoder.prototype, 'encoding');
} else {
  const getEncoding = ObjectGetOwnPropertyDescriptor(
    TextEncoder.prototype,
    'encoding'
  )?.get;
  if (typeof getEncoding === 'function') {
    setNameAndLength(
      getEncoding,
      kSpecCompliantPropertyAttributes ? 'get encoding' : '',
      0
    );
  }
  ObjectDefineProperties(TextEncoder.prototype, {
    __proto__: null,
    encoding: { __proto__: null, enumerable: true },
  });
}
markAsRuntimeClass(TextEncoder.prototype, 'TextEncoder');

export type { TextEncoder, TextEncoderEncodeIntoResult };

module.exports = { TextEncoder };
