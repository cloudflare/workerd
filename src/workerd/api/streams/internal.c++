// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "internal.h"

#include "identity-transform-stream.h"
#include "readable.h"
#include "writable.h"

#include <workerd/api/util.h>
#include <workerd/io/features.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/ser.h>
#include <workerd/util/autogate.h>
#include <workerd/util/string-buffer.h>

#include <kj/vector.h>

#include <cstdlib>

namespace workerd::api {

namespace {
// Use this in places where the exception thrown would cause finalizers to run. Your exception
// will not go anywhere, but we'll log the exception message to the console until the problem this
// papers over is fixed.
[[noreturn]] void throwTypeErrorAndConsoleWarn(kj::StringPtr message) {
  KJ_IF_SOME(context, IoContext::tryCurrent()) {
    if (context.hasWarningHandler()) {
      context.logWarning(message);
    }
  }

  kj::throwException(JSG_KJ_EXCEPTION(FAILED, TypeError, message));
}

kj::Promise<void> pumpTo(
    kj::Ptr<ReadableStreamSource> input, kj::Ptr<WritableStreamSink> output, bool end) {
  kj::byte buffer[65536]{};

  // Maximum number of bytes served by the synchronous fast paths before we skip them once and
  // take the asynchronous read instead. A KJ co_await always suspends through the event loop,
  // so without this cap a source and sink that both keep completing synchronously (e.g. a large
  // buffered body feeding a compression sink, which currently exerts no backpressure) would
  // monopolize the event loop for the entire pump. The budget is denominated in bytes rather
  // than iterations so that the bound on un-yielded work does not scale with the sink's cost
  // per byte (a compression sink runs the codec inline in tryWriteSync()). The budget resets
  // whenever we actually suspend (asynchronous read or write).
  size_t syncBytes = 0;

  while (true) {
    auto ptr = kj::arrayPtr(buffer, kj::size(buffer));
    size_t amount = 0;
    kj::Maybe<size_t> maybeSyncAmount;
    if (syncBytes < kMaxSyncBytes) {
      maybeSyncAmount = input->tryReadSync(ptr, 1);
    }
    KJ_IF_SOME(amt, maybeSyncAmount) {
      amount = amt;
      syncBytes += amt;
    } else {
      amount = co_await input->tryRead(buffer, 1, kj::size(buffer));
      syncBytes = 0;
    }

    if (amount == 0) {
      if (end) {
        co_await output->end();
      }
      co_return;
    }

    ptr = ptr.first(amount);
    if (!output->tryWriteSync(ptr)) {
      co_await output->write(ptr);
      syncBytes = 0;
    }
  }
}

// Modified from AllReader in kj/async-io.c++.
class AllReader final {
 public:
  explicit AllReader(kj::Ptr<ReadableStreamSource> input, uint64_t limit)
      : input(kj::mv(input)),
        limit(limit) {
    JSG_REQUIRE(limit > 0, TypeError, "Memory limit exceeded before EOF.");
    KJ_IF_SOME(length, this->input->tryGetLength(StreamEncoding::IDENTITY)) {
      // Oh hey, we might be able to bail early.
      JSG_REQUIRE(length < limit, TypeError, "Memory limit would be exceeded before EOF.");
    }
  }
  KJ_DISALLOW_COPY_AND_MOVE(AllReader);

  kj::Promise<kj::Array<kj::byte>> readAllBytes() {
    return read<kj::byte>();
  }

  kj::Promise<kj::String> readAllText(
      ReadAllTextOption option = ReadAllTextOption::NULL_TERMINATE) {
    auto data = co_await read<char>(option);
    co_return kj::String(kj::mv(data));
  }

 private:
  kj::Ptr<ReadableStreamSource> input;
  uint64_t limit;

  template <typename T>
  kj::Promise<kj::Array<T>> read(ReadAllTextOption option = ReadAllTextOption::NONE) {
    // There are a few complexities in this operation that make it difficult to completely
    // optimize. The most important is that even if a stream reports an expected length
    // using tryGetLength, we really don't know how much data the stream will produce until
    // we try to read it. The only signal we have that the stream is done producing data
    // is a zero-length result from tryRead. Unfortunately, we have to allocate a buffer
    // in advance of calling tryRead so we have to guess a bit at the size of the buffer
    // to allocate.
    //
    // In the previous implementation of this method, we would just blindly allocate a
    // 4096 byte buffer on every allocation, limiting each read iteration to a maximum
    // of 4096 bytes. This works fine for streams producing a small amount of data but
    // risks requiring a greater number of loop iterations and small allocations for streams
    // that produce larger amounts of data. Also in the previous implementation, every
    // loop iteration would allocate a new buffer regardless of how much of the previous
    // allocation was actually used -- so a stream that produces only 4000 bytes total
    // but only provides 10 bytes per iteration would end up with 400 reads and 400 4096
    // byte allocations. Doh! Fortunately our stream implementations tend to be a bit
    // smarter than that but it's still a worst case possibility that it's likely better
    // to avoid.
    //
    // So this implementation does things a bit differently.
    // First, we check to see if the stream can give an estimate on how much data it
    // expects to produce. If that length is within a given threshold, then best case
    // is we can perform the entire read with at most two allocations and two calls to
    // tryRead. The first allocation will be for the entire expected size of the stream,
    // which the first tryRead will attempt to fulfill completely. In the best case the
    // stream provides all of the data. The next allocation would be smaller and would
    // end up resulting in a zero-length read signaling that we are done. Hooray!
    //
    // Not everything can be best case scenario tho, unfortunately. If our first tryRead
    // does not fully consume the stream or fully fill the destination buffer, we're
    // going to need to try again. It is possible that the new allocation in the next
    // iteration will be wasted if the stream doesn't have any more data so it's important
    // for us to try to be conservative with the allocation. If the running total of data
    // we've seen so far is equal to or greater than the expected total length of the stream,
    // then the most likely case is that the next read will be zero-length -- but unfortunately
    // we can't know for sure! So for this we will fall back to a more conservative allocation
    // which is either MIN_BUFFER_CHUNK or the calculated amountToRead, whichever is the lower
    // number.
    //
    // The chunk sizes here are intentionally large to avoid pathological allocation patterns
    // when reading from tee'd streams. The KJ tee buffers data in 16KB chunks; if we read
    // with smaller buffers, each partial consume of a tee chunk allocates a new heap array
    // for the remainder. With many green threads contending on tcmalloc, the cumulative
    // allocation overhead can exceed watchdog timeouts. Using 128KB default reads ensures
    // tee chunks are consumed whole, eliminating the amplification entirely.

    kj::Vector<kj::Array<T>> parts;
    uint64_t runningTotal = 0;
    static constexpr uint64_t MIN_BUFFER_CHUNK = 65536;                     // 64KB
    static constexpr uint64_t DEFAULT_BUFFER_CHUNK = 131072;                // 128KB
    static constexpr uint64_t MAX_BUFFER_CHUNK = DEFAULT_BUFFER_CHUNK * 4;  // 512KB

    // If we know in advance how much data we'll be reading, then we can attempt to
    // optimize the loop here by setting the value specifically so we are only
    // allocating at most twice. But, to be safe, let's enforce an upper bound on each
    // allocation even if we do know the total.
    kj::Maybe<uint64_t> maybeLength = input->tryGetLength(StreamEncoding::IDENTITY);

    // The amountToRead is the regular allocation size we'll use right up until we've
    // read the number of expected bytes (if known). This number is calculated as the
    // minimum of (limit, MAX_BUFFER_CHUNK, maybeLength or DEFAULT_BUFFER_CHUNK). In
    // the best case scenario, this number is calculated such that we can read the
    // entire stream in one go if the amount of data is small enough and the stream
    // is well behaved.
    // If the stream does report a length, once we've read that number of bytes, we'll
    // fallback to the conservativeAllocation.
    uint64_t amountToRead =
        kj::min(limit, kj::min(MAX_BUFFER_CHUNK, maybeLength.orDefault(DEFAULT_BUFFER_CHUNK)));
    // amountToRead can be zero if the stream reported a zero-length. While the stream could
    // be lying about its length, let's skip reading anything in this case.
    // Maximum number of bytes served by the synchronous read fast path before we skip it once
    // and take an asynchronous read instead. The memory `limit` does not bound un-yielded work
    // here: it can be kj::maxValue (the server's buffering limit), and this coroutine may run
    // eagerly under the isolate lock until its first suspension. Without a budget, a source
    // that keeps serving reads synchronously (e.g. a decompression stream fed a small, highly
    // compressed input) would hold the lock for the entire read. The budget resets whenever we
    // actually suspend.
    uint64_t syncBytes = 0;

    if (amountToRead > 0) {
      for (;;) {
        auto bytes = kj::heapArray<T>(amountToRead);
        // Note that we're passing amountToRead as the *minBytes* here so the tryRead should
        // attempt to fill the entire buffer. If it doesn't, the implication is that we read
        // everything.
        // Fast path: serve the read synchronously when the data is already available (e.g.
        // buffered compressed output). A synchronous throw from tryReadSync() is equivalent
        // to a rejected tryRead() promise here since both reject this coroutine's promise.
        uint64_t amount = 0;
        kj::Maybe<size_t> maybeSyncAmount;
        if (syncBytes < kMaxSyncBytes) {
          maybeSyncAmount = input->tryReadSync(bytes.asBytes(), amountToRead);
        }
        KJ_IF_SOME(syncAmount, maybeSyncAmount) {
          amount = syncAmount;
          syncBytes += syncAmount;
        } else {
          amount = co_await input->tryRead(bytes.begin(), amountToRead, amountToRead);
          syncBytes = 0;
        }
        KJ_DASSERT(amount <= amountToRead);

        runningTotal += amount;
        JSG_REQUIRE(runningTotal < limit, TypeError, "Memory limit exceeded before EOF.");

        if (amount < amountToRead) {
          // The stream has indicated that we're all done by returning a value less than the
          // full buffer length.
          // It is possible/likely that at least some amount of data was written to the buffer.
          // In which case we want to add that subset to the parts list here before we exit
          // the loop.
          if (amount > 0) {
            parts.add(bytes.first(amount).attach(kj::mv(bytes)));
          }
          break;
        }

        // Because we specify minSize equal to maxSize in the tryRead above, we should only
        // get here if the buffer was completely filled by the read. If it wasn't completely
        // filled, that is an indication that the stream is complete which is handled above.
        KJ_DASSERT(amount == bytes.size());
        parts.add(kj::mv(bytes));

        // If the stream provided an expected length and our running total is equal to
        // or greater than that length then we assume we're done.
        KJ_IF_SOME(length, maybeLength) {
          if (runningTotal >= length) {
            // We've read everything we expect to read but some streams need to be read
            // completely in order to properly finish and other streams might lie (although
            // they shouldn't). Sigh. So we're going to make the next allocation potentially
            // smaller and keep reading until we get a zero length. In the best case, the next
            // read is going to be zero length but we have to try which will require at least
            // one additional (potentially wasted) allocation. (If we don't there are multiple
            // test failures).
            amountToRead = kj::min(MIN_BUFFER_CHUNK, amountToRead);
            continue;
          }
        }
      }
    }

    KJ_IF_SOME(length, maybeLength) {
      if (runningTotal > length) {
        // Realistically runningTotal should never be more than length so we'll emit
        // a warning if it is just so we know. It would be indicative of a bug somewhere
        // in the implementation.
        KJ_LOG(WARNING, "ReadableStream provided more data than advertised", runningTotal, length);
      }
    }

    // Strip UTF-8 BOM if requested
    size_t skipBytes = 0;
    if ((option & ReadAllTextOption::STRIP_BOM) && parts.size() > 0 &&
        hasUtf8Bom(parts[0].asBytes())) {
      skipBytes = UTF8_BOM_SIZE;
      runningTotal -= UTF8_BOM_SIZE;
    }

    if (option & ReadAllTextOption::NULL_TERMINATE) {
      auto out = kj::heapArray<T>(runningTotal + 1);
      out[runningTotal] = '\0';
      copyInto<T>(out, parts.asPtr(), skipBytes);
      co_return kj::mv(out);
    }

    // As an optimization, if there's only a single part in the list, we can avoid
    // further copies.
    if (parts.size() == 1) {
      co_return kj::mv(parts[0]);
    }

    auto out = kj::heapArray<T>(runningTotal);
    copyInto<T>(out, parts.asPtr());
    co_return kj::mv(out);
  }

  template <typename T>
  void copyInto(kj::ArrayPtr<T> out, kj::ArrayPtr<kj::Array<T>> in, size_t skipBytes = 0) {
    for (auto& part: in) {
      if (out.size() == 0) {
        break;
      }
      // The skipBytes are used to skip the BOM on the first part only.
      KJ_DASSERT(skipBytes <= part.size());
      auto slicedPart = skipBytes ? part.slice(skipBytes) : part;
      skipBytes = 0;
      if (slicedPart.size() == 0) {
        continue;
      }
      KJ_DASSERT(slicedPart.size() <= out.size());
      out.write(slicedPart);
    }
  }
};

kj::Exception reasonToException(jsg::Lock& js,
    jsg::Optional<jsg::JsValue> maybeReason,
    kj::String defaultDescription = kj::str(JSG_EXCEPTION(Error) ": Stream was cancelled.")) {
  KJ_IF_SOME(reason, maybeReason) {
    return js.exceptionToKj(reason);
  } else {
    // Unfortunately this can't use the KJ_EXCEPTION macro since that will cause
    // the defaultDescription to be serialized into the message
    return kj::Exception(
        kj::Exception::Type::FAILED, __FILE__, __LINE__, kj::mv(defaultDescription));
  }
}

// =======================================================================================

// Adapt ReadableStreamSource to kj::AsyncInputStream's interface for use with `kj::newTee()`.
class TeeAdapter final: public kj::AsyncInputStream {
 public:
  explicit TeeAdapter(kj::Own<ReadableStreamSource> inner): inner(kj::mv(inner)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return inner->tryRead(buffer, minBytes, maxBytes);
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    return inner->tryReadSync(buffer, minBytes);
  }

  kj::Maybe<uint64_t> tryGetLength() override {
    return inner->tryGetLength(StreamEncoding::IDENTITY);
  }

 private:
  kj::Own<ReadableStreamSource> inner;
};

class TeeBranch final: public ReadableStreamSource {
 public:
  explicit TeeBranch(kj::Rc<kj::AsyncInputStream> inner): inner(kj::mv(inner)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return inner->tryRead(buffer, minBytes, maxBytes).attach(inner.addRef());
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    return inner->tryReadSync(buffer, minBytes);
  }

  kj::Promise<DeferredProxy<void>> pumpTo(kj::Ptr<WritableStreamSink> output, bool end) override {
#ifdef KJ_NO_RTTI
    // Yes, I'm paranoid.
    static_assert(!KJ_NO_RTTI, "Need RTTI for correctness");
#endif

    // HACK: If `output` is another TransformStream, we don't allow pumping to it, in order to
    //   guarantee that we can't create cycles. Note that currently TeeBranch only ever wraps
    //   TransformStreams, never system streams.
    JSG_REQUIRE(!isIdentityTransformStream(output), TypeError,
        "Inter-TransformStream ReadableStream.pipeTo() is not implemented.");

    // It is important we actually call `inner->pumpTo()` so that `kj::newTee()` is aware of this
    // pump operation's backpressure. So we can't use the default `ReadableStreamSource::pumpTo()`
    // implementation, and have to implement our own.
    //
    // Pipe cancellation can synchronously destroy this TeeBranch before the returned pump promise
    // finishes unwinding. Give the operation its own reference to the wrapped stream.
    return pumpToImpl(inner.addRef(), output, end);
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return inner->tryGetLength();
    } else {
      return kj::none;
    }
  }

  kj::Maybe<Tee> tryTee(uint64_t limit) override {
    KJ_IF_SOME(t, inner->tryTee(limit)) {
      auto branch = kj::heap<TeeBranch>(newTeeErrorAdapter(kj::mv(t)));
      auto consumed = kj::heap<TeeBranch>(kj::mv(inner));
      return Tee{kj::mv(branch), kj::mv(consumed)};
    }

    return kj::none;
  }

  void cancel(kj::Exception reason) override {
    // TODO(someday): What to do?
  }

 private:
  // Adapt WritableStreamSink to kj::AsyncOutputStream's interface for use in
  // `TeeBranch::pumpTo()`. If you squint, the write logic looks very similar to TeeAdapter's
  // read logic.
  class PumpAdapter final: public kj::AsyncOutputStream {
   public:
    explicit PumpAdapter(kj::Ptr<WritableStreamSink> inner): inner(kj::mv(inner)) {}

    kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
      return inner->write(buffer);
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
      return inner->write(pieces);
    }

    bool tryWriteSync(kj::ArrayPtr<const byte> buffer) override {
      return inner->tryWriteSync(buffer);
    }

