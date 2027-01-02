// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "buffer.h"

#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

#include <limits>

namespace workerd::api::node {
namespace {

KJ_TEST("BufferUtil::write rejects out-of-bounds offsets") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto bufferUtil = js.alloc<BufferUtil>();
    auto buf = jsg::JsUint8Array::create(js, 4);

    // Offsets past the end of the buffer throw RangeError.
    KJ_EXPECT_THROW_MESSAGE("jsg.RangeError: Offset is out of bounds",
        bufferUtil->write(js, buf, js.str("abc"_kj), 5, 1, Encoding::UTF8));
    KJ_EXPECT_THROW_MESSAGE("jsg.RangeError: Offset is out of bounds",
        bufferUtil->write(js, buf, js.str("abc"_kj), 5, 0, Encoding::UTF8));
    KJ_EXPECT_THROW_MESSAGE("jsg.RangeError: Offset is out of bounds",
        bufferUtil->write(
            js, buf, js.str("abc"_kj), std::numeric_limits<uint32_t>::max(), 4, Encoding::UTF8));

    // Writing at offset == buffer.size() writes 0 bytes without throwing.
    KJ_EXPECT(bufferUtil->write(js, buf, js.str("abc"_kj), 4, 4, Encoding::UTF8) == 0);

    // Valid writes clamp length to the remaining buffer space, including when
    // offset + length would exceed UINT32_MAX.
    KJ_EXPECT(bufferUtil->write(js, buf, js.str("abcdef"_kj), 1, 10, Encoding::UTF8) == 3);
    KJ_EXPECT(bufferUtil->toString(js, buf, 1, 4, Encoding::UTF8).toString(js) == "abc");
    KJ_EXPECT(buf.asArrayPtr()[0] == 0);

    KJ_EXPECT(bufferUtil->write(js, buf, js.str("xyz123"_kj), 1,
                  std::numeric_limits<uint32_t>::max(), Encoding::UTF8) == 3);
    KJ_EXPECT(bufferUtil->toString(js, buf, 1, 4, Encoding::UTF8).toString(js) == "xyz");
    KJ_EXPECT(buf.asArrayPtr()[0] == 0);

    return kj::READY_NOW;
  });
}

KJ_TEST("BufferUtil rejects invalid EncodingValue") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto bufferUtil = js.alloc<BufferUtil>();
    auto buf = jsg::JsUint8Array::create(js, 4);
    auto needle = jsg::JsUint8Array::create(js, 1);
    auto decoderState = jsg::JsUint8Array::create(js, BufferUtil::kSize);

    for (EncodingValue invalidEnc:
        {static_cast<EncodingValue>(Encoding::HEX + 1), static_cast<EncodingValue>(255)}) {
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->write(js, buf, js.str("abc"_kj), 0, 4, invalidEnc));
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->write(js, buf, js.str(""_kj), 0, 0, invalidEnc));
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->decodeString(js, js.str("abc"_kj), invalidEnc));
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->decodeString(js, js.str(""_kj), invalidEnc));
      KJ_EXPECT_THROW_MESSAGE(
          "jsg.TypeError: Unknown encoding", bufferUtil->toString(js, buf, 0, 4, invalidEnc));
      KJ_EXPECT_THROW_MESSAGE(
          "jsg.TypeError: Unknown encoding", bufferUtil->toString(js, buf, 0, 0, invalidEnc));
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->fillImpl(js, buf, js.str("a"_kj), 0, 4, invalidEnc));
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->fillImpl(js, buf, js.str("a"_kj), 0, 0, invalidEnc));
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->indexOf(js, buf, js.str("a"_kj), 0, invalidEnc, true));
      KJ_EXPECT_THROW_MESSAGE("jsg.TypeError: Unknown encoding",
          bufferUtil->indexOf(js, buf, needle, 0, invalidEnc, true));
      decoderState.asArrayPtr()[BufferUtil::kEncoding] = invalidEnc;
      KJ_EXPECT_THROW_MESSAGE(
          "jsg.Error: Invalid StringDecoder state", bufferUtil->decode(js, buf, decoderState));
      KJ_EXPECT_THROW_MESSAGE(
          "jsg.Error: Invalid StringDecoder state", bufferUtil->flush(js, decoderState));
    }

    // Valid encodings succeed across all methods.
    bufferUtil->fillImpl(js, buf, js.str("a"_kj), 0, 4, Encoding::UTF8);
    KJ_EXPECT(bufferUtil->toString(js, buf, 0, 4, Encoding::UTF8).toString(js) == "aaaa");
    auto decoded = bufferUtil->decodeString(js, js.str("6162"_kj), Encoding::HEX);
    KJ_EXPECT(bufferUtil->toString(js, decoded, 0, 2, Encoding::ASCII).toString(js) == "ab");
    KJ_EXPECT(bufferUtil->indexOf(js, decoded, js.str("b"_kj), 0, Encoding::UTF8, true) == 1u);

    return kj::READY_NOW;
  });
}

}  // namespace
}  // namespace workerd::api::node
