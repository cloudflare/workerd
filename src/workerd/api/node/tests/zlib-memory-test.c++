// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/compression.h>
#include <workerd/api/node/zlib-util.h>
#include <workerd/jsg/memory.h>
#include <workerd/tests/test-fixture.h>

#include <v8-profiler.h>

#include <kj/test.h>

namespace workerd::api::node {
namespace {

kj::Own<const v8::HeapSnapshot> takeSnapshot(jsg::Lock& js) {
  static const jsg::HeapSnapshotDeleter deleter;
  return kj::Own<const v8::HeapSnapshot>(
      js.v8Isolate->GetHeapProfiler()->TakeHeapSnapshot(nullptr, nullptr, true, true), deleter);
}

bool nameIs(v8::Local<v8::Value> name, kj::StringPtr expected) {
  return kj::str(name) == expected;
}

// The size the snapshot attributes to the `workerd / <name>` node: its own size plus the native
// fields its memory info reports.
size_t snapshotSize(const v8::HeapSnapshot& snapshot, kj::StringPtr name) {
  auto expected = kj::str("workerd / ", name);
  size_t result = 0;
  for (int i = 0; i < snapshot.GetNodesCount(); i++) {
    auto node = snapshot.GetNode(i);
    if (!nameIs(node->GetName(), expected)) continue;
    size_t total = node->GetShallowSize();
    for (int c = 0; c < node->GetChildrenCount(); c++) {
      auto edge = node->GetChild(c);
      if (edge->GetToNode()->GetType() == v8::HeapGraphNode::kNative &&
          !nameIs(edge->GetName(), "cppgcshim"_kj) &&
          !nameIs(edge->GetName(), "native_to_javascript"_kj)) {
        total += edge->GetToNode()->GetShallowSize();
      }
    }
    result = kj::max(result, total);
  }
  return result;
}

constexpr size_t DATA_SIZE = 64 * 1024;

// Pseudo-random, so it does not compress and the codec buffers output.
kj::Array<kj::byte> makeData() {
  auto data = kj::heapArray<kj::byte>(DATA_SIZE);
  uint32_t s = 1;
  for (auto& b: data) {
    s = s * 1664525 + 1013904223;
    b = s >> 24;
  }
  return data;
}

template <typename Stream>
void writeData(jsg::Lock& js, Stream& stream) {
  auto output = jsg::JsUint8Array::create(js, 2 * DATA_SIZE);
  stream.template write<false>(js, Z_NO_FLUSH,
      jsg::JsBufferSource(jsg::JsUint8Array::create(js, makeData())), 0, DATA_SIZE,
      jsg::JsBufferSource(output), 0, 2 * DATA_SIZE);
}

jsg::JsArrayBufferView writeResult(jsg::Lock& js) {
  return jsg::JsArrayBuffer::create(js, 8).newUint32View(0, 2);
}

jsg::JsArrayBufferView defaultParams(jsg::Lock& js, size_t count) {
  auto params = jsg::JsArrayBuffer::create(js, count * 4).newUint32View(0, count);
  for (auto& p: params.asArrayPtr<uint32_t>()) p = static_cast<uint32_t>(-1);
  return params;
}

jsg::Function<void()> noop() {
  return jsg::Function<void()>([](jsg::Lock&) {});
}

template <typename T>
void wrap(const TestFixture::Environment& env, jsg::Ref<T>& ref) {
  auto& handler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<T>>());
  KJ_ASSERT(handler.wrap(env.js, ref.addRef())->IsObject());
}

KJ_TEST("heap snapshots report node:zlib stream state") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // Node's defaults: level 6, windowBits 15, memLevel 8.
    auto zlib = js.alloc<ZlibUtil::ZlibStream>(ZlibMode::DEFLATE, js.getExternalMemoryTarget());
    zlib->initialize(js, 15, 6, 8, Z_DEFAULT_STRATEGY, writeResult(js), noop(), kj::none);
    writeData(js, *zlib);
    wrap(env, zlib);