    bool tryWriteSync(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
      return inner->tryWriteSync(pieces);
    }

    kj::Promise<void> whenWriteDisconnected() override {
      KJ_UNIMPLEMENTED("whenWriteDisconnected() not expected on PumpAdapter");
    }

    // Non-owning pointer to the sink being pumped to. The caller of `TeeBranch::pumpTo()` owns the
    // sink and must keep it alive for the entire duration of the pump; this PumpAdapter (and the
    // kj::Ptr it holds) only lives within that pump and must not outlive the sink.
    kj::Ptr<WritableStreamSink> inner;
  };

  static kj::Promise<DeferredProxy<void>> pumpToImpl(
      kj::Rc<kj::AsyncInputStream> inner, kj::Ptr<WritableStreamSink> output, bool end) {
    PumpAdapter outputAdapter(output);
    co_await inner->pumpTo(outputAdapter);

    if (end) {
      co_await output->end();
    }

    // We only use `TeeBranch` when a locally-sourced stream was tee'd (because system streams
    // implement `tryTee()` in a different way that doesn't use `TeeBranch`). So, we know that
    // none of the pump can be performed without the IoContext active, and thus we do not
    // `KJ_CO_MAGIC BEGIN_DEFERRED_PROXYING`.
    co_return;
  }

  kj::Rc<kj::AsyncInputStream> inner;
};
}  // namespace

// =======================================================================================

kj::Promise<DeferredProxy<void>> ReadableStreamSource::pumpTo(
    kj::Ptr<WritableStreamSink> output, bool end) {
  KJ_IF_SOME(p, output->tryPumpFrom(addPtrToThis(), end)) {
    return kj::mv(p);
  }

  // Non-optimized pumpTo() is presumed to require the IoContext to remain live, so don't do
  // anything in the deferred proxy part.
  return addNoopDeferredProxy(api::pumpTo(addPtrToThis(), kj::mv(output), end));
}

kj::Maybe<uint64_t> ReadableStreamSource::tryGetLength(StreamEncoding encoding) {
  return kj::none;
}

kj::Promise<kj::Array<byte>> ReadableStreamSource::readAllBytes(uint64_t limit) {
  AllReader allReader(addPtrToThis(), limit);
  co_return co_await allReader.readAllBytes();
}

kj::Promise<kj::String> ReadableStreamSource::readAllText(
    uint64_t limit, ReadAllTextOption option) {
  AllReader allReader(addPtrToThis(), limit);
  co_return co_await allReader.readAllText(option);
}

void ReadableStreamSource::cancel(kj::Exception reason) {}

kj::Maybe<ReadableStreamSource::Tee> ReadableStreamSource::tryTee(uint64_t limit) {
  return kj::none;
}

kj::Maybe<size_t> ReadableStreamSource::tryReadSync(
    kj::ArrayPtr<kj::byte> buffer, size_t minBytes) {
  return kj::none;
}

bool WritableStreamSink::tryWriteSync(kj::ArrayPtr<const byte> buffer) {
  return false;
}

bool WritableStreamSink::tryWriteSync(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) {
  return false;
}

kj::Maybe<kj::Promise<DeferredProxy<void>>> WritableStreamSink::tryPumpFrom(
    kj::Ptr<ReadableStreamSource> input, bool end) {
  return kj::none;
}

kj::Promise<kj::Exception> WritableStreamSink::whenWriteDisconnected() {
  return kj::NEVER_DONE;
}

kj::Promise<DeferredProxy<void>> pumpOwnedSourceToSink(
    kj::Own<ReadableStreamSource> source, kj::Own<WritableStreamSink> sink, bool end) {
  struct Holder: public kj::Refcounted {
    kj::Own<WritableStreamSink> sink;
    kj::Own<ReadableStreamSource> source;
    bool done = false;

    Holder(kj::Own<WritableStreamSink> sink, kj::Own<ReadableStreamSource> source)
        : sink(kj::mv(sink)),
          source(kj::mv(source)) {}
    ~Holder() noexcept(false) {
      if (!done) {
        // It appears the pump was canceled. We should make sure this propagates back to the
        // source stream. This is important in particular when we're implementing the response
        // pump for an HTTP event (see Response::send()). Presumably it was canceled because the
        // client disconnected. If we don't cancel the source, then if the source is one end of
        // a TransformStream, the write end will just hang. Of course, this is fine if there are
        // no waitUntil()s running, because the whole I/O context will be canceled anyway. But if
        // there are waitUntil()s, then the application probably expects to get an exception from
        // the write() on cancellation, rather than have it hang.
        source->cancel(KJ_EXCEPTION(DISCONNECTED, "pump canceled"));
      }
    }

    void fail(const kj::Exception& exception) {
      sink->abort(exception.clone());
      source->cancel(exception.clone());
      done = true;
    }
  };

  auto holder = kj::rc<Holder>(kj::mv(sink), kj::mv(source));

  // Both phases of the pump race against the sink reporting that its writes can no longer
  // succeed. Without this, a source that is idle -- waiting for data that may never come -- would
  // keep the pump parked long after the destination went away. The join drops the losing side
  // before the continuation runs, so fail() never overlaps an in-flight pump operation.
  auto& sinkRef = *holder->sink;
  return holder->source->pumpTo(holder->sink->getPtr(), end)
      .exclusiveJoin(rejectWhenWriteDisconnected<DeferredProxy<void>>(sinkRef))
      .then([holder = holder.addRef()](DeferredProxy<void> proxy) mutable -> DeferredProxy<void> {
    auto& sinkRef = *holder->sink;
    proxy.proxyTask = proxy.proxyTask.exclusiveJoin(rejectWhenWriteDisconnected<void>(sinkRef))
                          .catch_([holder = holder.addRef()](kj::Exception&& exception) mutable {
      holder->fail(exception);
      kj::throwException(kj::mv(exception));
    }).attach(holder.addRef());
    holder->done = true;
    return kj::mv(proxy);
  }, [holder = holder.addRef()](kj::Exception&& exception) mutable -> DeferredProxy<void> {
    holder->fail(exception);
    kj::throwException(kj::mv(exception));
  });
}

jsg::JsValue exceptionToCancelReason(jsg::Lock& js, kj::Exception exception) {
  KJ_IF_SOME(serialized, exception.getDetail(SERIALIZED_CANCEL_REASON_DETAIL_ID)) {
    // The bytes came from another isolate, possibly a different runtime version; if they cannot be
    // read, the exception itself is still a faithful description of what happened.
    return js.tryCatch([&]() -> jsg::JsValue {
      // The value crossed a JS RPC boundary, so it is read the way the RPC layer reads every other
      // value from a peer: at the wire format version JS RPC pins, and without carrying over the
      // stack of any error in it.
      jsg::Deserializer deserializer(js, serialized, kj::none, kj::none,
          jsg::Deserializer::Options{
            .version = 15,
            .readHeader = true,
            .preserveStackInErrors = false,
          });
      return deserializer.readValue(js);
    }, [&](jsg::Value&& error) -> jsg::JsValue {
      return js.exceptionToJsValue(kj::mv(exception)).getHandle(js);
    });
  }
  return js.exceptionToJsValue(kj::mv(exception)).getHandle(js);
}

// =======================================================================================

ReadableStreamInternalController::~ReadableStreamInternalController() noexcept(false) {
  if (readState.is<ReaderLocked>()) {
    readState.transitionTo<Unlocked>();
  }
}

jsg::Ref<ReadableStream> ReadableStreamInternalController::addRef() {
  return owner.assertLive().addRef();
}

kj::Maybe<jsg::Promise<ReadResult>> ReadableStreamInternalController::read(
    jsg::Lock& js, kj::Maybe<ByobOptions> maybeByobOptions) {

  if (isPendingClosure) {
    return js.rejectedPromise<ReadResult>(
        js.typeError("This ReadableStream belongs to an object that is closing."_kj));
  }

  // It's worth mentioning the fact that the implementation here has always
  // been non-standard. The spec requires that the read() return the same
  // kind of TypedArray as was passed in, but this implementation has always
  // instead returned a Uint8Array over the same backing memory. This is
  // non-conformant but cannot be changed without a compat flag and there's
  // never been a strong motivation to do so.

  kj::Maybe<jsg::JsArrayBufferView> maybeBufferView;
  size_t atLeast = 1;

  KJ_IF_SOME(byobOptions, maybeByobOptions) {
    auto view = byobOptions.bufferView.getHandle(js);
    atLeast = byobOptions.atLeast.orDefault(atLeast);
    if (byobOptions.detachBuffer) {
      if (!view.isDetachable()) {
        return js.rejectedPromise<ReadResult>(
            js.typeError("Unable to use non-detachable ArrayBuffer"_kj));
      }
      view = view.detachAndTake(js);
    }
    maybeBufferView = view;
  }

  auto getOrInitStore = [&](bool errorCase = false) -> kj::Maybe<jsg::JsArrayBufferView> {
    KJ_IF_SOME(byobView, maybeBufferView) {
      return byobView;
    }

    if (errorCase) {
      return jsg::JsUint8Array::tryCreate(js, 0).map(
          [](auto& u8) { return jsg::JsArrayBufferView(u8); });
    }
    return jsg::JsUint8Array::tryCreate(js, UnderlyingSource::DEFAULT_AUTO_ALLOCATE_CHUNK_SIZE)
        .map([](auto& u8) { return jsg::JsArrayBufferView(u8); });
  };

  disturbed = true;

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      if (maybeByobOptions != kj::none && FeatureFlags::get(js).getInternalStreamByobReturn()) {
        // When using the BYOB reader, we must return a sized-0 Uint8Array that is backed
        // by the ArrayBuffer passed in the options.
        KJ_IF_SOME(store, getOrInitStore(true)) {
          return js.resolvedPromise(ReadResult{
            .value = jsg::JsValue(store.getBuffer().newUint8View(0, 0)).addRef(js),
            .done = true,
          });
        } else {
          return js.rejectedPromise<ReadResult>(
              js.typeError("Unable to allocate memory for read"_kj));
        }
      }
      return js.resolvedPromise(ReadResult{.done = true});
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      return js.rejectedPromise<ReadResult>(errored.getHandle(js));
    }
    KJ_CASE_ONEOF(readable, Readable) {
      // TODO(conform): Requiring serialized read requests is non-conformant, but we've never had a
      //   use case for them. At one time, our implementation of TransformStream supported multiple
      //   simultaneous read requests, but it is highly unlikely that anyone relied on this. Our
      //   ReadableStream implementation that wraps native streams has never supported them, our
      //   TransformStream implementation is primarily (only?) used for constructing manually
      //   streamed Responses, and no teed ReadableStream has ever supported them.
      if (readPending) {
        return js.rejectedPromise<ReadResult>(js.typeError(
            "This ReadableStream only supports a single pending read request at a time."_kj));
      }
      readPending = true;

      KJ_IF_SOME(store, getOrInitStore()) {
        // byteOffset/byteLength are copied out of the in-cage v8::ArrayBufferView metadata on the
        // BYOB path, so a corrupted view could place the destination outside the allocation. Bound
        // them against the BackingStore's length, which lives outside the V8 sandbox and so is not
        // reachable from an in-cage write. Testing byteOffset first keeps the subtraction from
        // underflowing and avoids summing two untrusted lengths; that stays correct no matter how
        // large the sandbox, and hence the maximum buffer size, becomes.
        size_t byteLength = store.size();
        size_t byteOffset = store.getOffset();
        auto backingSize = store.getBuffer().backingStoreSize();
        if (byteOffset > backingSize || byteLength > backingSize - byteOffset) {
          readPending = false;
          return js.rejectedPromise<ReadResult>(
              js.typeError("BYOB read destination view exceeds backing buffer bounds."_kj));
        }

        // A resizable ArrayBuffer may shrink while the read is pending, so narrow the request to
        // the live size now. The continuation below re-validates against the size at completion
        // time.
        if (store.isResizable()) {
          // Note that we measure against the buffer's live size, not the view's: a
          // fixed-length view over a shrunken buffer reports itself fully out-of-bounds
          // (size 0) even when part of its range is still backed by live buffer memory.
          auto currentByteLength = store.getBuffer().size();
          if (byteOffset >= currentByteLength) {
            readPending = false;
            // The view's own offset may extend beyond the shrunken buffer, so the
            // zero-length result view is created at offset 0 instead.
            return js.resolvedPromise(ReadResult{
              .value = jsg::JsValue(store.getBuffer().newUint8View(0, 0)).addRef(js),
              .done = false,
            });
          }
          if (byteOffset + byteLength > currentByteLength) {
            byteLength = currentByteLength - byteOffset;
            if (atLeast > byteLength) {
              atLeast = byteLength > 0 ? byteLength : 1;
            }
          }
        }

        // Reads land in a kj-heap buffer outside the V8 sandbox rather than directly in the
        // BackingStore. tryRead() completes on the kj event loop without the isolate lock, and when
        // MPK protects isolate memory the sandbox pages carry the isolate's protection key, so a
        // write from that context faults: SIGSEGV for a memcpy, or EFAULT for a write the kernel
        // performs on our behalf. The continuation below copies into the BackingStore under the lock,
        // after re-validating that it is still attached and large enough. Routing through a temporary
        // also means a buffer detached mid-read never receives a late write, which would otherwise
        // corrupt whatever now owns the transferred BackingStore.
        //
        // The buffer is owned by the kj promise chain, and the bytes that were read are handed to
        // the continuation below as a value. Ownership must not rest with the continuation
        // instead: that is held by a JS heap object, which the garbage collector may reclaim while
        // the read is still in flight, whereas the kj chain is torn down only when the read
        // completes or is cancelled, and cancellation destroys the read before what it is reading
        // into.
        KJ_ASSERT(atLeast <= byteLength, "minBytes must not exceed maxBytes in tryRead");

        auto tempBuffer = kj::heapArray<kj::byte>(byteLength);
        auto bytes = tempBuffer.asPtr();

        // Fast path: attempt to complete the read synchronously, avoiding a trip through the KJ
        // event loop when the data is already available (e.g. buffered decompressed data or a
        // pending write on an identity transform).
        kj::Maybe<size_t> maybeSyncAmount;
        KJ_TRY {
          maybeSyncAmount = state.requireActiveUnsafe()->tryReadSync(bytes, atLeast);
        }
        KJ_CATCH(exception) {
          // tryReadSync() may throw when a synchronous read is possible but fails. Handle the
          // failure exactly like the asynchronous error path below.
          readPending = false;
          auto error = jsg::JsValue(js.exceptionToJs(kj::mv(exception)).getHandle(js));
          if (!state.is<StreamStates::Errored>()) {
            doError(js, error);
          }
          return js.rejectedPromise<ReadResult>(error);
        }

        KJ_IF_SOME(amount, maybeSyncAmount) {
          // The read completed synchronously. No JS has run since the buffer was set up, so it
          // cannot have been detached or resized — no revalidation needed.
          readPending = false;
          KJ_ASSERT(amount <= byteLength);
          if (amount == 0) {
            if (!state.is<StreamStates::Errored>()) {
              doClose(js);
            }
            KJ_IF_SOME(o, owner) {
              o->signalEof(js);
            }
            if (maybeByobOptions != kj::none &&
                FeatureFlags::get(js).getInternalStreamByobReturn()) {
              return js.resolvedPromise(ReadResult{
                .value = jsg::JsValue(store.getBuffer().newUint8View(0, 0)).addRef(js),
                .done = true,
              });
            }
            return js.resolvedPromise(ReadResult{.done = true});
          }

          // Copy from the temp buffer into the BackingStore (same as the async completion path).
          KJ_ASSERT(byteOffset <= store.getBuffer().size() &&
              amount <= store.getBuffer().size() - byteOffset);
          store.getBuffer()
              .asArrayPtr()
              .slice(byteOffset, byteOffset + amount)
              .copyFrom(tempBuffer.first(amount));

          return js.resolvedPromise(ReadResult{
            .value = jsg::JsValue(store.getBuffer().newUint8View(byteOffset, amount)).addRef(js),
            .done = false,
          });
        }

        auto readSource = state.requireActiveUnsafe().addRef();
        auto promise = kj::evalNow([&]() -> kj::Promise<kj::Array<kj::byte>> {
          return readSource->tryRead(bytes.begin(), atLeast, bytes.size())
              .then([tempBuffer = kj::mv(tempBuffer)](size_t amount) mutable {
            KJ_ASSERT(amount <= tempBuffer.size());
            return tempBuffer.first(amount).attach(kj::mv(tempBuffer));
          }).attach(kj::mv(readSource));
        });
        KJ_IF_SOME(readerLock, readState.tryGetUnsafe<ReaderLocked>()) {
          promise = KJ_ASSERT_NONNULL(readerLock.getCanceler())->wrap(kj::mv(promise));
        }

        // TODO(soon): We use awaitIoLegacy() here because if the stream terminates in JavaScript
        // in this same isolate, then the promise may actually be waiting on JavaScript to do
        // something, and so should not be considered waiting on external I/O. We will need to use
        // registerPendingEvent() manually when reading from an external stream. Ideally, we would
        // refactor the implementation so that when waiting on a JavaScript stream, we strictly use
        // jsg::Promises and not kj::Promises, so that it doesn't look like I/O at all, and there's
        // no need to drop the isolate lock and take it again every time some data is read/written.
        // That's a larger refactor, though.
        auto& ioContext = IoContext::current();
        IoContext::AwaitIoOperation traceOperation(ioContext, "stream_read"_kj);
        return ioContext.awaitIoLegacy(js, kj::mv(promise))
            .then(js,
                ioContext.addFunctor(
                    [ref = addRef(), store = store.addRef(js), byteOffset, byteLength,
                        isByob = maybeByobOptions != kj::none](jsg::Lock& js, IoContext& ioContext,
                        kj::Array<kj::byte> tempBuffer) mutable -> jsg::Promise<ReadResult> {
          auto& controller = static_cast<ReadableStreamInternalController&>(ref->getController());
          auto view = store.getHandle(js);
          controller.readPending = false;
          size_t amount = tempBuffer.size();
          KJ_ASSERT(amount <= byteLength);
          if (amount == 0) {
            if (!controller.state.is<StreamStates::Errored>()) {
              controller.doClose(js);
            }
            KJ_IF_SOME(o, controller.owner) {
              o->signalEof(js);
            }
            if (isByob && FeatureFlags::get(js).getInternalStreamByobReturn()) {
              // When using the BYOB reader, we must return a sized-0 Uint8Array that is backed
              // by the ArrayBuffer passed in the options.
              return js.resolvedPromise(ReadResult{
                .value = jsg::JsValue(view.getBuffer().newUint8View(0, 0)).addRef(js),
                .done = true,
              });
            }
            return js.resolvedPromise(ReadResult{.done = true});
          }

          // We have to check to see if the store was detached or resized while we were waiting
          // for the read to complete.
          if (view.isDetached()) {
            // If the buffer was detached, we resolve with a new zero-length ArrayBuffer.
            // The bytes that were read are lost, but this is a valid result.

            // Silly user, trix are for kids.
            ioContext.logWarningOnce(
                "A buffer that was being used for a read operation on a ReadableStream was detached "
                "while the read was pending. The read completed with a zero-length buffer and the "
                "data that was read is lost. Avoid detaching buffers that are being used for active "
                "read operations on streams, or use the streams_byob_reader_detaches_buffer "
                "compatibility flag, to prevent this from happening."_kj);

            return js.resolvedPromise(ReadResult{
              .value = jsg::JsValue(jsg::JsUint8Array::create(js, 0)).addRef(js),
              .done = false,
            });
          }

          // Re-derive the deliverable length from the size the buffer has now. byteOffset and
          // amount are compared against it without being summed, for the same reason as the bounds
          // check at read time.
          auto liveLength = view.getBuffer().size();
          if (byteOffset > liveLength || amount > liveLength - byteOffset) {
            // If the buffer was resized smaller, we return a truncated result.

            ioContext.logWarningOnce(
                "A buffer that was being used for a read operation on a ReadableStream was resized "
                "smaller while the read was pending. The read completed with a truncated buffer "
                "containing only the bytes that fit within the new size. Avoid resizing buffers "
                "that are being used for active read operations on streams, or use the "
                "streams_byob_reader_detaches_buffer compatibility flag, to prevent this from "
                "happening."_kj);

            if (byteOffset >= liveLength) {
              // The view's own offset extends beyond the shrunken buffer, so the
              // zero-length result view is created at offset 0 instead.
              return js.resolvedPromise(ReadResult{
                .value = jsg::JsValue(view.getBuffer().newUint8View(0, 0)).addRef(js),
                .done = false,
              });
            }
            amount = liveLength - byteOffset;
          }

          // Deliver the bytes from the temporary into the caller's BackingStore. The checks above
          // guarantee the buffer is still attached and that [byteOffset, byteOffset + amount) lies
          // within its live length, and `amount <= tempBuffer.size()`.
          KJ_ASSERT(byteOffset <= liveLength && amount <= liveLength - byteOffset);
          view.getBuffer()
              .asArrayPtr()
              .slice(byteOffset, byteOffset + amount)
              .copyFrom(tempBuffer.first(amount));

          // Return a Uint8Array over the bytes that were read so the script can see how
          // many bytes were read. Reads always resolve with a Uint8Array over the same
          // buffer that backed the read, regardless of the view type provided in the
          // read options.
          return js.resolvedPromise(ReadResult{
            .value = jsg::JsValue(view.getBuffer().newUint8View(byteOffset, amount)).addRef(js),
            .done = false,
          });
        }),
                ioContext.addFunctor([ref = addRef()](jsg::Lock& js,
                                         jsg::Value reason) mutable -> jsg::Promise<ReadResult> {
          auto& controller = static_cast<ReadableStreamInternalController&>(ref->getController());
          controller.readPending = false;
          auto error = jsg::JsValue(reason.getHandle(js));
          if (!controller.state.is<StreamStates::Errored>()) {
            controller.doError(js, error);
          }

          // The read's promise adopts this one and carries the error to the caller. Mark it as
          // handled: it is returned already rejected, and the handler that adopts it is attached
          // only in a later microtask, so it could otherwise be reported as unhandled first.
          return rejectedMaybeHandledPromise<ReadResult>(js, error, true);
        }));
      } else {
        return js.rejectedPromise<ReadResult>(
            js.typeError("Unable to allocate memory for read"_kj));
      }
    }
  }
  KJ_UNREACHABLE;
}

