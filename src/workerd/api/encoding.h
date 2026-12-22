// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "encoding-legacy.h"
#include "encoding-shared.h"

#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/jsg/jsg.h>

#include <unicode/ucnv.h>

namespace workerd::api {

// Decoder implementation that uses ICU's built-in conversion APIs.
// ICU's decoder is fairly comprehensive, covering the full range
// of encodings required by the Encoding specification.
class IcuDecoder final: public Decoder {
 public:
  IcuDecoder(
      Encoding encoding, UConverter* converter, DecoderFatal fatal, DecoderIgnoreBom ignoreBom)
      : encoding(encoding),
        inner(converter),
        fatal(fatal.toBool()),
        ignoreBom(ignoreBom.toBool()),
        bomSeen(false) {}
  IcuDecoder(IcuDecoder&&) = default;
  IcuDecoder& operator=(IcuDecoder&&) = default;

  static kj::Maybe<IcuDecoder> create(
      Encoding encoding, DecoderFatal fatal, DecoderIgnoreBom ignoreBom);

  Encoding getEncoding() const override {
    return encoding;
  }

  kj::Maybe<jsg::JsString> decode(
      jsg::Lock& js, kj::ArrayPtr<const kj::byte> buffer, bool flush = false) override;

  void reset() override;

 private:
  struct ConverterDeleter {
    void operator()(UConverter* pointer) const {
      ucnv_close(pointer);
    }
  };

  Encoding encoding;
  std::unique_ptr<UConverter, ConverterDeleter> inner;

  bool fatal;
  bool ignoreBom;
  bool bomSeen;
};

// Implements the TextDecoder interface as prescribed by:
// https://encoding.spec.whatwg.org/#interface-textdecoder
class TextDecoder final: public jsg::Object {
 public:
  using DecoderImpl = kj::OneOf<LegacyDecoder, IcuDecoder>;

  // Members are optional so that null converts to an empty dictionary, as Web IDL requires.
  struct ConstructorOptions {
    jsg::Optional<bool> fatal;
    jsg::Optional<bool> ignoreBOM;

    JSG_STRUCT(fatal, ignoreBOM);
  };

  struct DecodeOptions {
    jsg::Optional<bool> stream;

    JSG_STRUCT(stream);
  };

  static jsg::Ref<TextDecoder> constructor(
      jsg::Lock& js, jsg::Optional<kj::String> label, jsg::Optional<ConstructorOptions> options);

  // The input is read only after options are converted, so an options getter that detaches it
  // leaves nothing to decode. JsBufferSource does not take a bare SharedArrayBuffer, which the
  // byte array catches; that one cannot be detached. C++ callers pass a byte array too.
  using Input = kj::OneOf<jsg::JsBufferSource, kj::Array<kj::byte>>;

  jsg::JsString decode(
      jsg::Lock& js, jsg::Optional<Input> input, jsg::Optional<DecodeOptions> options);

  kj::StringPtr getEncoding();

  bool getFatal() const {
    return ctorOptions.fatal.orDefault(false);
  }
  bool getIgnoreBom() const {
    return ctorOptions.ignoreBOM.orDefault(false);
  }

  JSG_RESOURCE_TYPE(TextDecoder, CompatibilityFlags::Reader flags) {
    JSG_METHOD(decode);
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(encoding, getEncoding);
      JSG_READONLY_PROTOTYPE_PROPERTY(fatal, getFatal);
      JSG_READONLY_PROTOTYPE_PROPERTY(ignoreBOM, getIgnoreBom);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(encoding, getEncoding);
      JSG_READONLY_INSTANCE_PROPERTY(fatal, getFatal);
      JSG_READONLY_INSTANCE_PROPERTY(ignoreBOM, getIgnoreBom);
    }
    // TODO(soon): Defining the constructor override here *should not* be
    // necessary but for some reason the type generation is creating an
    // invalid result without it.
    JSG_TS_OVERRIDE({
      constructor(label?: string, options?: TextDecoderConstructorOptions);
      decode(input?: ArrayBuffer | ArrayBufferView, options?: TextDecoderDecodeOptions): string;
    });
  }

  explicit TextDecoder(DecoderImpl decoder): decoder(kj::mv(decoder)) {}

  explicit TextDecoder(DecoderImpl decoder, const ConstructorOptions& options)
      : decoder(kj::mv(decoder)),
        ctorOptions(options) {}

  kj::Maybe<jsg::JsString> decodePtr(
      jsg::Lock& js, kj::ArrayPtr<const kj::byte> buffer, bool flush);

  // A decoder between inputs transfers through a startup snapshot as its encoding and options: the
  // copy is a fresh decoder of the same kind. One that a streaming decode left with part of an
  // input pending does not transfer.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override;

 private:
  Decoder& getImpl();

  DecoderImpl decoder;
  ConstructorOptions ctorOptions;

  // Whether the last decode streamed, so that the decoder may hold part of an input.
  bool midStream = false;
};

// The Rust TextEncoderUtil class (src/rust/encoding/text_encoder.rs), whose static encode() and
// encodeInto() the TypeScript TextEncoder (src/per_isolate/text-encoder.ts) calls.
jsg::JsValue getTextEncoderUtil(jsg::Lock& js);

// The Rust TextDecoderUtil class (src/rust/encoding/text_decoder.rs), whose static methods the
// TypeScript TextDecoder (src/per_isolate/text-decoder.ts) calls.
jsg::JsValue getTextDecoderUtil(jsg::Lock& js);

#define EW_ENCODING_ISOLATE_TYPES                                                                  \
  api::TextDecoder, api::TextDecoder::ConstructorOptions, api::TextDecoder::DecodeOptions
}  // namespace workerd::api