    using BrotliEncoder = ZlibUtil::BrotliCompressionStream<BrotliEncoderContext>;
    auto brotli = js.alloc<BrotliEncoder>(ZlibMode::BROTLI_ENCODE, js.getExternalMemoryTarget());
    KJ_ASSERT(brotli->initialize(js, defaultParams(js, 10), writeResult(js), noop()));
    writeData(js, *brotli);
    wrap(env, brotli);

    using ZstdEncoder = ZlibUtil::ZstdCompressionStream<ZstdEncoderContext>;
    auto zstd = js.alloc<ZstdEncoder>(ZlibMode::ZSTD_ENCODE, js.getExternalMemoryTarget());
    KJ_ASSERT(zstd->initialize(js, defaultParams(js, 0), writeResult(js), noop(), kj::none));
    writeData(js, *zstd);
    wrap(env, zstd);

    // Measured: zlib 285 KB, brotli 73 KB, zstd 3.7 MB of native state.
    auto snapshot = takeSnapshot(js);
    auto zlibSize = snapshotSize(*snapshot, "ZlibStream"_kj);
    auto brotliSize = snapshotSize(*snapshot, "BrotliCompressionStream"_kj);
    auto zstdSize = snapshotSize(*snapshot, "ZstdCompressionStream"_kj);
    KJ_EXPECT(zlibSize > 256 * 1024, zlibSize);
    KJ_EXPECT(brotliSize > 64 * 1024, brotliSize);
    KJ_EXPECT(zstdSize > 1024 * 1024, zstdSize);
  });
}

KJ_TEST("heap snapshots report web compression codec state") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto codec = js.alloc<CompressionCodec>(CodecStage::Mode::COMPRESS, "deflate"_kj,
        CodecStage::Flags::NONE, js.getExternalMemoryTarget());
    codec->push(jsg::JsBufferSource(jsg::JsUint8Array::create(js, makeData())));
    wrap(env, codec);

    // The deflate state (285 KB) plus the buffered output.
    auto size = snapshotSize(*takeSnapshot(js), "CompressionCodec"_kj);
    KJ_EXPECT(size > 300 * 1024, size);
  });
}

int64_t getExternalMemory(jsg::Lock& js) {
  js.getExternalMemoryTarget()->applyDeferredMemoryUpdate();
  return js.v8Isolate->GetExternalMemory();
}