kj::Maybe<jsg::Promise<DrainingReadResult>> ReadableStreamInternalController::drainingRead(
    jsg::Lock& js, size_t maxRead) {
  // InternalController does not support draining reads fully since all reads are
  // async. We implement a simplified version that just performs a normal read
  // like read(). The significant difference is that with JS-backed streams, a draining
  // read will pull any already enqueued data from the stream buffer and try synchronously
  // pumping the stream for more data until either maxRead is satisfied or the stream
  // indicates EOF, error, or that it needs to wait for more data. Most internal streams
  // provide data only asynchronously, making drainingRead effectively the same as read();
  // however, sources that buffer internally (e.g. compression) can serve the read
  // synchronously via tryReadSync(), in which case we deliver the buffered data without
  // a trip through the event loop, which comes closest to the draining intent.

  if (isPendingClosure) {
    return js.rejectedPromise<DrainingReadResult>(
        js.typeError("This ReadableStream belongs to an object that is closing."_kj));
  }

  static constexpr size_t kAtLeast = 1;

  disturbed = true;

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      return js.resolvedPromise(DrainingReadResult{.done = true});
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      return js.rejectedPromise<DrainingReadResult>(errored.addRef(js));
    }
    KJ_CASE_ONEOF(readable, Readable) {
      if (readPending) {
        return js.rejectedPromise<DrainingReadResult>(js.typeError(
            "This ReadableStream only supports a single pending read request at a time."_kj));
      }
      readPending = true;

      // TODO(later): In the case that maxRead is large, we may consider splitting this into
      // multiple reads to avoid allocating too large of a buffer at once. The draining read
      // result can handle multiple chunks so this would be feasible at the cost of more
      // read calls. For now we just do a single read up to maxRead.
      // At the very least, we cap maxRead to some reasonable limit to avoid
      // potential OOM issues.
      static constexpr size_t kMaxReadCap = 1 * 1024 * 1024;  // 1 MB
      maxRead = kj::min(maxRead, kMaxReadCap);

      if (maxRead == 0) {
        // No data requested, return empty result.
        // This really shouldn't ever happen but let's handle it gracefully.
        readPending = false;
        return js.resolvedPromise(DrainingReadResult{
          .chunks = nullptr,
          .done = false,
        });
      }

      auto store = kj::heapArray<kj::byte>(maxRead);
      auto bytes = store.asPtr();

      // Fast path: attempt to complete the read synchronously, avoiding a trip through the
      // KJ event loop when data is already available (e.g. buffered compressed output). A
      // single synchronous read of everything the source has buffered is exactly the
      // draining behavior this method approximates.
      kj::Maybe<size_t> maybeSyncAmount;
      KJ_TRY {
        maybeSyncAmount = readable->tryReadSync(bytes, kAtLeast);
      }
      KJ_CATCH(exception) {
        readPending = false;
        auto error = jsg::JsValue(js.exceptionToJs(kj::mv(exception)).getHandle(js));
        if (!state.is<StreamStates::Errored>()) {
          doError(js, error);
        }
        return js.rejectedPromise<DrainingReadResult>(error);
      }

      KJ_IF_SOME(amount, maybeSyncAmount) {
        readPending = false;
        KJ_ASSERT(amount <= store.size());
        if (amount == 0) {
          if (!state.is<StreamStates::Errored>()) {
            doClose(js);
          }
          KJ_IF_SOME(o, owner) {
            o->signalEof(js);
          }
          return js.resolvedPromise(DrainingReadResult{.done = true});
        }
        return js.resolvedPromise(DrainingReadResult{
          .chunks = kj::arr(store.slice(0, amount).attach(kj::mv(store))), .done = false});
      }

      // The buffer is owned by the kj promise chain rather than by the continuation below. See the
      // corresponding comment in read().
      auto readSource = readable.addRef();
      auto promise = kj::evalNow([&]() -> kj::Promise<kj::Array<kj::byte>> {
        return readSource->tryRead(bytes.begin(), kAtLeast, bytes.size())
            .then([store = kj::mv(store)](size_t amount) mutable {
          KJ_ASSERT(amount <= store.size());
          return store.first(amount).attach(kj::mv(store));
        }).attach(kj::mv(readSource));
      });
      KJ_IF_SOME(readerLock, readState.tryGetUnsafe<ReaderLocked>()) {
        promise = KJ_ASSERT_NONNULL(readerLock.getCanceler())->wrap(kj::mv(promise));
      }

      auto& ioContext = IoContext::current();
      IoContext::AwaitIoOperation traceOperation(ioContext, "stream_read"_kj);
      return ioContext.awaitIoLegacy(js, kj::mv(promise))
          .then(js,
              ioContext.addFunctor(
                  [ref = addRef()](jsg::Lock& js,
                      kj::Array<kj::byte> store) mutable -> jsg::Promise<DrainingReadResult> {
        auto& controller = static_cast<ReadableStreamInternalController&>(ref->getController());
        controller.readPending = false;
        if (store.size() == 0) {
          if (!controller.state.is<StreamStates::Errored>()) {
            controller.doClose(js);
          }
          KJ_IF_SOME(o, controller.owner) {
            o->signalEof(js);
          }
          return js.resolvedPromise(DrainingReadResult{.done = true});
        }
        // Return the bytes that were read so the script can see how many there were.
        return js.resolvedPromise(
            DrainingReadResult{.chunks = kj::arr(kj::mv(store)), .done = false});
      }),
              ioContext.addFunctor(
                  [ref = addRef()](jsg::Lock& js,
                      jsg::Value reason) mutable -> jsg::Promise<DrainingReadResult> {
        auto& controller = static_cast<ReadableStreamInternalController&>(ref->getController());
        controller.readPending = false;
        auto error = jsg::JsValue(reason.getHandle(js));
        if (!controller.state.is<StreamStates::Errored>()) {
          controller.doError(js, error);
        }

        // Marked as handled for the same reason as the read() continuation above: the draining
        // read's promise adopts this one, but only in a later microtask.
        return rejectedMaybeHandledPromise<DrainingReadResult>(js, error, true);
      }));
    }
  }
  KJ_UNREACHABLE;
}

jsg::Promise<void> ReadableStreamInternalController::pipeTo(
    jsg::Lock& js, WritableStreamController& destination, PipeToOptions options) {

  KJ_DASSERT(!isLockedToReader());
  KJ_DASSERT(!destination.isLockedToWriter());

  if (isPendingClosure) {
    return js.rejectedPromise<void>(
        js.typeError("This ReadableStream belongs to an object that is closing."_kj));
  }

  disturbed = true;
  KJ_IF_SOME(promise, destination.tryPipeFrom(js, owner.assertLive().addRef(), kj::mv(options))) {
    return kj::mv(promise);
  }

  return js.rejectedPromise<void>(
      js.typeError("This ReadableStream cannot be piped to this WritableStream."_kj));
}

jsg::Promise<void> ReadableStreamInternalController::cancel(
    jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason) {
  disturbed = true;

  KJ_IF_SOME(errored, state.tryGetUnsafe<StreamStates::Errored>()) {
    return js.rejectedPromise<void>(errored.getHandle(js));
  }

  doCancel(js, maybeReason);

  return js.resolvedPromise();
}

void ReadableStreamInternalController::doCancel(
    jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason) {
  auto exception = reasonToException(js, maybeReason);
  KJ_IF_SOME(locked, readState.tryGetUnsafe<PipeLocked>()) {
    locked.cancelPump(exception);
  }
  KJ_IF_SOME(locked, readState.tryGetUnsafe<ReaderLocked>()) {
    KJ_IF_SOME(canceler, locked.getCanceler()) {
      canceler->cancel(exception.clone());
    }
  }
  KJ_IF_SOME(readable, state.tryGetUnsafe<Readable>()) {
    readable->cancel(kj::mv(exception));
    doClose(js);
  }
}

void ReadableStreamInternalController::doClose(jsg::Lock& js) {
  // If already in a terminal state, nothing to do.
  if (state.isTerminal()) return;

  state.transitionTo<StreamStates::Closed>();
  KJ_IF_SOME(locked, readState.tryGetUnsafe<ReaderLocked>()) {
    maybeResolvePromise(js, locked.getClosedFulfiller());
  }
  // When PipeLocked, we must NOT release the pipe lock here: the pipe machinery holds a
  // kj::Ptr to the PipeController that lives in the PipeLocked state, and destroying it
  // out from under that pointer is not allowed. The pipe machinery observes the closed
  // state and releases the lock itself via releasePipeLock().
}

void ReadableStreamInternalController::doError(jsg::Lock& js, jsg::JsValue reason) {
  // If already in a terminal state, nothing to do.
  if (state.isTerminal()) return;

  state.transitionTo<StreamStates::Errored>(reason.addRef(js));
  KJ_IF_SOME(locked, readState.tryGetUnsafe<ReaderLocked>()) {
    maybeRejectPromise<void>(js, locked.getClosedFulfiller(), reason);
  }
  // When PipeLocked, we must NOT release the pipe lock here — see doClose() above.
}

ReadableStreamController::Tee ReadableStreamInternalController::tee(jsg::Lock& js) {
  JSG_REQUIRE(
      !isLockedToReader(), TypeError, "This ReadableStream is currently locked to a reader.");
  JSG_REQUIRE(
      !isPendingClosure, TypeError, "This ReadableStream belongs to an object that is closing.");
  JSG_REQUIRE(!(readPending && state.is<Readable>()), TypeError,
      "This ReadableStream only supports a single pending read request at a time.");
  readState.transitionTo<Locked>();
  disturbed = true;
  // The branches of a legacy stream are legacy streams by construction: they are built directly
  // over this controller's state and sources, not through the implementation dispatch in
  // JsReadableStream::create().
  // NOLINTBEGIN(workerd-legacy-stream-alloc)
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      // Create two closed ReadableStreams.
      return Tee{
        .branch1 = js.alloc<ReadableStream>(kj::heap<ReadableStreamInternalController>(closed)),
        .branch2 = js.alloc<ReadableStream>(kj::heap<ReadableStreamInternalController>(closed)),
      };
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      // Create two errored ReadableStreams.
      return Tee{
        .branch1 = js.alloc<ReadableStream>(
            kj::heap<ReadableStreamInternalController>(errored.addRef(js))),
        .branch2 = js.alloc<ReadableStream>(
            kj::heap<ReadableStreamInternalController>(errored.addRef(js))),
      };
    }
    KJ_CASE_ONEOF(readable, Readable) {
      auto& ioContext = IoContext::current();

      auto makeTee = [&](kj::Own<ReadableStreamSource> b1,
                         kj::Own<ReadableStreamSource> b2) -> Tee {
        doClose(js);
        return Tee{
          .branch1 = js.alloc<ReadableStream>(ioContext, kj::mv(b1)),
          .branch2 = js.alloc<ReadableStream>(ioContext, kj::mv(b2)),
        };
      };

      auto bufferLimit = ioContext.getLimitEnforcer().getBufferingLimit();
      KJ_IF_SOME(tee, readable->tryTee(bufferLimit)) {
        // This ReadableStreamSource has an optimized tee implementation.
        return makeTee(kj::mv(tee.branches[0]), kj::mv(tee.branches[1]));
      }

      auto tee = kj::newTee(kj::heap<TeeAdapter>(kj::mv(readable)), bufferLimit);

      return makeTee(kj::heap<TeeBranch>(newTeeErrorAdapter(kj::mv(tee.branches[0]))),
          kj::heap<TeeBranch>(newTeeErrorAdapter(kj::mv(tee.branches[1]))));
    }
  }
  // NOLINTEND(workerd-legacy-stream-alloc)

  KJ_UNREACHABLE;
}

kj::Maybe<kj::Rc<ReadableStreamSource>> ReadableStreamInternalController::removeSource(
    jsg::Lock& js, bool ignoreDisturbed) {
  JSG_REQUIRE(
      !isLockedToReader(), TypeError, "This ReadableStream is currently locked to a reader.");
  JSG_REQUIRE(!disturbed || ignoreDisturbed, TypeError, "This ReadableStream is disturbed.");

  readState.transitionTo<Locked>();
  disturbed = true;

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      class NullSource final: public ReadableStreamSource {
       public:
        kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
          return static_cast<size_t>(0);
        }

        kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
          // EOF is a valid synchronous answer.
          return static_cast<size_t>(0);
        }

        kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
          return static_cast<uint64_t>(0);
        }
      };

      return kj::Rc<ReadableStreamSource>(kj::heap<NullSource>());
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      kj::throwException(js.exceptionToKj(errored.addRef(js)));
    }
    KJ_CASE_ONEOF(readable, Readable) {
      auto result = kj::mv(readable).take();
      state.transitionTo<StreamStates::Closed>();
      return kj::mv(result);
    }
  }

  KJ_UNREACHABLE;
}

bool ReadableStreamInternalController::lockReader(jsg::Lock& js, kj::Ptr<Reader> reader) {
  if (isLockedToReader()) {
    return false;
  }

  auto prp = js.newPromiseAndResolver<void>();
  prp.promise.markAsHandled(js);

  auto lock = ReaderLocked(
      reader, kj::mv(prp.resolver), IoContext::current().addObject(kj::heap<kj::Canceler>()));

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      maybeResolvePromise(js, lock.getClosedFulfiller());
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      maybeRejectPromise<void>(js, lock.getClosedFulfiller(), errored.getHandle(js));
    }
    KJ_CASE_ONEOF(readable, Readable) {
      // Nothing to do.
    }
  }

  readState.transitionTo<ReaderLocked>(kj::mv(lock));
  reader->attach(addRef(), kj::mv(prp.promise));
  return true;
}

void ReadableStreamInternalController::releaseReader(
    kj::Ptr<Reader> reader, kj::Maybe<jsg::Lock&> maybeJs) {
  KJ_IF_SOME(stored, readState.tryGetUnsafe<ReaderLocked>()) {
    if (maybeJs == kj::none) {
      // Destruction clears traced handles in place and leaves the stream locked.
      stored.clear();
      return;
    }
    if (maybeJs != kj::none) {
      KJ_IF_SOME(canceler, stored.getCanceler()) {
        JSG_REQUIRE(canceler->isEmpty(), TypeError,
            "Cannot call releaseLock() on a reader with outstanding read promises.");
      }
    }
    auto locked = kj::mv(stored);
    KJ_IF_SOME(js, maybeJs) {
      reader->release();
      readState.transitionTo<Unlocked>();
      maybeRejectPromise<void>(js, locked.getClosedFulfiller(),
          js.typeError("This ReadableStream reader has been released."_kj));
    }
    locked.clear();
  }
}

void WritableStreamInternalController::Writable::abort(kj::Exception&& ex) {
  canceler.cancel(ex.clone());
  sink->abort(kj::mv(ex));
}

WritableStreamInternalController::~WritableStreamInternalController() noexcept(false) {
  if (writeState.is<WriterLocked>()) {
    writeState.transitionTo<Unlocked>();
  }
}

jsg::Ref<WritableStream> WritableStreamInternalController::addRef() {
  return owner.assertLive().addRef();
}

jsg::Promise<void> WritableStreamInternalController::write(
    jsg::Lock& js, jsg::Optional<jsg::JsValue> value) {
  if (isPendingClosure) {
    return js.rejectedPromise<void>(
        js.typeError("This WritableStream belongs to an object that is closing."_kj));
  }
  if (isClosedOrClosing()) {
    return js.rejectedPromise<void>(js.typeError("This WritableStream has been closed."_kj));
  }
  if (isPiping()) {
    return js.rejectedPromise<void>(
        js.typeError("This WritableStream is currently being piped to."_kj));
  }

  static const auto processChunk =
      [](jsg::Lock& js, kj::Maybe<jsg::JsValue> value) -> kj::Maybe<kj::Array<kj::byte>> {
    KJ_IF_SOME(chunk, value) {
      KJ_IF_SOME(ab, chunk.tryCast<jsg::JsArrayBuffer>()) {
        if (ab.size() > 0) return ab.copy();
        return kj::none;
      } else KJ_IF_SOME(sab, chunk.tryCast<jsg::JsSharedArrayBuffer>()) {
        if (sab.size() > 0) return sab.copy();
        return kj::none;
      } else KJ_IF_SOME(view, chunk.tryCast<jsg::JsArrayBufferView>()) {
        if (view.size() > 0) return jsg::JsBufferSource(view).copy();
        return kj::none;
      } else if (chunk.isString()) {
        // While slightly outside of spec, we can allow writing strings by converting those
        // to UTF-8 bytes. This is an ergonomic improvement to avoid forcing users to create
        // a TextEncoder just to write strings to a stream, which is an exceedingly common
        // use case.
        auto str = chunk.toString(js);
        auto ptr = str.asBytes();
        return ptr.attach(kj::mv(str));
      } else {
        // TODO(later): This really ought to return a rejected promise and not a sync throw.
        throwTypeErrorAndConsoleWarn(
            "This TransformStream is being used as a byte stream, but received an object of "
            "non-ArrayBuffer/ArrayBufferView type on its writable side.");
        // The throwTypeErrorAndConsoleWarn is marked [[noreturn]]
      }
      KJ_UNREACHABLE;
    }
    return kj::none;
  };

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      // Handled by isClosedOrClosing().
      KJ_UNREACHABLE;
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      return js.rejectedPromise<void>(errored.getHandle(js));
    }
    KJ_CASE_ONEOF(writable, IoOwn<Writable>) {
      // Because writes happen outside of the isolate lock, and because ArrayBuffers
      // might not be detached by the Writer, or might be detached after being written,
      // or might be resizable and resized after being written, processChunk always
      // creates a safe copy of the data to be written in a kj::Array<kj::byte>
      KJ_IF_SOME(data, processChunk(js, value)) {
        size_t len = data.size();

        // Fast path: complete the write synchronously when ALL of:
        // - The queue is empty and no write loop is running. Anything queued must complete first
        //   (FIFO), and a write loop may still be active with an empty queue while settling the
        //   just-popped event (so `writeLoopRunning` is checked in addition to `queue.empty()`).
        // - No abort is pending.
        // - No explicit high water mark is configured. This path skips the write-buffer
        //   accounting; with a high water mark set that accounting is observable through
        //   writer.desiredSize and writer.ready, so such writes must take the queued path.
        // - We are not running in an actor. An actor's output gate must serialize with writes,
        //   and there is currently no synchronous way to check that the gate is open.
        //
        // TODO(perf): Consider adding a synchronous "output gate is open" check so that actors
        // can also take this fast path when no storage writes are pending.
        if (len > 0 && queue.empty() && !writeLoopRunning && maybePendingAbort == kj::none &&
            maybeHighWaterMark == kj::none && IoContext::current().getActor() == kj::none) {
          bool syncSuccess = false;
          KJ_TRY {
            KJ_IF_SOME(activeWritable, state.tryGetUnsafe<IoOwn<Writable>>()) {
              syncSuccess = activeWritable->sink->tryWriteSync(data);
            }
          }
          KJ_CATCH(exception) {
            // The failed write was never queued, so reject it directly. Exception conversion
            // can reenter JS and enqueue other writes that we still need to drain.
            auto jsErr = js.exceptionToJs(kj::mv(exception));
            auto handle = jsg::JsValue(jsErr.getHandle(js));
            abortAndDrain(js, handle);
            return js.rejectedPromise<void>(handle);
          }
          if (syncSuccess) {
            // The write completed synchronously, so there is nothing to queue. The write buffer
            // accounting would net out to zero and is unobservable here (no high water mark is
            // configured, per the check above), so we skip it entirely (also avoiding a spurious
            // backpressure toggle), but we still inform the observer that a chunk passed
            // through.
            KJ_IF_SOME(o, observer) {
              o->onChunkEnqueued(len);
              o->onChunkDequeued(len);
            }
            return js.resolvedPromise();
          }
        }

        auto prp = js.newPromiseAndResolver<void>();
        adjustWriteBufferSize(js, len);
        KJ_IF_SOME(o, observer) {
          o->onChunkEnqueued(len);
        }
        queue.push_back(WriteEvent{
          .outputLock = IoContext::current().waitForOutputLocksIfNecessaryIoOwn(),
          .event =
              Write{
                .promise = kj::mv(prp.resolver),
                .totalBytes = len,
                .ownBytes = kj::Array<const kj::byte>(kj::mv(data)),
              },
        });

        ensureWriting(js);
        return kj::mv(prp.promise);
      } else {
        return js.resolvedPromise();
      }
    }
  }

  KJ_UNREACHABLE;
}

void WritableStreamInternalController::adjustWriteBufferSize(jsg::Lock& js, int64_t amount) {
  KJ_DASSERT(amount >= 0 || std::abs(amount) <= currentWriteBufferSize);
  currentWriteBufferSize += amount;
  KJ_IF_SOME(highWaterMark, maybeHighWaterMark) {
    int64_t desiredSize = highWaterMark - currentWriteBufferSize;
    updateBackpressure(js, desiredSize <= 0);
  }
}

void WritableStreamInternalController::updateBackpressure(jsg::Lock& js, bool backpressure) {
  KJ_IF_SOME(writerLock, writeState.tryGetUnsafe<WriterLocked>()) {
    if (backpressure) {
      // Per the spec, when backpressure is updated and is true, we replace the existing
      // ready promise on the writer with a new pending promise, regardless of whether
      // the existing one is resolved or not.
      auto prp = js.newPromiseAndResolver<void>();
      prp.promise.markAsHandled(js);
      writerLock.setReadyFulfiller(js, prp);
      return;
    }

    // Move the fulfiller onto the stack first: resolving may re-enter JS and release the writer.
    auto fulfiller = kj::mv(writerLock.getReadyFulfiller());
    maybeResolvePromise(js, fulfiller);
  }
}

void WritableStreamInternalController::setHighWaterMark(uint64_t highWaterMark) {
  maybeHighWaterMark = highWaterMark;
}

jsg::Promise<void> WritableStreamInternalController::closeImpl(jsg::Lock& js, bool markAsHandled) {
  if (isClosedOrClosing()) {
    return js.resolvedPromise();
  }
  if (isPiping()) {
    auto reason = js.typeError("This WritableStream is currently being piped to."_kj);
    return rejectedMaybeHandledPromise<void>(js, reason, markAsHandled);
  }

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      // Handled by isClosedOrClosing().
      KJ_UNREACHABLE;
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      auto reason = errored.getHandle(js);
      return rejectedMaybeHandledPromise<void>(js, reason, markAsHandled);
    }
    KJ_CASE_ONEOF(writable, IoOwn<Writable>) {
      auto prp = js.newPromiseAndResolver<void>();
      if (markAsHandled) {
        prp.promise.markAsHandled(js);
      }
      queue.push_back(
          WriteEvent{.outputLock = IoContext::current().waitForOutputLocksIfNecessaryIoOwn(),
            .event = Close{.promise = kj::mv(prp.resolver)}});
      ensureWriting(js);
      return kj::mv(prp.promise);
    }
  }

  KJ_UNREACHABLE;
}

jsg::Promise<void> WritableStreamInternalController::close(jsg::Lock& js, bool markAsHandled) {
  KJ_IF_SOME(closureWaitable, maybeClosureWaitable) {
    // If we're already waiting on the closure waitable, then we do not want to try scheduling
    // it again, let's just wait for the existing one to be resolved.
    if (waitingOnClosureWritableAlready) {
      return closureWaitable.whenResolved(js);
    }
    waitingOnClosureWritableAlready = true;
    auto promise = closureWaitable.then(js, [ref = addRef(), markAsHandled](jsg::Lock& js) mutable {
      auto& controller = static_cast<WritableStreamInternalController&>(ref->getController());
      return controller.closeImpl(js, markAsHandled);
    }, [](jsg::Lock& js, jsg::Value) {
      // Ignore rejection as it will be reported in the Socket's `closed`/`opened` promises
      // instead.
      return js.resolvedPromise();
    });
    maybeClosureWaitable = promise.whenResolved(js);
    return kj::mv(promise);
  } else {
    return closeImpl(js, markAsHandled);
  }
}

jsg::Promise<void> WritableStreamInternalController::flush(jsg::Lock& js, bool markAsHandled) {
  if (isClosedOrClosing()) {
    auto reason = js.typeError("This WritableStream has been closed."_kj);
    return rejectedMaybeHandledPromise<void>(js, reason, markAsHandled);
  }
  if (isPiping()) {
    auto reason = js.typeError("This WritableStream is currently being piped to."_kj);
    return rejectedMaybeHandledPromise<void>(js, reason, markAsHandled);
  }

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      // Handled by isClosedOrClosing().
      KJ_UNREACHABLE;
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      auto reason = errored.getHandle(js);
      return rejectedMaybeHandledPromise<void>(js, reason, markAsHandled);
    }
    KJ_CASE_ONEOF(writable, IoOwn<Writable>) {
      auto prp = js.newPromiseAndResolver<void>();
      if (markAsHandled) {
        prp.promise.markAsHandled(js);
      }
      queue.push_back(
          WriteEvent{.outputLock = IoContext::current().waitForOutputLocksIfNecessaryIoOwn(),
            .event = Flush{.promise = kj::mv(prp.resolver)}});
      ensureWriting(js);
      return kj::mv(prp.promise);
    }
  }

  KJ_UNREACHABLE;
}

jsg::Promise<void> WritableStreamInternalController::abort(
    jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason) {
  // While it may be confusing to users to throw `undefined` rather than a more helpful Error here,
  // doing so is required by the relevant spec:
  // https://streams.spec.whatwg.org/#writable-stream-abort
  return doAbort(js, maybeReason.orDefault(js.undefined()));
}

jsg::Promise<void> WritableStreamInternalController::doAbort(
    jsg::Lock& js, jsg::JsValue reason, AbortOptions options) {
  // If maybePendingAbort is set, then the returned abort promise will be rejected
  // with the specified error once the abort is completed, otherwise the promise will
  // be resolved with undefined.

  // If there is already an abort pending, return that pending promise
  // instead of trying to schedule another.
  KJ_IF_SOME(pendingAbort, maybePendingAbort) {
    pendingAbort.reject = options.reject;
    auto promise = pendingAbort.whenResolved(js);
    if (options.handled) {
      promise.markAsHandled(js);
    }
    return kj::mv(promise);
  }

  if (!state.is<IoOwn<Writable>>()) {
    return options.reject ? rejectedMaybeHandledPromise<void>(js, reason, options.handled)
                          : js.resolvedPromise();
  }

  // Converting `reason` reads properties on the value and may reenter the controller,
  // transitioning `state`, setting `maybePendingAbort`, or enqueueing writes.
  auto exception = js.exceptionToKj(reason);

  KJ_IF_SOME(pendingAbort, maybePendingAbort) {
    pendingAbort.reject = options.reject;
    auto promise = pendingAbort.whenResolved(js);
    if (options.handled) {
      promise.markAsHandled(js);
    }
    return kj::mv(promise);
  }

  KJ_IF_SOME(writable, state.tryGetUnsafe<IoOwn<Writable>>()) {
    if (FeatureFlags::get(js).getInternalWritableStreamAbortClearsQueue()) {
      // If this flag is set, we will clear the queue proactively and immediately
      // error the stream rather than handling the abort lazily. In this case, the
      // stream will be put into an errored state immediately after draining the
      // queue. All pending writes and other operations in the queue will be rejected
      // immediately and an immediately resolved or rejected promise will be returned.
      writable->abort(kj::mv(exception));
      drain(js, reason);
      return options.reject ? rejectedMaybeHandledPromise<void>(js, reason, options.handled)
                            : js.resolvedPromise();
    }

    if (queue.empty()) {
      writable->abort(kj::mv(exception));
      doError(js, reason);
      return options.reject ? rejectedMaybeHandledPromise<void>(js, reason, options.handled)
                            : js.resolvedPromise();
    }

    auto& pending = maybePendingAbort.emplace(js, reason, options.reject);
    auto promise = pending.whenResolved(js);
    if (options.handled) {
      promise.markAsHandled(js);
    }
    return kj::mv(promise);
  }

  return options.reject ? rejectedMaybeHandledPromise<void>(js, reason, options.handled)
                        : js.resolvedPromise();
}