KJ_TEST("zstd encoder and decoder track V8 external memory") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto input = makeData();
    kj::Array<kj::byte> compressed;

    // Encoder with a 4 MiB windowLog and unknown pledged source size tracks both initial CCtx and
    // workspace allocations against V8 external memory, and releases them on destruction.
    {
      int64_t before = getExternalMemory(js);
      {
        CompressionAllocator allocator(js.getExternalMemoryTarget());
        ZstdEncoderContext ctx(allocator, ZlibMode::ZSTD_ENCODE);
        int64_t afterConstruct = getExternalMemory(js) - before;
        KJ_EXPECT(afterConstruct > 0, afterConstruct);

        KJ_ASSERT(ctx.initialize(ZSTD_CONTENTSIZE_UNKNOWN) == kj::none);
        KJ_ASSERT(ctx.setParams(ZSTD_c_windowLog, 22) == kj::none);

        auto out = kj::heapArray<kj::byte>(ZSTD_compressBound(input.size()));
        ctx.setInputBuffer(input);
        ctx.setOutputBuffer(out);
        // First write with ZSTD_e_continue so zstd cannot bound the frame size to input.size()
        // and must allocate the full windowLog workspace.
        ctx.setFlush(ZSTD_e_continue);
        ctx.work();
        KJ_ASSERT(ctx.getError() == kj::none);
        size_t written = out.size() - ctx.getAvailOut();

        int64_t afterWork = getExternalMemory(js) - before;
        KJ_EXPECT(afterWork > 4 * 1024 * 1024, afterWork);

        ctx.setInputBuffer({});
        ctx.setOutputBuffer(out.slice(written, out.size()));
        ctx.setFlush(ZSTD_e_end);
        ctx.work();
        KJ_ASSERT(ctx.getError() == kj::none);
        KJ_ASSERT(ctx.isStreamEnd());
        written = out.size() - ctx.getAvailOut();

        compressed = kj::heapArray<kj::byte>(out.first(written));
      }
      KJ_EXPECT(getExternalMemory(js) == before);
    }

    // Decoder streaming in chunks tracks both initial DCtx and streaming window buffer
    // allocations, and releases them on destruction.
    {
      int64_t before = getExternalMemory(js);
      {
        CompressionAllocator allocator(js.getExternalMemoryTarget());
        ZstdDecoderContext ctx(allocator, ZlibMode::ZSTD_DECODE);
        int64_t afterConstruct = getExternalMemory(js) - before;
        KJ_EXPECT(afterConstruct > 0, afterConstruct);

        KJ_ASSERT(ctx.initialize() == kj::none);
        kj::Vector<kj::byte> restored;
        auto outChunk = kj::heapArray<kj::byte>(4096);
        // Feed in two pieces so zstd allocates its streaming input/window buffers rather than
        // taking the single-pass zero-copy path.
        size_t split = compressed.size() / 2;
        kj::ArrayPtr<const kj::byte> chunks[] = {
          compressed.first(split),
          compressed.slice(split, compressed.size()),
        };
        for (const auto& chunk: chunks) {
          ctx.setInputBuffer(chunk);
          ctx.setFlush(ZSTD_e_continue);
          uint32_t availIn = chunk.size();
          uint32_t availOut = 0;
          do {
            ctx.setOutputBuffer(outChunk);
            ctx.work();
            KJ_ASSERT(ctx.getError() == kj::none);
            ctx.getAfterWriteResult(&availIn, &availOut);
            restored.addAll(outChunk.first(outChunk.size() - availOut));
          } while (availIn > 0 || availOut == 0);
        }
        KJ_ASSERT(ctx.isStreamEnd());
        KJ_EXPECT(restored.asPtr() == input.asPtr());

        int64_t afterWork = getExternalMemory(js) - before;
        KJ_EXPECT(afterWork > afterConstruct, afterWork, afterConstruct);
      }
      KJ_EXPECT(getExternalMemory(js) == before);
    }

    // ZstdCompressionStream accounts external memory while live and releases it on destruction.
    {
      int64_t beforeDrop = 0;
      {
        using ZstdEncoder = ZlibUtil::ZstdCompressionStream<ZstdEncoderContext>;
        int64_t before = getExternalMemory(js);
        auto stream = js.alloc<ZstdEncoder>(ZlibMode::ZSTD_ENCODE, js.getExternalMemoryTarget());
        KJ_EXPECT(getExternalMemory(js) - before > 0);
        KJ_ASSERT(stream->initialize(js, defaultParams(js, 0), writeResult(js), noop(), kj::none));
        writeData(js, *stream);
        beforeDrop = getExternalMemory(js);
        KJ_EXPECT(beforeDrop - before > 1024 * 1024, beforeDrop - before);
        stream->close();
      }
      int64_t released = beforeDrop - getExternalMemory(js);
      KJ_EXPECT(released > 1024 * 1024, released);
    }

    // One-shot zstdSync round-trips cleanly and leaves no leaked external memory. (Routing of
    // both zstdSync encoder and decoder through CompressionAllocator is verified by the
    // termination test below, which fails if zstdSync bypasses CompressionAllocator::Alloc().)
    {
      int64_t before = getExternalMemory(js);
      auto util = js.alloc<ZlibUtil>();
      auto synced = util->zstdSync<ZstdEncoderContext>(
          js, ZlibUtil::InputSource(kj::heapArray<kj::byte>(input.asPtr())), {});
      auto restored =
          util->zstdSync<ZstdDecoderContext>(js, ZlibUtil::InputSource(kj::mv(synced)), {});
      KJ_EXPECT(restored.asPtr() == input.asPtr());
      KJ_EXPECT(getExternalMemory(js) == before);
    }
  });
}