kj::Maybe<jsg::Promise<void>> WritableStreamInternalController::tryPipeFrom(
    jsg::Lock& js, jsg::Ref<ReadableStream> source, PipeToOptions options) {

  // The ReadableStream source here can be either a JavaScript-backed ReadableStream
  // or ReadableStreamSource-backed.
  //
  // If the source is ReadableStreamSource-backed, then we can use kj's low level mechanisms
  // for piping the data. If the source is JavaScript-backed, then we need to rely on the
  // JavaScript-based Promise API for piping the data.

  auto preventAbort = options.preventAbort.orDefault(false);
  auto preventClose = options.preventClose.orDefault(false);
  auto preventCancel = options.preventCancel.orDefault(false);
  auto pipeThrough = options.pipeThrough;

  if (isPiping()) {
    auto reason = js.typeError("This WritableStream is currently being piped to."_kj);
    return rejectedMaybeHandledPromise<void>(js, reason, pipeThrough);
  }

  // If a signal is provided, we need to check that it is not already triggered. If it
  // is, we return a rejected promise using the signal's reason.
  KJ_IF_SOME(signal, options.signal) {
    if (signal.getAborted(js)) {
      return rejectedMaybeHandledPromise<void>(js, signal.getReason(js), pipeThrough);
    }
  }

  // With either type of source, our first step is to acquire the source pipe lock. This
  // will help abstract most of the details of which type of source we're working with.
  auto sourceLock = KJ_ASSERT_NONNULL(source->getController().tryPipeLock());

  // Let's also acquire the destination pipe lock.
  writeState.transitionTo<PipeLocked>(source.getWeakRef(js));

  // In the early-exit paths below we must release the source's pipe lock. The lock is
  // released through the source's controller, never through sourceLock itself, and our
  // kj::Ptr must be dropped first: releasing the lock destroys the PipeController that
  // sourceLock points to.
  const auto releaseSourceLock = [&](jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeError) {
    sourceLock = nullptr;
    source->getController().releasePipeLock(js, maybeError);
  };

  // If the source has errored, the spec requires us to reject the pipe promise and, if preventAbort
  // is false, error the destination (Propagate error forward). The errored source will be unlocked
  // immediately. The destination will be unlocked once the abort completes.
  KJ_IF_SOME(errored, sourceLock->tryGetErrored(js)) {
    releaseSourceLock(js, kj::none);
    if (!preventAbort) {
      if (state.tryGetUnsafe<IoOwn<Writable>>() != kj::none) {
        return doAbort(js, errored, {.reject = true, .handled = pipeThrough});
      }
    }

    // If preventAbort was true, we're going to unlock the destination now.
    writeState.transitionTo<Unlocked>();
    return rejectedMaybeHandledPromise<void>(js, errored, pipeThrough);
  }

  // If the destination has errored, the spec requires us to reject the pipe promise and, if
  // preventCancel is false, error the source (Propagate error backward). The errored destination
  // will be unlocked immediately.
  KJ_IF_SOME(errored, state.tryGetUnsafe<StreamStates::Errored>()) {
    auto reason = errored.getHandle(js);
    writeState.transitionTo<Unlocked>();
    if (!preventCancel) {
      releaseSourceLock(js, reason);
    } else {
      releaseSourceLock(js, kj::none);
    }
    return rejectedMaybeHandledPromise<void>(js, reason, pipeThrough);
  }

  // If the source has closed, the spec requires us to close the destination if preventClose
  // is false (Propagate closing forward). The source is unlocked immediately. The destination
  // will be unlocked as soon as the close completes.
  if (sourceLock->isClosed()) {
    releaseSourceLock(js, kj::none);
    if (!preventClose) {
      // The spec would have us check to see if `destination` is errored and, if so, return its
      // stored error. But if `destination` were errored, we would already have caught that case
      // above. The spec is probably concerned about cases where the readable and writable sides
      // transition to such states in a racey way. But our pump implementation will take care of
      // this naively.
      KJ_ASSERT(!state.is<StreamStates::Errored>());
      if (!isClosedOrClosing()) {
        return close(js);
      }
    }
    writeState.transitionTo<Unlocked>();
    return js.resolvedPromise();
  }

  // If the destination has closed, the spec requires us to close the source if
  // preventCancel is false (Propagate closing backward).
  if (isClosedOrClosing()) {
    auto destClosed = js.typeError("This destination writable stream is closed."_kj);
    writeState.transitionTo<Unlocked>();

    if (!preventCancel) {
      releaseSourceLock(js, destClosed);
    } else {
      releaseSourceLock(js, kj::none);
    }

    return rejectedMaybeHandledPromise<void>(js, destClosed, pipeThrough);
  }

  // The pipe will continue until either the source closes or errors, or until the destination
  // closes or errors. In either case, both will end up being closed or errored, which will
  // release the locks on both.
  //
  // For either type of source, our next step is to wait for the write loop to process the
  // pending Pipe event we queue below.
  auto prp = js.newPromiseAndResolver<void>();
  if (pipeThrough) {
    prp.promise.markAsHandled(js);
  }
  queue.push_back(WriteEvent{
    .outputLock = IoContext::current().waitForOutputLocksIfNecessaryIoOwn(),
    .event = jsg::TracedOwn(kj::heap<Pipe>(*this, kj::mv(source), kj::mv(sourceLock),
        kj::mv(prp.resolver), preventAbort, preventClose, preventCancel, kj::mv(options.signal))),
  });
  ensureWriting(js);
  return kj::mv(prp.promise);
}

kj::Maybe<kj::Own<WritableStreamSink>> WritableStreamInternalController::removeSink(jsg::Lock& js) {
  JSG_REQUIRE(
      !isLockedToWriter(), TypeError, "This WritableStream is currently locked to a writer.");
  JSG_REQUIRE(!isClosedOrClosing(), TypeError, "This WritableStream is closed.");

  writeState.transitionTo<Locked>();

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      // Handled by the isClosedOrClosing() check above;
      KJ_UNREACHABLE;
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      kj::throwException(js.exceptionToKj(errored.addRef(js)));
    }
    KJ_CASE_ONEOF(writable, IoOwn<Writable>) {
      auto result = kj::mv(writable->sink);
      state.transitionTo<StreamStates::Closed>();
      return kj::Maybe<kj::Own<WritableStreamSink>>(kj::mv(result));
    }
  }

  KJ_UNREACHABLE;
}

void WritableStreamInternalController::detach(jsg::Lock& js) {
  JSG_REQUIRE(
      !isLockedToWriter(), TypeError, "This WritableStream is currently locked to a writer.");
  JSG_REQUIRE(!isClosedOrClosing(), TypeError, "This WritableStream is closed.");

  writeState.transitionTo<Locked>();

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      // Handled by the isClosedOrClosing() check above;
      KJ_UNREACHABLE;
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      kj::throwException(js.exceptionToKj(errored.addRef(js)));
    }
    KJ_CASE_ONEOF(writable, IoOwn<Writable>) {
      state.transitionTo<StreamStates::Closed>();
      return;
    }
  }

  KJ_UNREACHABLE;
}

kj::Maybe<int> WritableStreamInternalController::getDesiredSize() {
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      return 0;
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      return kj::none;
    }
    KJ_CASE_ONEOF(writable, IoOwn<Writable>) {
      KJ_IF_SOME(highWaterMark, maybeHighWaterMark) {
        return highWaterMark - currentWriteBufferSize;
      }
      return 1;
    }
  }

  KJ_UNREACHABLE;
}

bool WritableStreamInternalController::lockWriter(jsg::Lock& js, kj::Ptr<Writer> writer) {
  if (isLockedToWriter()) {
    return false;
  }

  auto closedPrp = js.newPromiseAndResolver<void>();
  closedPrp.promise.markAsHandled(js);

  auto readyPrp = js.newPromiseAndResolver<void>();
  readyPrp.promise.markAsHandled(js);

  auto lock = WriterLocked(writer, kj::mv(closedPrp.resolver), kj::mv(readyPrp.resolver));

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      maybeResolvePromise(js, lock.getClosedFulfiller());
      maybeResolvePromise(js, lock.getReadyFulfiller());
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      auto reason = errored.getHandle(js);
      maybeRejectPromise<void>(js, lock.getClosedFulfiller(), reason);
      maybeRejectPromise<void>(js, lock.getReadyFulfiller(), reason);
    }
    KJ_CASE_ONEOF(writable, IoOwn<Writable>) {
      maybeResolvePromise(js, lock.getReadyFulfiller());
    }
  }

  writeState.transitionTo<WriterLocked>(kj::mv(lock));
  writer->attach(js, addRef(), kj::mv(closedPrp.promise), kj::mv(readyPrp.promise));
  return true;
}

void WritableStreamInternalController::releaseWriter(
    kj::Ptr<Writer> writer, kj::Maybe<jsg::Lock&> maybeJs) {
  KJ_IF_SOME(stored, writeState.tryGetUnsafe<WriterLocked>()) {
    if (maybeJs == kj::none) {
      // Destruction clears traced handles in place and leaves the stream locked.
      stored.clear();
      return;
    }
    auto locked = kj::mv(stored);
    KJ_IF_SOME(js, maybeJs) {
      writeState.transitionTo<Unlocked>();
      maybeRejectPromise<void>(js, locked.getClosedFulfiller(),
          js.typeError("This WritableStream writer has been released."_kj));
    }
    locked.clear();
  }
}

bool WritableStreamInternalController::isClosedOrClosing() {

  bool isCloseOrFlush = !queue.empty() && queue.back().isCloseOrFlush();
  return state.is<StreamStates::Closed>() || isCloseOrFlush;
}

bool WritableStreamInternalController::isPiping() {
  return state.is<IoOwn<Writable>>() && !queue.empty() && queue.back().isPipe();
}

bool WritableStreamInternalController::isErrored() {
  return state.is<StreamStates::Errored>();
}

void WritableStreamInternalController::abortActiveWritable(
    jsg::Lock& js, const jsg::JsValue& reason) {
  if (!state.isActive()) return;
  // Converting `reason` reads properties on the value and may reenter the controller,
  // transitioning `state` before the sink can be aborted.
  auto ex = js.exceptionToKj(reason);
  state.whenActive([&](IoOwn<Writable>& writable) { writable->abort(kj::mv(ex)); });
}

void WritableStreamInternalController::abortAndDrain(jsg::Lock& js, jsg::JsValue reason) {
  // Leave the pending abort installed during conversion so reentrant aborts join its promise.
  abortActiveWritable(js, reason);

  // Conversion may also have started a new abort. Take it before drain clears the state.
  KJ_IF_SOME(pending, kj::mv(maybePendingAbort)) {
    drain(js, pending.reason.getHandle(js));
    pending.complete(js);
  } else {
    drain(js, reason);
  }
}

WritableStreamInternalController::WriterPromises WritableStreamInternalController::
    transitionToTerminal(jsg::Lock& js, kj::Maybe<jsg::JsValue> error) {
  if (state.isTerminal()) return {};

  KJ_IF_SOME(reason, error) {
    state.transitionTo<StreamStates::Errored>(reason.addRef(js));
  } else {
    state.transitionTo<StreamStates::Closed>();
  }
  maybePendingAbort = kj::none;
  WriterPromises promises;
  KJ_IF_SOME(locked, writeState.tryGetUnsafe<WriterLocked>()) {
    promises.closed = kj::mv(locked.getClosedFulfiller());
    promises.ready = kj::mv(locked.getReadyFulfiller());
    writeState.transitionTo<Locked>();
  } else {
    (void)writeState.transitionFromTo<PipeLocked, Unlocked>();
  }
  return promises;
}

void WritableStreamInternalController::WriterPromises::settle(
    jsg::Lock& js, kj::Maybe<jsg::JsValue> error) {
  KJ_IF_SOME(reason, error) {
    maybeRejectPromise<void>(js, closed, reason);
  } else {
    maybeResolvePromise(js, closed);
  }
  maybeResolvePromise(js, ready);
}

void WritableStreamInternalController::doError(jsg::Lock& js, jsg::JsValue reason) {
  transitionToTerminal(js, reason).settle(js, reason);
}

void WritableStreamInternalController::ensureWriting(jsg::Lock& js) {
  if (writeLoopRunning || queue.empty()) return;
  writeLoopRunning = true;
  auto& ioContext = IoContext::current();
  ioContext.addTask(ioContext.awaitJs(js, writeLoop(js, ioContext)).attach(addRef()));
}

jsg::Promise<void> WritableStreamInternalController::writeLoop(
    jsg::Lock& js, IoContext& ioContext, size_t syncDepth) {
  if (queue.empty()) {
    writeLoopRunning = false;
    return js.resolvedPromise();
  } else KJ_IF_SOME(promise, queue.front().outputLock) {
    // Note: The functor deliberately does not propagate `syncDepth`: awaiting the output lock is
    // a true asynchronous boundary, so the synchronous recursion budget resets.
    return ioContext.awaitIo(
        js, kj::mv(*promise), [ref = addRef()](jsg::Lock& js) mutable -> jsg::Promise<void> {
      auto& controller = static_cast<WritableStreamInternalController&>(ref->getController());
      return controller.writeLoopAfterFrontOutputLock(js);
    });
  } else {
    return writeLoopAfterFrontOutputLock(js, syncDepth);
  }
}

void WritableStreamInternalController::finishTransition(
    jsg::Lock& js, kj::Maybe<jsg::JsValue> error, kj::Maybe<jsg::Promise<void>::Resolver> close) {
  // Settling any promise can re-enter JS. Publish the terminal state first, then settle the
  // close request, pending abort, and writer promises in the order their reactions should run.
  auto pendingAbort = kj::mv(maybePendingAbort);
  auto writer = transitionToTerminal(js, error);
  KJ_IF_SOME(reason, error) {
    maybeRejectPromise<void>(js, close, reason);
    KJ_IF_SOME(abort, pendingAbort) {
      abort.fail(js, reason);
    }
  } else {
    maybeResolvePromise(js, close);
    KJ_IF_SOME(abort, pendingAbort) {
      abort.complete(js);
    }
  }
  writer.settle(js, error);
}

jsg::Promise<void> WritableStreamInternalController::writeLoopAfterFrontOutputLock(
    jsg::Lock& js, size_t syncDepth) {
  auto& ioContext = IoContext::current();

  // Bound recursion through synchronous writes, zero-length writes, and flushes.
  static constexpr size_t kMaxSyncWriteDepth = 64;

  // This helper function is just used to enhance the assert logging when checking
  // that the request in flight is the one we expect.
  static constexpr auto inspectQueue = [](auto& queue) {
    if (queue.size() > 1) {
      kj::Vector<kj::String> events;
      for (auto& event: queue) {
        KJ_SWITCH_ONEOF(event.event) {
          KJ_CASE_ONEOF(write, Write) {
            events.add(kj::str("Write"));
          }
          KJ_CASE_ONEOF(flush, Flush) {
            events.add(kj::str("Flush"));
          }
          KJ_CASE_ONEOF(close, Close) {
            events.add(kj::str("Close"));
          }
          KJ_CASE_ONEOF(pipe, jsg::TracedOwn<Pipe>) {
            events.add(kj::str("Pipe"));
          }
        }
      }
      return kj::str("Too many events in internal writablestream queue: ",
          kj::delimited(kj::mv(events), ", "));
    }
    return kj::String();
  };

  const auto makeChecker = [](auto& controller) {
    // Make a helper function that asserts that the queue did not change state during a write/close
    // operation. We normally only pop/drain the queue after write/close completion. We drain the
    // queue concurrently during finalization, but finalization would also have canceled our
    // write/close promise. The helper function also helpfully returns a reference to the current
    // request in flight.
    //
    // We capture the current generation and verify it hasn't changed, rather than using pointer
    // comparison, because RingBuffer may relocate elements when it grows.

    return [expectedGeneration = controller.queue.currentGeneration()]<typename Request>(
               auto& controller) -> Request& {
      auto& queue = controller.queue;
      KJ_ASSERT(!queue.empty());
      KJ_ASSERT(queue.currentGeneration() == expectedGeneration);
      if constexpr (kj::isSameType<Request, Close>()) {
        // Pipe and Close requests are always the last one in the queue.
        KJ_ASSERT(queue.size() == 1, queue.size(), inspectQueue(queue));
      } else if constexpr (kj::isSameType<Request, jsg::TracedOwn<Pipe>>()) {
        // Pipe and Close requests are always the last one in the queue.
        KJ_ASSERT(queue.size() == 1, queue.size(), inspectQueue(queue));
      }

      return queue.front().event.template get<Request>();
    };
  };

  const auto maybeAbort = [](jsg::Lock& js, auto& controller) -> bool {
    KJ_IF_SOME(pending, controller.maybePendingAbort) {
      auto reason = pending.reason.getHandle(js);
      controller.abortAndDrain(js, reason);
      return true;
    }
    return false;
  };

  // These events have no sink operation to fall back on when we reach the recursion limit.
  const auto finishWithoutIo = [&](auto& promise) -> jsg::Promise<void> {
    auto fulfiller = kj::mv(promise);
    queue.pop_front();
    maybeResolvePromise(js, fulfiller);

    if (maybeAbort(js, *this)) return js.resolvedPromise();
    if (queue.empty()) {
      writeLoopRunning = false;
      return js.resolvedPromise();
    }
    if (syncDepth < kMaxSyncWriteDepth) {
      return writeLoop(js, ioContext, syncDepth + 1);
    }
    return js.resolvedPromise().then(
        js, ioContext.addFunctor([self = addRef()](jsg::Lock& js, IoContext& ioContext) mutable {
      auto& controller = static_cast<WritableStreamInternalController&>(self->getController());
      return controller.writeLoop(js, ioContext);
    }));
  };

  // Do we have anything left to do?
  if (queue.empty()) {
    writeLoopRunning = false;
    return js.resolvedPromise();
  }

  KJ_SWITCH_ONEOF(queue.front().event) {
    KJ_CASE_ONEOF(request, Write) {
      // A write is processed only once, so its bytes are still here.
      auto& bytes = KJ_ASSERT_NONNULL(request.ownBytes);
      auto amountToWrite = bytes.size();
      if (amountToWrite == 0) {
        // Zero-length writes are no-ops with a pending event. If we allowed them, we'd have a hard
        // time distinguishing between disconnections and zero-length reads on the other end of the
        // TransformStream.
        return finishWithoutIo(request.promise);
      }

      // Fast path: try to complete the write synchronously, avoiding a trip through the KJ
      // event loop when the sink can accept data immediately.
      if (syncDepth < kMaxSyncWriteDepth) {
        bool syncSuccess = false;
        KJ_TRY {
          syncSuccess = KJ_ASSERT_NONNULL(state.whenActive(
              [&](IoOwn<Writable>& writable) { return writable->sink->tryWriteSync(bytes); }));
        }
        KJ_CATCH(exception) {
          // Both the buffer adjustment and rejection can synchronously re-enter JS.
          auto fulfiller = kj::mv(request.promise);
          queue.pop_front();
          KJ_IF_SOME(o, observer) {
            o->onChunkDequeued(amountToWrite);
          }
          auto jsErr = js.exceptionToJs(kj::mv(exception));
          auto handle = jsg::JsValue(jsErr.getHandle(js));
          adjustWriteBufferSize(js, -amountToWrite);
          maybeRejectPromise<void>(js, fulfiller, handle);
          if (!maybeAbort(js, *this)) abortAndDrain(js, handle);
          return js.resolvedPromise();
        }

        if (syncSuccess) {
          auto fulfiller = kj::mv(request.promise);
          queue.pop_front();
          KJ_IF_SOME(o, observer) {
            o->onChunkDequeued(amountToWrite);
          }
          maybeResolvePromise(js, fulfiller);
          adjustWriteBufferSize(js, -amountToWrite);

          if (maybeAbort(js, *this)) return js.resolvedPromise();

          return writeLoop(js, ioContext, syncDepth + 1);
        }
      }

      auto check = makeChecker(*this);
      // Moving ownBytes into the attachment leaves it none, so `bytes` must not be used after this.
      auto promise =
          KJ_ASSERT_NONNULL(state.whenActive([&request, &bytes](IoOwn<Writable>& writable) {
        return writable->canceler.wrap(
            writable->sink->write(bytes).attach(kj::mv(request.ownBytes)));
      }));

      // TODO(soon): We use awaitIoLegacy() here because if the stream terminates in JavaScript in
      // this same isolate, then the promise may actually be waiting on JavaScript to do something,
      // and so should not be considered waiting on external I/O. We will need to use
      // registerPendingEvent() manually when reading from an external stream. Ideally, we would
      // refactor the implementation so that when waiting on a JavaScript stream, we strictly use
      // jsg::Promises and not kj::Promises, so that it doesn't look like I/O at all, and there's
      // no need to drop the isolate lock and take it again every time some data is read/written.
      // That's a larger refactor, though.
      IoContext::AwaitIoOperation traceOperation(ioContext, "stream_write"_kj);
      return ioContext.awaitIoLegacy(js, kj::mv(promise))
          .then(js,
              ioContext.addFunctor(
                  [self = addRef(), check, maybeAbort, amountToWrite](
                      jsg::Lock& js, IoContext& ioContext) mutable -> jsg::Promise<void> {
        auto& controller = static_cast<WritableStreamInternalController&>(self->getController());
        // Under some conditions, the clean up has already happened.
        if (controller.queue.empty()) {
          controller.writeLoopRunning = false;
          return js.resolvedPromise();
        }
        auto& request = check.template operator()<Write>(controller);
        auto fulfiller = kj::mv(request.promise);
        controller.queue.pop_front();
        KJ_IF_SOME(o, controller.observer) {
          o->onChunkDequeued(amountToWrite);
        }
        maybeResolvePromise(js, fulfiller);
        controller.adjustWriteBufferSize(js, -amountToWrite);
        if (maybeAbort(js, controller)) return js.resolvedPromise();
        return controller.writeLoop(js, ioContext);
      }),
              ioContext.addFunctor(
                  [self = addRef(), check, maybeAbort, amountToWrite](
                      jsg::Lock& js, jsg::Value reason) mutable -> jsg::Promise<void> {
        // Under some conditions, the clean up has already happened.
        auto& controller = static_cast<WritableStreamInternalController&>(self->getController());
        if (controller.queue.empty()) {
          controller.writeLoopRunning = false;
          return js.resolvedPromise();
        }
        auto handle = jsg::JsValue(reason.getHandle(js));
        auto& request = check.template operator()<Write>(controller);
        auto fulfiller = kj::mv(request.promise);
        controller.queue.pop_front();
        KJ_IF_SOME(o, controller.observer) {
          o->onChunkDequeued(amountToWrite);
        }
        controller.adjustWriteBufferSize(js, -amountToWrite);
        maybeRejectPromise<void>(js, fulfiller, handle);
        if (!maybeAbort(js, controller)) controller.abortAndDrain(js, handle);
        return js.resolvedPromise();
      }));
    }
    KJ_CASE_ONEOF(request, jsg::TracedOwn<Pipe>) {
      auto pipeState = request->getState();
      if (pipeState->checkSignal(js)) {
        // If the signal is triggered, checkSignal will handle erroring the source and destination.
        return js.resolvedPromise();
      }

      // Re-fetch after checkSignal() so `request` is not borrowed across it.
      auto& pipeRequest = queue.front().event.get<jsg::TracedOwn<Pipe>>();

      // The readable side should still be readable here but let's double check, just
      // to be safe, both for closed state and errored states. We just constructed the Pipe
      // and haven't yet entered pipeLoop, so source is guaranteed non-null.
      auto& sourceRef = KJ_ASSERT_NONNULL(pipeRequest->source);
      auto preventClose = pipeRequest->flags.preventClose;
      auto preventAbort = pipeRequest->flags.preventAbort;

      if (sourceRef->isClosed()) {
        // Pop the Pipe and unlock writeState before settling the pipe promise or calling
        // close(): settlement may synchronously re-enter JS.
        auto promise = pipeRequest->takePromise();
        pipeState->releaseSource(js);
        queue.pop_front();
        writeState.transitionTo<Unlocked>();
        writeLoopRunning = false;
        maybeResolvePromise(js, promise);
        // If the source is closed, the spec requires us to close the destination
        // unless the preventClose option is true.
        // The close is its own request with its own write loop; its outcome is not this
        // loop's. Returning its promise would make a forced abort that rejects it while in
        // flight fail this loop's awaitJs task, which is logged as an uncaught exception.
        if (!preventClose && !isClosedOrClosing()) {
          close(js, true);
        }
        return js.resolvedPromise();
      }

      KJ_IF_SOME(errored, sourceRef->tryGetErrored(js)) {
        auto promise = pipeRequest->takePromise();
        pipeState->releaseSource(js);
        queue.pop_front();
        writeLoopRunning = false;
        // If the source is errored, the spec requires us to error the destination unless the
        // preventAbort option is true.
        if (!preventAbort) {
          abortActiveWritable(js, errored);
          drain(js, errored);
        } else {
          writeState.transitionTo<Unlocked>();
        }
        maybeRejectPromise<void>(js, promise, errored);
        return js.resolvedPromise();
      }

      // Up to this point, we really don't know what kind of ReadableStream source we're dealing
      // with. If the source is backed by a ReadableStreamSource, then the call to tryPumpTo below
      // will return a kj::Promise that will be resolved once the kj mechanisms for piping have
      // completed. From there, the only thing left to do is resolve the JavaScript pipe promise,
      // unlock things, and continue on. If the call to tryPumpTo returns nullptr, however, the
      // ReadableStream is JavaScript-backed and we need to setup a JavaScript-promise read/write
      // loop to pass the data into the destination.

      // Capturing `this` in the handlePromise lambda is safe. Handle promise is only invoked
      // synchronously and `this` is not propagated into the promise continuations.
      auto handlePromise = [this, &ioContext, pipeState = pipeState.addRef(),
                               check = makeChecker(*this), preventAbort,
                               preventClose](jsg::Lock& js, auto promise) mutable {
        return promise.then(js,
            ioContext.addFunctor([self = addRef(), pipeState = pipeState.addRef(), check,
                                     preventAbort, preventClose](jsg::Lock& js) mutable {
          auto& controller = static_cast<WritableStreamInternalController&>(self->getController());
          // If the Pipe has already been torn down, there is nothing left to do. This
          // happens when checkSignal() handled an abort (settling the pipe promise,
          // releasing the locks, and popping the queue entry) or when doAbort/drain ran
          // externally before this continuation. Note that an empty-queue check is NOT
          // a sufficient guard: unrelated events may have been queued since the
          // teardown, so we track the Pipe itself via its weak ref.
          if (pipeState->isAborted()) return js.resolvedPromise();

          auto& request = check.template operator()<jsg::TracedOwn<Pipe>>(controller);
          auto fulfiller = request->takePromise();
          kj::Maybe<jsg::JsValue> maybeError;

          // KJ_IF_SOME on request.source(): if pipeLoop already released the
          // source (via Pipe::State::releaseSource()), source is now
          // kj::none and we MUST NOT attempt a deref. Use the stashed
          // capturedSourceError in that case.
          KJ_IF_SOME(sourceRef, request->source) {
            KJ_IF_SOME(errored, sourceRef->tryGetErrored(js)) {
              if (preventAbort) preventClose = true;
              // Even through we're not going to close the destination, we still want the
              // pipe promise itself to be rejected in this case.
              maybeError = errored;
            } else KJ_IF_SOME(errored, controller.state.tryGetUnsafe<StreamStates::Errored>()) {
              maybeError = errored.getHandle(js);
            }
          } else {
            // pipeLoop already released the source; consult the stashed
            // error value (if any) rather than dereferencing source.
            KJ_IF_SOME(err, request->capturedSourceError) {
              if (preventAbort) preventClose = true;
              maybeError = err.getHandle(js);
            } else KJ_IF_SOME(errored, controller.state.tryGetUnsafe<StreamStates::Errored>()) {
              maybeError = errored.getHandle(js);
            }
          }
          auto detachedSource = request->takeSource();
          controller.queue.pop_front();
          // Unlock writeState. Must happen before close() and settlement so the writable
          // appears unlocked after the pipe completes.
          controller.writeState.transitionTo<Unlocked>();
          controller.writeLoopRunning = false;

          KJ_IF_SOME(detached, detachedSource) {
            // Always transition the readable side to the closed state, because we read until EOF,
            // then drop our kj::Ptr and release the readable's pipe lock.
            detached.closeAndRelease(js);
          }

          KJ_IF_SOME(error, maybeError) {
            maybeRejectPromise<void>(js, fulfiller, error);
          } else {
            maybeResolvePromise(js, fulfiller);
          }

          // The close is its own request with its own write loop; its outcome is not this
          // loop's. Returning its promise would make a forced abort that rejects it while in
          // flight fail this loop's awaitJs task, which is logged as an uncaught exception.
          if (!preventClose && !controller.isClosedOrClosing()) {
            controller.close(js, true);
          }
          return js.resolvedPromise();
        }),
            ioContext.addFunctor([self = addRef(), pipeState = pipeState.addRef(), check,
                                     preventAbort](jsg::Lock& js, jsg::Value reason) mutable {
          auto& controller = static_cast<WritableStreamInternalController&>(self->getController());
          // If the Pipe has already been torn down, there is nothing left to do — see
          // the success continuation above for why this is a weak-ref check rather
          // than an empty-queue check.
          if (pipeState->isAborted()) return js.resolvedPromise();

          auto handle = jsg::JsValue(reason.getHandle(js));

          auto& request = check.template operator()<jsg::TracedOwn<Pipe>>(controller);
          auto fulfiller = request->takePromise();
          auto detachedSource = request->takeSource();
          controller.queue.pop_front();
          controller.writeLoopRunning = false;

          KJ_IF_SOME(detached, detachedSource) {
            // TODO(conform): Remember all those checks we performed in ReadableStream::pipeTo()?
            // We're supposed to perform the same checks continually, e.g., errored writes should
            // cancel the readable side unless preventCancel is truthy... This would require
            // deeper integration with the implementation of pumpTo(). Oh well. One consequence
            // of this is that if there is an error on the writable side, we error the readable
            // side, rather than close (cancel) it, which is what the spec would have us do.
            // TODO(now): Warn on the console about this.
            detached.errorAndRelease(js, handle);
          }
          if (!preventAbort) {
            auto abortPromise = controller.abort(js, handle);
            maybeRejectPromise<void>(js, fulfiller, handle);
            return kj::mv(abortPromise);
          }
          // preventAbort path: unlock writeState explicitly.
          controller.writeState.transitionTo<Unlocked>();
          maybeRejectPromise<void>(js, fulfiller, handle);
          return js.resolvedPromise();
        }));
      };

      // The destination should still be Writable, because the only way to transition to an
      // errored state would have been if a write request in the queue ahead of us encountered an
      // error. But in that case, the queue would already have been drained and we wouldn't be here.
      auto transitionLock = state.acquireTransitionLock();
      auto& writable = state.requireActiveUnsafe();
      KJ_IF_SOME(promise,
          KJ_ASSERT_NONNULL(pipeRequest->source)
              ->tryPumpTo(writable->sink->getPtr(), !preventClose)) {
        IoContext::AwaitIoOperation traceOperation(ioContext, "stream_pipe"_kj);
        return handlePromise(js,
            ioContext.awaitIo(js,
                writable->canceler.wrap(JsAbortSignal::maybeCancelWrap(
                    js, pipeRequest->maybeSignal, kj::mv(promise)))));
      } else {
        // The ReadableStream is JavaScript-backed. We can still pipe the data but it's going to be
        // a bit slower because we will be relying on JavaScript promises when reading the data
        // from the ReadableStream, then waiting on kj::Promises to write the data. We will keep
        // reading until either the source or destination errors or until the source signals that
        // it is done.
        return handlePromise(js, pipeState->pipeLoop(js));
      }
    }
    KJ_CASE_ONEOF(request, Close) {
      return KJ_ASSERT_NONNULL(state.whenActive([&](IoOwn<Writable>& writable) {
        IoContext::AwaitIoOperation traceOperation(ioContext, "stream_close"_kj);
        return ioContext.awaitIo(js, writable->canceler.wrap(writable->sink->end()))
            .then(js,
                ioContext.addFunctor(
                    [self = addRef(), check = makeChecker(*this)](jsg::Lock& js) mutable {
          auto& controller = static_cast<WritableStreamInternalController&>(self->getController());
          // Under some conditions, the clean up has already happened.
          if (controller.queue.empty()) {
            controller.writeLoopRunning = false;
            return;
          }
          auto& request = check.template operator()<Close>(controller);
          auto fulfiller = kj::mv(request.promise);
          controller.queue.pop_front();
          controller.writeLoopRunning = false;
          controller.finishTransition(js, kj::none, kj::mv(fulfiller));
        }),
                ioContext.addFunctor([self = addRef(), check = makeChecker(*this)](
                                         jsg::Lock& js, jsg::Value reason) mutable {
          auto& controller = static_cast<WritableStreamInternalController&>(self->getController());
          // Under some conditions, the clean up has already happened.
          if (controller.queue.empty()) {
            controller.writeLoopRunning = false;
            return;
          }
          auto handle = jsg::JsValue(reason.getHandle(js));

          auto& request = check.template operator()<Close>(controller);
          auto fulfiller = kj::mv(request.promise);
          controller.queue.pop_front();
          controller.writeLoopRunning = false;
          controller.finishTransition(js, handle, kj::mv(fulfiller));
        }));
      }));
    }
    KJ_CASE_ONEOF(request, Flush) {
      // This is not a standards-defined state for a WritableStream and is only used internally
      // for Socket's startTls call.
      //
      // Flushing is essentially just a signal that the write loop has reached this point.
      // Note: For Flush, we don't need makeChecker since we process immediately without async I/O.
      return finishWithoutIo(request.promise);
    }
  }

  KJ_UNREACHABLE;
}