KJ_TEST("zstd contexts handle allocation failure cleanly when isolate is terminating") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    int64_t before = getExternalMemory(js);

    // TerminateExecution() only requests an interrupt; entering V8 delivers it so
    // IsExecutionTerminating() becomes true.
    auto terminateNow = [&]() {
      js.v8Isolate->TerminateExecution();
      (void)v8::JSON::Stringify(js.v8Context(), v8::String::Empty(js.v8Isolate));
      KJ_ASSERT(js.v8Isolate->IsExecutionTerminating());
    };

    // Context creation fails cleanly with nullptr when execution is terminating.
    {
      terminateNow();
      KJ_DEFER(js.v8Isolate->CancelTerminateExecution());

      CompressionAllocator allocator(js.getExternalMemoryTarget());
      ZstdEncoderContext encoder(allocator, ZlibMode::ZSTD_ENCODE);
      auto encInitErr = KJ_ASSERT_NONNULL(encoder.initialize(ZSTD_CONTENTSIZE_UNKNOWN));
      KJ_EXPECT(encInitErr.code == "ERR_ZLIB_INITIALIZATION_FAILED"_kj);
      auto encParamErr = KJ_ASSERT_NONNULL(encoder.setParams(ZSTD_c_windowLog, 20));
      KJ_EXPECT(encParamErr.code == "ERR_ZLIB_INITIALIZATION_FAILED"_kj);
      KJ_EXPECT(encoder.resetStream() == kj::none);

      ZstdDecoderContext decoder(allocator, ZlibMode::ZSTD_DECODE);
      auto decInitErr = KJ_ASSERT_NONNULL(decoder.initialize());
      KJ_EXPECT(decInitErr.code == "ERR_ZLIB_INITIALIZATION_FAILED"_kj);
      auto decParamErr = KJ_ASSERT_NONNULL(decoder.setParams(ZSTD_d_windowLogMax, 20));
      KJ_EXPECT(decParamErr.code == "ERR_ZLIB_INITIALIZATION_FAILED"_kj);
      KJ_EXPECT(decoder.resetStream() == kj::none);
    }
    KJ_EXPECT(getExternalMemory(js) == before);

    // Workspace allocation during work() fails cleanly with memory_allocation when execution is
    // terminating, without leaking external memory.
    {
      CompressionAllocator allocator(js.getExternalMemoryTarget());
      ZstdEncoderContext encoder(allocator, ZlibMode::ZSTD_ENCODE);
      KJ_ASSERT(encoder.initialize(ZSTD_CONTENTSIZE_UNKNOWN) == kj::none);
      KJ_ASSERT(encoder.setParams(ZSTD_c_windowLog, 22) == kj::none);

      auto input = makeData();
      auto out = kj::heapArray<kj::byte>(ZSTD_compressBound(input.size()));
      encoder.setInputBuffer(input);
      encoder.setOutputBuffer(out);
      encoder.setFlush(ZSTD_e_end);

      {
        terminateNow();
        KJ_DEFER(js.v8Isolate->CancelTerminateExecution());
        encoder.work();
      }

      auto workErr = KJ_ASSERT_NONNULL(encoder.getError());
      KJ_EXPECT(workErr.code == "ERR_ZSTD_COMPRESSION_FAILED"_kj);
    }
    KJ_EXPECT(getExternalMemory(js) == before);

    // Expects `fn` to propagate the active termination as jsg::JsExceptionThrown without throwing
    // a catchable JS error (which js.tryCatch would intercept).
    auto expectTerminationPropagated = [&](auto&& fn) {
      bool caughtJsError = false;
      bool propagatedTermination = false;
      try {
        js.tryCatch([&]() { fn(); }, [&](jsg::Value&&) { caughtJsError = true; });
      } catch (const jsg::JsExceptionThrown&) {
        propagatedTermination = true;
      }
      KJ_EXPECT(!caughtJsError);
      KJ_EXPECT(propagatedTermination);
      KJ_EXPECT(js.v8Isolate->IsExecutionTerminating());
    };

    // One-shot zstdSync, streaming ZstdCompressionStream (init and write), and CompressionCodec
    // propagate termination as jsg::JsExceptionThrown rather than throwing a catchable JS error.
    {
      auto util = js.alloc<ZlibUtil>();
      auto input = makeData();

      using ZstdEncoder = ZlibUtil::ZstdCompressionStream<ZstdEncoderContext>;
      auto params = defaultParams(js, 0);
      auto initResult = writeResult(js);
      auto initCallback = noop();
      bool initErrorHandlerCalled = false;
      auto initErrorHandler = CompressionStreamErrorHandler(
          [&](jsg::Lock&, int, kj::StringPtr, kj::StringPtr) { initErrorHandlerCalled = true; });
      auto liveParams = defaultParams(js, 0);
      auto liveResult = writeResult(js);
      auto inputBuf = jsg::JsUint8Array::create(js, makeData());
      auto outputBuf = jsg::JsUint8Array::create(js, 2 * DATA_SIZE);

      // Snapshot external memory after creating the JS buffers (whose backing stores stay on the
      // V8 heap until GC) so the check below verifies zero leaked native compression allocations.
      int64_t beforeStreams = getExternalMemory(js);
      {
        // Prepare an already-initialized stream before terminating so the allocation failure
        // happens inside work() rather than while allocating JS arguments.
        auto liveStream =
            js.alloc<ZstdEncoder>(ZlibMode::ZSTD_ENCODE, js.getExternalMemoryTarget());
        bool liveErrorHandlerCalled = false;
        liveStream->setErrorHandler(CompressionStreamErrorHandler(
            [&](jsg::Lock&, int, kj::StringPtr, kj::StringPtr) { liveErrorHandlerCalled = true; }));
        KJ_ASSERT(liveStream->initialize(js, liveParams, liveResult, noop(), kj::none));

        {
          terminateNow();
          KJ_DEFER(js.v8Isolate->CancelTerminateExecution());

          expectTerminationPropagated([&]() {
            (void)util->zstdSync<ZstdEncoderContext>(
                js, ZlibUtil::InputSource(kj::heapArray<kj::byte>(input.asPtr())), {});
          });
          expectTerminationPropagated([&]() {
            (void)util->zstdSync<ZstdDecoderContext>(
                js, ZlibUtil::InputSource(kj::heapArray<kj::byte>(input.asPtr())), {});
          });

          auto termStream =
              js.alloc<ZstdEncoder>(ZlibMode::ZSTD_ENCODE, js.getExternalMemoryTarget());
          termStream->setErrorHandler(kj::mv(initErrorHandler));
          expectTerminationPropagated([&]() {
            (void)termStream->initialize(js, params, initResult, kj::mv(initCallback), kj::none);
          });
          KJ_EXPECT(!initErrorHandlerCalled);

          expectTerminationPropagated([&]() {
            liveStream->template write<false>(js, Z_NO_FLUSH, jsg::JsBufferSource(inputBuf), 0,
                DATA_SIZE, jsg::JsBufferSource(outputBuf), 0, 2 * DATA_SIZE);
          });
          KJ_EXPECT(!liveErrorHandlerCalled);

          expectTerminationPropagated([&]() {
            (void)js.alloc<CompressionCodec>(CodecStage::Mode::COMPRESS, "deflate"_kj,
                CodecStage::Flags::NONE, js.getExternalMemoryTarget());
          });
          expectTerminationPropagated([&]() {
            (void)js.alloc<CompressionCodec>(CodecStage::Mode::COMPRESS, "brotli"_kj,
                CodecStage::Flags::NONE, js.getExternalMemoryTarget());
          });
        }
        liveStream->close();
      }
      KJ_EXPECT(getExternalMemory(js) == beforeStreams);
    }
  });
}

}  // namespace
}  // namespace workerd::api::node