bool WritableStreamInternalController::Pipe::State::checkSignal(jsg::Lock& js) {
  // If the weakRef is not alive, we'll return true to indicate aborted.
  bool answer = true;
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // checkSignal() may destroy the Pipe (see the State declaration for why this is a
    // plain reference); it must be the last use of `pipe`.
    answer = pipe.checkSignal(js);  // NOLINT(jsg-js-reentry)
  }
  return answer;
}

bool WritableStreamInternalController::Pipe::checkSignal(jsg::Lock& js) {
  // Returns true if the caller should bail out and stop processing.
  // The caller should return a resolved promise and not continue the pipe loop.
  KJ_IF_SOME(signal, maybeSignal) {
    if (signal.getAborted(js)) {
      auto signalRef = signal.addRef(js);
      auto reason = signalRef.getReason(js);

      // abort process might call parent.drain which will delete this,
      // move/copy everything we need after into temps.
      auto ownerRef = parent.addRef();
      auto& parentRef = parent;
      auto preventCancel = flags.preventCancel;
      auto preventAbort = flags.preventAbort;
      auto promiseCopy = kj::mv(promise);

      // Before the drain, keep the readable alive so sourceRef stays valid
      auto readableRef = [&]() -> kj::Maybe<jsg::Ref<ReadableStream>> {
        kj::Maybe<jsg::Ref<ReadableStream>> maybeRef;
        parentRef.writeState.whenState<PipeLocked>(
            [&](PipeLocked& locked) { maybeRef = locked.ref.tryAddRef(js); });
        return kj::mv(maybeRef);
      }();

      auto weakSelf = addWeakToThis();

      if (!preventCancel) {
        // May run arbitrary user JS (the source's cancel algorithm), which can re-enter
        // the destination and tear this Pipe down (e.g. via drain()).
        releaseSource(js, reason);
      } else {
        releaseSource(js);
      }

      if (weakSelf == nullptr) {
        // Reentrant user JS from the source's cancel algorithm already tore this Pipe
        // down: the queue entry is gone and the writable side has been cleaned up.
        // Just settle the pipe promise — we moved it into a temp above, so the
        // teardown could not have settled it — and bail before touching `this` or
        // popping an entry that no longer exists.
        maybeRejectPromise<void>(js, promiseCopy, reason);
        return true;
      }

      if (!preventAbort && parentRef.state.isActive()) {
        // ownerRef above keeps parent alive across abortActiveWritable().
        parentRef.abortActiveWritable(js, reason);  // NOLINT(jsg-js-reentry)
        if (weakSelf == nullptr) {
          maybeRejectPromise<void>(js, promiseCopy, reason);
          return true;
        }
      }
      if (!preventAbort && parentRef.state.isActive()) {
        parentRef.drain(js, reason);
      } else {
        parentRef.writeState.transitionTo<Unlocked>();
        parentRef.queue.pop_front();
        parentRef.writeLoopRunning = false;
      }

      maybeRejectPromise<void>(js, promiseCopy, reason);
      return true;
    }
  }
  return false;
}

jsg::Promise<void> WritableStreamInternalController::Pipe::State::write(
    jsg::Lock& js, jsg::JsValue handle) {
  kj::Maybe<jsg::Promise<void>> promise;
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // Last use of pipe; Pipe::State holds owner.
    promise = pipe.write(js, handle);  // NOLINT(jsg-js-reentry)
  }
  KJ_IF_SOME(p, promise) {
    return kj::mv(p);
  }
  return js.rejectedPromise<void>(js.typeError("The pipe operation was aborted."_kj));
}

jsg::Promise<void> WritableStreamInternalController::Pipe::write(
    jsg::Lock& js, jsg::JsValue handle) {
  KJ_ASSERT(handle.isArrayBuffer() || handle.isSharedArrayBuffer() || handle.isArrayBufferView() ||
      handle.isString());

  // For resizable ArrayBuffers or shared backing stores, we must eagerly copy
  // the data. A resizable ArrayBuffer's logical byte length can be changed by user
  // JS after write() returns but before the sink consumes the data, making the
  // cached byteLength stale.
  // But also just beacuse of V8 Sandbox requirements, we really should be copying
  // the data from the ArrayBuffer anyway... We incur an allocation and copy cost
  // here but that's to be expected.
  //
  auto writeBytes = [&](kj::Array<const kj::byte> data) {
    // Fast path: complete the write synchronously when the sink can accept data immediately.
    bool syncSuccess = false;
    KJ_TRY {
      syncSuccess = KJ_ASSERT_NONNULL(parent.state.whenActive(
          [&](IoOwn<Writable>& writable) { return writable->sink->tryWriteSync(data); }));
    }
    KJ_CATCH(exception) {
      // A sync throw is equivalent to a rejected write() promise; surface it as one so the
      // caller's rejection continuation handles it identically to an async write failure.
      return js.rejectedPromise<void>(js.exceptionToJs(kj::mv(exception)));
    }
    if (syncSuccess) {
      return js.resolvedPromise();
    }
    auto& ioContext = IoContext::current();
    return KJ_ASSERT_NONNULL(parent.state.whenActive([&](IoOwn<Writable>& writable) {
      IoContext::AwaitIoOperation traceOperation(ioContext, "stream_pipe"_kj);
      return ioContext.awaitIo(js,
          writable->canceler.wrap(writable->sink->write(data).attach(kj::mv(data))),
          [](jsg::Lock&) {});
    }));
  };

  if (handle.isString()) {
    auto str = handle.toString(js);
    return writeBytes(str.asBytes().attach(kj::mv(str)));
  }

  return writeBytes(jsg::JsBufferSource(handle).copy());
}

bool WritableStreamInternalController::Pipe::State::isSourceReleased() {
  bool answer = true;
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    answer = pipe.isSourceReleased();
  }
  return answer;
}

void WritableStreamInternalController::Pipe::State::tryErrorParent(
    jsg::Lock& js, jsg::JsValue reason) {
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // Last use of pipe; Pipe::State holds owner.
    pipe.errorParent(js, reason);  // NOLINT(jsg-js-reentry)
  }
}

void WritableStreamInternalController::Pipe::errorParent(jsg::Lock& js, jsg::JsValue reason) {
  parent.doError(js, reason);
}

void WritableStreamInternalController::Pipe::State::tryFinishCloseParent(jsg::Lock& js) {
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // Last use of pipe; Pipe::State holds owner.
    pipe.finishCloseParent(js);  // NOLINT(jsg-js-reentry)
  }
}

void WritableStreamInternalController::Pipe::State::tryFinishErrorParent(
    jsg::Lock& js, jsg::JsValue reason) {
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // Last use of pipe; Pipe::State holds owner.
    pipe.finishErrorParent(js, reason);  // NOLINT(jsg-js-reentry)
  }
}

void WritableStreamInternalController::Pipe::finishCloseParent(jsg::Lock& js) {
  parent.finishTransition(js, kj::none);
}

void WritableStreamInternalController::Pipe::finishErrorParent(jsg::Lock& js, jsg::JsValue reason) {
  parent.finishTransition(js, reason);
}

void WritableStreamInternalController::Pipe::State::tryNoBytesError(jsg::Lock& js) {
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // Last use of pipe; Pipe::State holds owner.
    pipe.noBytesError(js);  // NOLINT(jsg-js-reentry)
  }
}

void WritableStreamInternalController::Pipe::noBytesError(jsg::Lock& js) {
  auto ownerRef = parent.addRef();
  auto& parentRef = parent;
  if (!parentRef.state.isActive()) return;
  auto error = js.typeError("This WritableStream only supports writing byte types."_kj);
  // ownerRef above keeps parent alive across abortActiveWritable().
  parentRef.abortActiveWritable(js, error);  // NOLINT(jsg-js-reentry)
}

jsg::Promise<void> WritableStreamInternalController::Pipe::State::pipeLoop(jsg::Lock& js) {
  kj::Maybe<jsg::Promise<void>> promise;
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // pipeLoop() may destroy the Pipe via reentrant user JS (see the State
    // declaration); it must be the last use of `pipe`.
    promise = pipe.pipeLoop(js);  // NOLINT(jsg-js-reentry)
  }
  KJ_IF_SOME(p, promise) {
    return kj::mv(p);
  }
  return js.resolvedPromise();
}

jsg::Promise<void> WritableStreamInternalController::Pipe::pipeLoop(jsg::Lock& js) {
  // This is a bit of dance. We got here because the source ReadableStream does not support
  // the internal, more efficient kj pipe (which means it is a JavaScript-backed ReadableStream).
  // We need to call read() on the source which returns a JavaScript Promise, wait on it to resolve,
  // then call write() which returns a kj::Promise. Before each iteration we check to see if either
  // the source or the destination have errored or closed and handle accordingly. At some point we
  // should explore if there are ways of making this more efficient. For the most part, however,
  // every read from the source must call into JavaScript to advance the ReadableStream.

  auto& ioContext = IoContext::current();

  if (source == kj::none) {
    return js.resolvedPromise();
  }

  if (checkSignal(js)) {
    // If the signal is triggered, checkSignal will handle erroring the source and destination.
    // It also handles popping the Pipe request from the queue.
    return js.resolvedPromise();
  }

  // Here we check the closed and errored states of both the source and the destination,
  // propagating those states to the other based on the options. This check must be
  // performed at the start of each iteration in the pipe loop.
  //
  // TODO(soon): These are the same checks made before we entered the loop. Try to
  // unify the code to reduce duplication.

  // source is guaranteed non-null at this point — we checked above.
  // Bind a local reference for ergonomic access through the checks below.
  // This aliases the kj::Ptr stored in this->source; releaseSource() nulls
  // that Ptr, so after releaseSource() is called this local MUST NOT be
  // used. Each branch returns immediately after releaseSource(), so this is
  // enforced by control flow.
  auto& source = KJ_ASSERT_NONNULL(this->source);
  auto& parentRef = parent;
  bool preventAbort = flags.preventAbort;
  bool preventCancel = flags.preventCancel;
  bool preventClose = flags.preventClose;

  // Each branch below calls releaseSource(), which drops our kj::Ptr and then
  // releases the source's pipe lock through its controller (destroying the
  // PipeController). handlePromise's success/failure continuations check
  // state->source via KJ_IF_SOME and skip the source-derefs they would
  // otherwise have done. We also stash the captured source error so the
  // success continuation can settle the pipe promise with the right reason.

  KJ_IF_SOME(errored, source->tryGetErrored(js)) {
    auto ownerRef = parentRef.addRef();
    capturedSourceError = errored.addRef(js);
    releaseSource(js);
    if (!preventAbort && parentRef.state.isActive()) {
      // ownerRef above keeps parent alive across abortActiveWritable().
      parentRef.abortActiveWritable(js, errored);  // NOLINT(jsg-js-reentry)
      return rejectedPipeStep(js, errored);
    }

    // If preventAbort was true, we're going to unlock the destination now.
    parentRef.writeState.transitionTo<Unlocked>();
    return rejectedPipeStep(js, errored);
  }

  auto getReadableRef = [&]() -> kj::Maybe<jsg::Ref<ReadableStream>> {
    kj::Maybe<jsg::Ref<ReadableStream>> maybeRef;
    parentRef.writeState.whenState<PipeLocked>(
        [&](PipeLocked& locked) { maybeRef = locked.ref.tryAddRef(js); });
    return kj::mv(maybeRef);
  };

  KJ_IF_SOME(errored, parentRef.state.tryGetUnsafe<StreamStates::Errored>()) {
    auto reason = errored.getHandle(js);
    auto readableRef = getReadableRef();
    parentRef.writeState.transitionTo<Unlocked>();
    if (!preventCancel) {
      releaseSource(js, reason);
      return rejectedPipeStep(js, reason);
    }
    releaseSource(js);
    return js.resolvedPromise();
  }

  if (source->isClosed()) {
    releaseSource(js);
    if (!preventClose) {
      KJ_ASSERT(!parentRef.state.is<StreamStates::Errored>());
      if (!parentRef.isClosedOrClosing()) {
        // We'll only be here if the sink is in the Writable state.
        auto& ioContext = IoContext::current();
        // Capture a ref to the state to keep it alive during async operations.
        auto pipeState = getState();
        auto promise = KJ_ASSERT_NONNULL(parentRef.state.whenActive([&](IoOwn<Writable>& writable) {
          return writable->canceler.wrap(writable->sink->end());
        }));
        IoContext::AwaitIoOperation traceOperation(ioContext, "stream_close"_kj);
        return ioContext.awaitIo(js, kj::mv(promise), [](jsg::Lock&) {})
            .then(js, ioContext.addFunctor([state = pipeState.addRef()](jsg::Lock& js) mutable {
          if (state->isAborted()) return;
          state->tryFinishCloseParent(js);
        }),
                ioContext.addFunctor(
                    [state = pipeState.addRef()](jsg::Lock& js, jsg::Value reason) mutable {
          if (state->isAborted()) return;
          auto error = jsg::JsValue(reason.getHandle(js));
          state->tryFinishErrorParent(js, error);
        }));
      }
      parentRef.writeState.transitionTo<Unlocked>();
    }
    return js.resolvedPromise();
  }

  if (parentRef.isClosedOrClosing()) {
    auto readableRef = getReadableRef();
    auto destClosed = js.typeError("This destination writable stream is closed."_kj);
    parentRef.writeState.transitionTo<Unlocked>();

    if (!preventCancel) {
      releaseSource(js, destClosed);
    } else {
      releaseSource(js);
    }

    return rejectedPipeStep(js, destClosed);
  }

  // The read can run the source's pull algorithm, and that code can end this pipe, destroying
  // *this and dropping the last reference to the source, while the read is still on the stack.
  // Keep the source alive until the read returns, and take everything the continuations need
  // from *this before starting it.
  auto readableRef = readable.addRef();
  auto state = getState();
  auto errorState = state.addRef();
  // readableRef above keeps the source alive across read().
  return source->read(js).then(js,  // NOLINT(jsg-js-reentry)
      ioContext.addFunctor(
          [state = kj::mv(state)](jsg::Lock& js, ReadResult result) mutable -> jsg::Promise<void> {
    if (state->isAborted() || state->checkSignal(js) || result.done) {
      return js.resolvedPromise();
    }

    // WritableStreamInternalControllers only support byte data. If we can't
    // interpret the result.value as bytes, then we error the pipe; otherwise
    // we sent those bytes on to the WritableStreamSink.
    KJ_IF_SOME(value, result.value) {
      auto handle = value.getHandle(js);

      if (handle.isArrayBuffer() || handle.isSharedArrayBuffer() || handle.isArrayBufferView() ||
          handle.isString()) {
        // addFunctor so the Rc<State> (whose `owner` ref strongly pins the
        // destination stream) is dropped at IoContext teardown even if the
        // write promise never settles; a bare capture would otherwise retain
        // both streams on the isolate heap until isolate death.
        auto& ioContext = IoContext::current();
        return state->write(js, handle)
            .then(js,
                ioContext.addFunctor(
                    [state = state.addRef()](jsg::Lock& js) mutable -> jsg::Promise<void> {
          return state->pipeLoop(js);
        }),
                ioContext.addFunctor([state = state.addRef()](jsg::Lock& js,
                                         jsg::Value reason) mutable -> jsg::Promise<void> {
          if (state->isAborted() || state->isSourceReleased()) {
            return js.resolvedPromise();
          }
          auto error = jsg::JsValue(reason.getHandle(js));
          state->tryErrorParent(js, error);
          return state->pipeLoop(js);
        }));
      }
    }
    // Undefined and null are perfectly valid values to pass through a ReadableStream,
    // but we can't interpret them as bytes so if we get them here, we error the pipe.
    state->tryNoBytesError(js);
    // The error condition will be handled at the start of the next iteration.
    return state->pipeLoop(js);
  }),
      ioContext.addFunctor([state = kj::mv(errorState)](
                               jsg::Lock& js, jsg::Value reason) mutable -> jsg::Promise<void> {
    if (state->isAborted() || state->isSourceReleased()) {
      return js.resolvedPromise();
    }
    // The error will be processed and propagated in the next iteration.
    return state->pipeLoop(js);
  }));
}

void WritableStreamInternalController::Pipe::State::releaseSource(
    jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeError) {
  KJ_IF_SOME(pipe, weakRef.tryGet()) {
    // releaseSource() with a cancel reason may destroy the Pipe via reentrant user JS
    // (see the State declaration); it must be the last use of `pipe`.
    pipe.releaseSource(js, kj::mv(maybeError));  // NOLINT(jsg-js-reentry)
  }
}

kj::StringPtr WritableStreamInternalController::Pipe::jsgGetMemoryName() const {
  return "Pipe"_kjc;
}

size_t WritableStreamInternalController::Pipe::jsgGetMemorySelfSize() const {
  return sizeof(Pipe);
}

void WritableStreamInternalController::Pipe::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("readable", readable);
  tracker.trackField("promise", promise);
  KJ_IF_SOME(signal, maybeSignal) {
    signal.trackField(tracker, "signal");
  }
  tracker.trackField("capturedSourceError", capturedSourceError);
}

kj::Maybe<WritableStreamInternalController::Pipe::DetachedSource> WritableStreamInternalController::
    Pipe::takeSource() {
  KJ_IF_SOME(s, source) {
    DetachedSource detached{readable.addRef(), kj::mv(s)};
    source = kj::none;
    return kj::mv(detached);
  }
  return kj::none;
}

void WritableStreamInternalController::Pipe::DetachedSource::release(
    jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeError) {
  // Drop our kj::Ptr to the source's PipeController first, then release the pipe lock
  // through the source's controller. The release destroys the PipeController, which is
  // not allowed while our pointer to it remains.
  source = kj::none;
  readable->getController().releasePipeLock(js, maybeError);
}

void WritableStreamInternalController::Pipe::DetachedSource::closeAndRelease(jsg::Lock& js) {
  KJ_IF_SOME(s, source) {
    // DetachedSource holds a strong ref to `readable` for the duration of this call.
    s->close(js);  // NOLINT(jsg-js-reentry)
  }
  release(js);
}

void WritableStreamInternalController::Pipe::DetachedSource::errorAndRelease(
    jsg::Lock& js, jsg::JsValue reason) {
  KJ_IF_SOME(s, source) {
    // DetachedSource holds a strong ref to `readable` for the duration of this call.
    s->error(js, reason);  // NOLINT(jsg-js-reentry)
  }
  release(js);
}

void WritableStreamInternalController::Pipe::releaseSource(
    jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeError) {
  // The `source == kj::none` guard inside takeSource() makes this idempotent AND ensures we
  // never release a pipe lock we no longer own. Holding `readable` inside DetachedSource keeps
  // the source alive across a cancel algorithm that may re-enter the destination and destroy
  // this Pipe.
  KJ_IF_SOME(detached, takeSource()) {
    detached.release(js, maybeError);
  }
}

void WritableStreamInternalController::drain(jsg::Lock& js, jsg::JsValue reason) {
  doError(js, reason);
  // Each event's handles are moved into stack locals (making them strong per
  // jsg::Data::moveFromTraced) and the entry is popped BEFORE any settlement or
  // releasePipeLock(), either of which can synchronously re-enter JS and invoke drain() again.
  // Moving the RingBuffer itself into a local would not do: that transfers the storage without
  // moving any element, leaving traced handles weak and unreached across GC.
  while (!queue.empty()) {
    KJ_SWITCH_ONEOF(queue.front().event) {
      KJ_CASE_ONEOF(writeRequest, Write) {
        auto promise = kj::mv(writeRequest.promise);
        queue.pop_front();
        maybeRejectPromise<void>(js, promise, reason);
      }
      KJ_CASE_ONEOF(pipeRequest, jsg::TracedOwn<Pipe>) {
        // Extract the promise and source handle and pop the Pipe before releasePipeLock() or
        // settlement, either of which can re-enter JS and tear down this controller.
        auto promise = pipeRequest->takePromise();
        auto preventCancel = pipeRequest->flags.preventCancel;
        auto detachedSource = pipeRequest->takeSource();
        queue.pop_front();
        // Cancel (unless preventCancel) and unlock the source. Note that the unlock
        // happens even under preventCancel: the pipe is over, so holding the source's
        // pipe lock any longer would leave it locked forever. This matches the standard
        // (JS) pipe loop and the spec, which release the reader lock on any completion.
        KJ_IF_SOME(detached, detachedSource) {
          detached.release(js, preventCancel ? kj::Maybe<jsg::JsValue>(kj::none) : reason);
        }
        maybeRejectPromise<void>(js, promise, reason);
      }
      KJ_CASE_ONEOF(closeRequest, Close) {
        auto promise = kj::mv(closeRequest.promise);
        queue.pop_front();
        maybeRejectPromise<void>(js, promise, reason);
      }
      KJ_CASE_ONEOF(flushRequest, Flush) {
        auto promise = kj::mv(flushRequest.promise);
        queue.pop_front();
        maybeRejectPromise<void>(js, promise, reason);
      }
    }
  }
  writeLoopRunning = false;
}

void WritableStreamInternalController::visitForGc(jsg::GcVisitor& visitor) {
  for (auto& event: queue) {
    KJ_SWITCH_ONEOF(event.event) {
      KJ_CASE_ONEOF(write, Write) {
        visitor.visit(write.promise);
      }
      KJ_CASE_ONEOF(close, Close) {
        visitor.visit(close.promise);
      }
      KJ_CASE_ONEOF(flush, Flush) {
        visitor.visit(flush.promise);
      }
      KJ_CASE_ONEOF(pipe, jsg::TracedOwn<Pipe>) {
        visitor.visit(pipe);
      }
    }
  }
  KJ_IF_SOME(locked, writeState.tryGetUnsafe<WriterLocked>()) {
    visitor.visit(locked);
  }
  visitor.visit(maybeClosureWaitable, maybePendingAbort);
  // Without this visit the reason stays strong, and a reason that reaches this stream keeps it
  // alive forever.
  KJ_IF_SOME(errored, state.tryGetUnsafe<StreamStates::Errored>()) {
    visitor.visit(errored);
  }
}

void ReadableStreamInternalController::visitForGc(jsg::GcVisitor& visitor) {
  KJ_IF_SOME(locked, readState.tryGetUnsafe<ReaderLocked>()) {
    visitor.visit(locked);
  }
  // As in WritableStreamInternalController::visitForGc().
  KJ_IF_SOME(errored, state.tryGetUnsafe<StreamStates::Errored>()) {
    visitor.visit(errored);
  }
}

kj::Maybe<kj::Ptr<ReadableStreamController::PipeController>> ReadableStreamInternalController::
    tryPipeLock() {
  if (isLockedToReader()) {
    return kj::none;
  }
  return readState
      .transitionTo<PipeLocked>(
          addPtrToThis(), IoContext::current().addObject(kj::heap<kj::Canceler>()))
      .getPtr();
}

bool ReadableStreamInternalController::PipeLocked::isClosed() {
  return inner->state.is<StreamStates::Closed>();
}

kj::Maybe<jsg::JsValue> ReadableStreamInternalController::PipeLocked::tryGetErrored(jsg::Lock& js) {
  KJ_IF_SOME(errored, inner->state.tryGetUnsafe<StreamStates::Errored>()) {
    return errored.getHandle(js);
  }
  return kj::none;
}

void ReadableStreamInternalController::PipeLocked::close(jsg::Lock& js) {
  inner->doClose(js);
}

void ReadableStreamInternalController::PipeLocked::error(jsg::Lock& js, jsg::JsValue reason) {
  inner->doError(js, reason);
}

void ReadableStreamInternalController::releasePipeLock(
    jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeError) {
  if (!readState.is<PipeLocked>()) return;
  KJ_IF_SOME(error, maybeError) {
    if (state.is<Readable>()) {
      doCancel(js, error);
    }
  }
  // The transition destroys the PipeLocked (the PipeController the pipe machinery held
  // a kj::Ptr to); the caller must have dropped all of its pointers before calling.
  (void)readState.transitionFromTo<PipeLocked, Unlocked>();
}

kj::Maybe<kj::Promise<void>> ReadableStreamInternalController::PipeLocked::tryPumpTo(
    kj::Ptr<WritableStreamSink> sink, bool end) {
  // This is safe because the caller should have already checked isClosed and tryGetErrored
  // and handled those before calling tryPumpTo. Retain a shared claim for the lifetime of the KJ
  // pump so transitioning the controller's state cannot free the source mid-pump.
  auto& readable = KJ_ASSERT_NONNULL(inner->state.tryGetUnsafe<Readable>());
  auto pumpSource = readable.addRef();
  auto pump = IoContext::current().waitForDeferredProxy(pumpSource->pumpTo(kj::mv(sink), end));
  return pumpCanceler->wrap(pump.attach(kj::mv(pumpSource)));
}

jsg::Promise<ReadResult> ReadableStreamInternalController::PipeLocked::read(jsg::Lock& js) {
  return KJ_ASSERT_NONNULL(inner->read(js, kj::none));
}

jsg::Promise<jsg::JsRef<jsg::JsArrayBuffer>> ReadableStreamInternalController::readAllBytes(
    jsg::Lock& js, uint64_t limit) {
  if (isLockedToReader()) {
    return js.rejectedPromise<jsg::JsRef<jsg::JsArrayBuffer>>(
        js.typeError("This ReadableStream is currently locked to a reader."_kj));
  }
  if (isPendingClosure) {
    return js.rejectedPromise<jsg::JsRef<jsg::JsArrayBuffer>>(
        js.typeError("This ReadableStream belongs to an object that is closing."_kj));
  }
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      auto ab = jsg::JsArrayBuffer::create(js, 0);
      return js.resolvedPromise(ab.addRef(js));
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      return js.rejectedPromise<jsg::JsRef<jsg::JsArrayBuffer>>(errored.getHandle(js));
    }
    KJ_CASE_ONEOF(readable, Readable) {
      auto source = KJ_ASSERT_NONNULL(removeSource(js));
      auto& context = IoContext::current();
      KJ_IF_SOME(bytes, source->tryGetBufferedBody()) {
        // AllReader rejects bodies that reach the limit, even exactly.
        if (bytes.size() < limit) {
          return js.resolvedPromise(jsg::JsArrayBuffer::create(js, bytes).addRef(js));
        }
      }
      return context.awaitIoLegacy(js, source->readAllBytes(limit).attach(kj::mv(source)))
          .then(js, [](jsg::Lock& js, kj::Array<kj::byte> bytes) -> jsg::JsRef<jsg::JsArrayBuffer> {
        auto ab = jsg::JsArrayBuffer::create(js, bytes);
        return ab.addRef(js);
      });
    }
  }
  KJ_UNREACHABLE;
}

jsg::Promise<kj::String> ReadableStreamInternalController::readAllText(
    jsg::Lock& js, uint64_t limit) {
  if (isLockedToReader()) {
    return js.rejectedPromise<kj::String>(
        js.typeError("This ReadableStream is currently locked to a reader."_kj));
  }
  if (isPendingClosure) {
    return js.rejectedPromise<kj::String>(
        js.typeError("This ReadableStream belongs to an object that is closing."_kj));
  }
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      return js.resolvedPromise(kj::String());
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      return js.rejectedPromise<kj::String>(errored.getHandle(js));
    }
    KJ_CASE_ONEOF(readable, Readable) {
      auto source = KJ_ASSERT_NONNULL(removeSource(js));
      auto& context = IoContext::current();
      auto option = ReadAllTextOption::NULL_TERMINATE;
      KJ_IF_SOME(flags, FeatureFlags::tryGet(js)) {
        if (flags.getStripBomInReadAllText()) {
          option |= ReadAllTextOption::STRIP_BOM;
        }
      }
      KJ_IF_SOME(bytes, source->tryGetBufferedBody()) {
        // Match AllReader's strict limit before stripping the BOM.
        if (bytes.size() < limit) {
          if ((option & ReadAllTextOption::STRIP_BOM) && hasUtf8Bom(bytes)) {
            bytes = bytes.slice(UTF8_BOM_SIZE);
          }
          return js.resolvedPromise(kj::heapString(bytes.asChars()));
        }
      }
      return context.awaitIoLegacy(js, source->readAllText(limit, option).attach(kj::mv(source)));
    }
  }
  KJ_UNREACHABLE;
}

kj::Maybe<uint64_t> ReadableStreamInternalController::tryGetLength(StreamEncoding encoding) {
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {
      return static_cast<uint64_t>(0);
    }
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      return kj::none;
    }
    KJ_CASE_ONEOF(readable, Readable) {
      return readable->tryGetLength(encoding);
    }
  }
  KJ_UNREACHABLE;
}

void ReadableStreamInternalController::setOwnerRef(kj::Weak<ReadableStream> stream) {
  KJ_ASSERT(owner == nullptr);
  owner = kj::mv(stream);
}

kj::Own<ReadableStreamController> ReadableStreamInternalController::detach(
    jsg::Lock& js, bool ignoreDetached) {
  // Move the shared claim directly so repeated transfers do not nest Own adapters.
  auto source = KJ_ASSERT_NONNULL(removeSource(js, ignoreDetached));
  return kj::heap<ReadableStreamInternalController>(
      Readable(IoContext::current().createObject<kj::Rc<ReadableStreamSource>>(kj::mv(source))));
}

kj::Promise<DeferredProxy<void>> ReadableStreamInternalController::pumpTo(
    jsg::Lock& js, kj::Own<WritableStreamSink> sink, bool end) {
  auto source = KJ_ASSERT_NONNULL(removeSource(js));
  return pumpOwnedSourceToSink(source.toOwn(), kj::mv(sink), end);
}

StreamEncoding ReadableStreamInternalController::getPreferredEncoding() {
  return state.tryGetUnsafe<Readable>()
      .map([](Readable& readable) {
    return readable->getPreferredEncoding();
  }).orDefault(StreamEncoding::IDENTITY);
}

kj::Own<ReadableStreamController> newReadableStreamInternalController(
    IoContext& ioContext, kj::Own<ReadableStreamSource> source) {
  return kj::heap<ReadableStreamInternalController>(ReadableStreamInternalController::Readable(
      ioContext.createObject<kj::Rc<ReadableStreamSource>>(kj::mv(source))));
}

kj::Own<WritableStreamController> newWritableStreamInternalController(IoContext& ioContext,
    kj::Own<WritableStreamSink> sink,
    kj::Maybe<kj::Own<ByteStreamObserver>> observer,
    kj::Maybe<uint64_t> maybeHighWaterMark,
    kj::Maybe<jsg::Promise<void>> maybeClosureWaitable) {
  return kj::heap<WritableStreamInternalController>(
      kj::mv(sink), kj::mv(observer), maybeHighWaterMark, kj::mv(maybeClosureWaitable));
}

kj::StringPtr WritableStreamInternalController::jsgGetMemoryName() const {
  return "WritableStreamInternalController"_kjc;
}

size_t WritableStreamInternalController::jsgGetMemorySelfSize() const {
  return sizeof(WritableStreamInternalController);
}
void WritableStreamInternalController::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {}
    KJ_CASE_ONEOF(errored, StreamStates::Errored) {
      tracker.trackField("error", errored);
    }
    KJ_CASE_ONEOF(_, IoOwn<Writable>) {
      // Ideally we'd be able to track the size of any pending writes held in the sink's
      // queue but since it is behind an IoOwn and we won't be holding the IoContext here,
      // we can't.
      tracker.trackFieldWithSize("IoOwn<WritableStreamSink>", sizeof(IoOwn<WritableStreamSink>));
    }
  }
  KJ_IF_SOME(writerLocked, writeState.tryGetUnsafe<WriterLocked>()) {
    tracker.trackField("writerLocked", writerLocked);
  }
  tracker.trackField("pendingAbort", maybePendingAbort);
  tracker.trackField("maybeClosureWaitable", maybeClosureWaitable);

  for (auto& event: queue) {
    tracker.trackField("event", event);
  }
}

kj::StringPtr ReadableStreamInternalController::jsgGetMemoryName() const {
  return "ReadableStreamInternalController"_kjc;
}

size_t ReadableStreamInternalController::jsgGetMemorySelfSize() const {
  return sizeof(ReadableStreamInternalController);
}

void ReadableStreamInternalController::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(closed, StreamStates::Closed) {}
    KJ_CASE_ONEOF(error, StreamStates::Errored) {
      tracker.trackField("error", error);
    }
    KJ_CASE_ONEOF(readable, Readable) {
      // Ideally we'd be able to track the size of any pending reads held in the source's
      // queue but since it is behind an IoOwn and we won't be holding the IoContext here,
      // we can't.
      tracker.trackFieldWithSize("IoOwn<Rc<ReadableStreamSource>>", sizeof(Readable));
    }
  }
  KJ_SWITCH_ONEOF(readState) {
    KJ_CASE_ONEOF(unlocked, Unlocked) {}
    KJ_CASE_ONEOF(locked, Locked) {}
    KJ_CASE_ONEOF(pipeLocked, PipeLocked) {}
    KJ_CASE_ONEOF(readerLocked, ReaderLocked) {
      tracker.trackField("readerLocked", readerLocked);
    }
  }
}

}  // namespace workerd::api
