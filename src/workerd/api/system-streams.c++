// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "system-streams.h"

#include "util.h"

#include <kj/compat/brotli.h>
#include <kj/compat/gzip.h>
#include <kj/one-of.h>

namespace workerd::api {

// =======================================================================================
// EncodedAsyncInputStream

namespace {

// Translate exceptions from the underlying encoded stream (e.g. compression failures) into
// friendlier user-facing errors. Exceptions which do not match are passed through unchanged,
// since they are likely already jsg.TypeErrors.
kj::Exception translateEncodedStreamException(kj::Exception&& exception) {
  KJ_IF_SOME(e,
      translateKjException(exception,
          {
            {"gzip compressed stream ended prematurely"_kj,
              "Gzip compressed stream ended prematurely."_kj},
            {"gzip decompression failed"_kj, "Gzip decompression failed."},
            {"brotli state allocation failed"_kj, "Brotli state allocation failed."},
            {"invalid brotli window size"_kj, "Invalid brotli window size."},
            {"invalid brotli compression level"_kj, "Invalid brotli compression level."},
            {"brotli window size too big"_kj, "Brotli window size too big."},
            {"brotli compression failed"_kj, "Brotli compression failed."},
            {"brotli decompression failed"_kj, "Brotli decompression failed."},
            {"brotli compressed stream ended prematurely"_kj,
              "Brotli compressed stream ended prematurely."},
          })) {
    return kj::mv(e);
  }
  return kj::mv(exception);
}

// Represent a single StreamEncoding as an encoding chain: IDENTITY is the empty chain.
kj::Array<StreamEncoding> toEncodingChain(StreamEncoding encoding) {
  if (encoding == StreamEncoding::IDENTITY) {
    return nullptr;
  }
  return kj::arr(encoding);
}

// A wrapper around a native `kj::AsyncInputStream` which knows the underlying encoding of the
// stream and whether or not it requires pending event registration.
class EncodedAsyncInputStream final: public ReadableStreamSource {
 public:
  explicit EncodedAsyncInputStream(kj::Own<kj::AsyncInputStream> inner,
      kj::Array<StreamEncoding> encodings,
      IoContext& context,
      kj::Maybe<uint64_t> identityLength = kj::none);

  // Read bytes in identity encoding. If the stream is not already in identity encoding, it will be
  // converted to identity encoding via an appropriate stream wrapper.
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override;

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override;

  StreamEncoding getPreferredEncoding() override {
    // A chain of multiple encodings cannot be expressed as a single preferred encoding, so
    // advertise IDENTITY in that case; reads always produce fully-decoded bytes anyway.
    return encodings.size() == 1 ? encodings[0] : StreamEncoding::IDENTITY;
  }

  // Return the number of bytes, if known, which this input stream will produce if the sink is known
  // to be of a particular encoding.
  //
  // It is likely an error to call this function without immediately following it with a pumpTo()
  // to a EncodedAsyncOutputStream of that exact encoding.
  kj::Maybe<uint64_t> tryGetLength(StreamEncoding outEncoding) override;

  // Chain-aware variant: the length is known whenever the sink applies exactly this stream's
  // coding chain, because tryPumpFrom() then passes the bytes through unchanged.
  kj::Maybe<uint64_t> tryGetLength(kj::ArrayPtr<const StreamEncoding> outEncodings) override;

  // Consume this stream and return two streams with the same encoding that read the exact same
  // data.
  //
  // This implementation of `tryTee()` is not technically required for correctness, but prevents
  // re-encoding (and converting Content-Length responses to chunk-encoded responses) gzip and
  // brotli streams.
  kj::Maybe<Tee> tryTee(uint64_t limit) override;

  void cancel(kj::Exception reason) override;

 private:
  friend class EncodedAsyncOutputStream;

  void ensureIdentityEncoding();
  size_t accountRead(size_t amount, size_t minBytes);

  kj::Own<kj::AsyncInputStream> inner;
  // The stream's content encoding chain, in the order the codings were applied. Empty means
  // identity.
  kj::Array<StreamEncoding> encodings;
  kj::Maybe<uint64_t> identityLength;
  kj::Canceler canceler;

  IoContext& ioContext;
};

EncodedAsyncInputStream::EncodedAsyncInputStream(kj::Own<kj::AsyncInputStream> inner,
    kj::Array<StreamEncoding> encodings,
    IoContext& context,
    kj::Maybe<uint64_t> identityLength)
    : inner(kj::mv(inner)),
      encodings(kj::mv(encodings)),
      identityLength(identityLength),
      ioContext(context) {}

kj::Promise<size_t> EncodedAsyncInputStream::tryRead(
    void* buffer, size_t minBytes, size_t maxBytes) {
  ensureIdentityEncoding();

  return kj::evalNow([&]() -> kj::Promise<size_t> {
    // Fast path: serve the read synchronously if the data is already available (e.g. buffered
    // decompressed data or a pending pipe write). There is no need to register a pending event
    // since we never suspend, and the canceler does not apply since there is no in-flight
    // operation to cancel. Note that tryReadSync() may throw (e.g. on corrupt compressed data),
    // which the evalNow() catches so that the error translation below applies exactly as it
    // does for asynchronous reads.
    KJ_IF_SOME(n,
        inner->tryReadSync(kj::arrayPtr(static_cast<kj::byte*>(buffer), maxBytes), minBytes)) {
      return accountRead(n, minBytes);
    }

    return canceler
        .wrap(inner->tryRead(buffer, minBytes, maxBytes)
                  .then([self = addPtrToThis(), minBytes](size_t amount) {
      return self->accountRead(amount, minBytes);
    })).attach(ioContext.registerPendingEvent());
  }).catch_([](kj::Exception&& exception) -> kj::Promise<size_t> {
    return translateEncodedStreamException(kj::mv(exception));
  });
}

kj::Maybe<size_t> EncodedAsyncInputStream::tryReadSync(
    kj::ArrayPtr<kj::byte> buffer, size_t minBytes) {
  ensureIdentityEncoding();

  // There is no need to register a pending event since a synchronous read never suspends, and
  // the canceler does not apply since there is no in-flight operation to cancel.
  try {
    return inner->tryReadSync(buffer, minBytes).map([&](size_t amount) {
      return accountRead(amount, minBytes);
    });
  } catch (...) {
    // tryReadSync() may throw when a synchronous read is possible but fails (e.g. corrupt
    // compressed data); translate the error exactly as the asynchronous path would.
    kj::throwException(translateEncodedStreamException(kj::getCaughtExceptionAsKj()));
  }
}

kj::Maybe<uint64_t> EncodedAsyncInputStream::tryGetLength(StreamEncoding outEncoding) {
  if (outEncoding == StreamEncoding::IDENTITY && identityLength != kj::none) {
    return identityLength;
  }
  // A chain of multiple encodings can never match a single output encoding, so a length is only
  // known for identity or single-coding streams.
  bool matches = encodings.size() == 0 ? outEncoding == StreamEncoding::IDENTITY
                                       : encodings.size() == 1 && outEncoding == encodings[0];
  if (matches) {
    return inner->tryGetLength();
  } else {
    // We have no idea what the length will be once encoded/decoded.
    return kj::none;
  }
}

kj::Maybe<uint64_t> EncodedAsyncInputStream::tryGetLength(
    kj::ArrayPtr<const StreamEncoding> outEncodings) {
  if (outEncodings.size() == 0 && identityLength != kj::none) {
    return identityLength;
  }
  if (encodings.asPtr() == outEncodings) {
    // The sink applies exactly the chain this stream already carries, so tryPumpFrom() will move
    // the bytes through without decoding or re-encoding and the inner length is the wire length.
    return inner->tryGetLength();
  } else {
    // We have no idea what the length will be once encoded/decoded.
    return kj::none;
  }
}

size_t EncodedAsyncInputStream::accountRead(size_t amount, size_t minBytes) {
  KJ_IF_SOME(remaining, identityLength) {
    if (amount < minBytes) {
      remaining = 0;
    } else if (amount > remaining) {
      // The sender's count is no longer usable; do not let it underflow or reject the read.
      identityLength = kj::none;
    } else {
      remaining -= amount;
    }
  }
  return amount;
}

kj::Maybe<ReadableStreamSource::Tee> EncodedAsyncInputStream::tryTee(uint64_t limit) {
  if (!canceler.isEmpty()) {
    // An async read is still in flight on `inner`. Moving `inner` into kj::newTee() would
    // transfer its ownership away while `canceler` still holds a promise referencing it,
    // causing a use-after-free if both tee branches drop before the read settles.
    return kj::none;
  }

  // We tee the stream in its original encoding, because chances are highest that we'll be pumped
  // to sinks that are of the same encoding, and only read in identity encoding no more than once.
  //
  // Additionally, we should propagate the fact that this stream is a native stream to the branches
  // of the tee, so that branches which fall behind their siblings (and thus are reading from the
  // tee buffer) still register pending events correctly.
  auto tee = kj::newTee(kj::mv(inner), limit);

  Tee result;
  result.branches[0] = newSystemStream(
      newTeeErrorAdapter(kj::mv(tee.branches[0])), kj::heapArray(encodings.asPtr()), ioContext,
      identityLength);
  result.branches[1] = newSystemStream(
      newTeeErrorAdapter(kj::mv(tee.branches[1])), kj::heapArray(encodings.asPtr()), ioContext,
      identityLength);
  return kj::mv(result);
}

void EncodedAsyncInputStream::cancel(kj::Exception reason) {
  // Cancel any pending read operations. This will cause the wrapped promises to be rejected
  // with a cancellation exception, which properly cleans up the BlockedRead state in AsyncPipe
  // before the pipe itself is destroyed.
  canceler.cancel(kj::mv(reason));
}

void EncodedAsyncInputStream::ensureIdentityEncoding() {
  // Decompression gets added to the stream here if needed based on the content encoding chain.
  // Codings are listed in the order they were applied, so the chain is walked backwards: the
  // last-applied coding is decoded first, directly off the wire.
  for (size_t i = encodings.size(); i > 0; i--) {
    StreamEncoding encoding = encodings[i - 1];
    if (encoding == StreamEncoding::GZIP) {
      inner = kj::heap<kj::GzipAsyncInputStream>(*inner).attach(kj::mv(inner));
    } else if (encoding == StreamEncoding::BROTLI) {
      inner = kj::heap<kj::BrotliAsyncInputStream>(*inner).attach(kj::mv(inner));
    } else {
      // We currently support gzip and brotli as non-identity content encodings.
      KJ_FAIL_ASSERT("unsupported content encoding in chain");
    }
  }
  encodings = nullptr;
}

// =======================================================================================
// EncodedAsyncOutputStream

template <typename Compressor>
class CompressionAsyncOutputStream final: public kj::AsyncOutputStream {
 public:
  CompressionAsyncOutputStream(
      kj::AsyncOutputStream& inner, FlushCompressionAfterWrite flushAfterWrite)
      : inner(inner),
        compressor(inner),
        flushAfterWrite(flushAfterWrite) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    co_await compressor.write(buffer);
    if (flushAfterWrite) {
      co_await compressor.flush();
    }
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    co_await compressor.write(pieces);
    if (flushAfterWrite) {
      co_await compressor.flush();
    }
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return compressor.whenWriteDisconnected();
  }

  void abortWrite(kj::Exception&& reason) override {
    // KJ's compressors inherit AsyncOutputStream's no-op abortWrite().
    inner.abortWrite(kj::mv(reason));
  }

  kj::Promise<void> end() {
    return compressor.end();
  }

 private:
  kj::AsyncOutputStream& inner;
  Compressor compressor;
  FlushCompressionAfterWrite flushAfterWrite;
};

using GzipAsyncOutputStream = CompressionAsyncOutputStream<kj::GzipAsyncOutputStream>;
using BrotliAsyncOutputStream = CompressionAsyncOutputStream<kj::BrotliAsyncOutputStream>;

// A wrapper around a native `kj::AsyncOutputStream` which knows the underlying encoding of the
// stream and optimizes pumps from `EncodedAsyncInputStream`.
//
// The inner will be held on to right up until either end() or abort() is called.
// This is important because some AsyncOutputStream implementations perform cleanup
// operations equivalent to end() in their destructors (for instance HttpChunkedEntityWriter).
// If we wait to clear the kj::Own when the EncodedAsyncOutputStream is destroyed, and the
// EncodedAsyncOutputStream is owned (for instance) by an IoOwn, then the lifetime of the
// inner may be extended past when it should. Eventually, kj::AsyncOutputStream should
// probably have a distinct end() method of its own that we can defer to, but until it
// does, it is important for us to release it as soon as end() or abort() are called.
class EncodedAsyncOutputStream final: public WritableStreamSink {
 public:
  explicit EncodedAsyncOutputStream(kj::Own<kj::AsyncOutputStream> inner,
      kj::Array<StreamEncoding> encodings,
      IoContext& context,
      FlushCompressionAfterWrite flushAfterWrite);

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override;
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override;

  bool tryWriteSync(kj::ArrayPtr<const byte> buffer) override;
  bool tryWriteSync(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override;

  kj::Maybe<kj::Promise<DeferredProxy<void>>> tryPumpFrom(
      kj::Ptr<ReadableStreamSource> input, bool end) override;

  kj::Promise<void> end() override;

  void abort(kj::Exception reason) override;

  StreamEncoding disownEncodingResponsibility() override;

 private:
  void ensureIdentityEncoding();

  kj::Promise<void> pumpFromNative(kj::Ptr<ReadableStreamSource> source, bool end);

  // Transitions `inner` to `Ended` and returns a promise that ends the stream it held, which the
  // promise owns until it settles. Every path that ends the stream goes through here, so the
  // stream is ended at most once; a capnp ByteStream rejects a second end().
  kj::Promise<void> endInner();

  // Chain `promise` with end() calls for every compressor layer buried under `inner`, outermost
  // first, so that each layer's trailer is flushed through the layers beneath it. The caller is
  // responsible for keeping the layers alive until the returned promise settles.
  kj::Promise<void> endInnerLayers(kj::Promise<void> promise);

  // Unwrap `inner` as a `kj::AsyncOutputStream`.
  kj::AsyncOutputStream& getInner();
  // TODO(cleanup): Obviously this is polymorphism. We should be able to do better.

  // A sentinel indicating that the EncodedOutputStream has ended and is no longer usable.
  struct Ended {};

  // Compressor layers sitting between `inner` and the original stream, innermost first. Only
  // non-empty once a chain of more than one encoding has been applied: `inner` then holds the
  // outermost compressor, which writes into `innerLayers.back()`, and so on down to
  // `innerLayers.front()`, which writes into the original stream (attached to it). Declared
  // before `inner` so that `inner` is destroyed first.
  kj::Vector<kj::OneOf<kj::Own<GzipAsyncOutputStream>, kj::Own<BrotliAsyncOutputStream>>>
      innerLayers;

  // I use a OneOf here rather than probing with downcasts because end() must be called for
  // correctness rather than for optimization. I "know" this code will never be compiled w/o RTTI,
  // but I'm paranoid.
  kj::OneOf<kj::Own<kj::AsyncOutputStream>,
      kj::Own<GzipAsyncOutputStream>,
      kj::Own<BrotliAsyncOutputStream>,
      Ended>
      inner;

  // The sink's content encoding chain, in the order the codings are to be applied. Empty means
  // identity.
  kj::Array<StreamEncoding> encodings;
  FlushCompressionAfterWrite flushAfterWrite;

  IoContext& ioContext;
};

EncodedAsyncOutputStream::EncodedAsyncOutputStream(kj::Own<kj::AsyncOutputStream> inner,
    kj::Array<StreamEncoding> encodings,
    IoContext& context,
    FlushCompressionAfterWrite flushAfterWrite)
    : inner(kj::mv(inner)),
      encodings(kj::mv(encodings)),
      flushAfterWrite(flushAfterWrite),
      ioContext(context) {}

kj::Promise<void> EncodedAsyncOutputStream::write(kj::ArrayPtr<const byte> buffer) {
  // Alternatively, we could throw here but this is erring on the side of leniency.
  if (inner.is<Ended>()) return kj::READY_NOW;

  ensureIdentityEncoding();

  auto& target = getInner();
  // The evalNow() converts a synchronous throw from the tryWriteSync() probe (which the
  // contract permits when a synchronous write is possible but fails) into a rejected promise,
  // preserving write()'s never-throws-synchronously behavior for callers reached directly
  // from JS (e.g. the internal controller's write loop).
  return kj::evalNow([&]() -> kj::Promise<void> {
    if (target.tryWriteSync(buffer)) {
      // Fast path: the write completed synchronously (e.g. into a waiting reader or an
      // in-memory buffer). No pending event registration is needed since we never suspend.
      return kj::READY_NOW;
    }

    return target.write(buffer).attach(ioContext.registerPendingEvent());
  });
}

kj::Promise<void> EncodedAsyncOutputStream::write(
    kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) {
  // Alternatively, we could throw here but this is erring on the side of leniency.
  if (inner.is<Ended>()) return kj::READY_NOW;

  ensureIdentityEncoding();

  auto& target = getInner();
  // See the buffer overload above for why the evalNow() is needed.
  return kj::evalNow([&]() -> kj::Promise<void> {
    if (target.tryWriteSync(pieces)) {
      // Fast path: the write completed synchronously (e.g. into a waiting reader or an
      // in-memory buffer). No pending event registration is needed since we never suspend.
      return kj::READY_NOW;
    }

    return target.write(pieces).attach(ioContext.registerPendingEvent());
  });
}

bool EncodedAsyncOutputStream::tryWriteSync(kj::ArrayPtr<const byte> buffer) {
  // Mirrors write(): writes on an ended stream are silently ignored, so they trivially
  // "complete" synchronously.
  if (inner.is<Ended>()) return true;

  ensureIdentityEncoding();

  // No pending event registration is needed since a synchronous write never suspends.
  return getInner().tryWriteSync(buffer);
}

bool EncodedAsyncOutputStream::tryWriteSync(
    kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) {
  if (inner.is<Ended>()) return true;

  ensureIdentityEncoding();

  return getInner().tryWriteSync(pieces);
}

kj::Maybe<kj::Promise<DeferredProxy<void>>> EncodedAsyncOutputStream::tryPumpFrom(
    kj::Ptr<ReadableStreamSource> input, bool end) {

  // If this output stream has already been ended, then there's nothing more to
  // pump into it, just return an immediately resolved promise. Alternatively
  // we could throw here.
  if (inner.is<Ended>()) {
    return kj::Promise<DeferredProxy<void>>(DeferredProxy<void>{kj::READY_NOW});
  }

  KJ_IF_SOME(nativeInput, kj::dynamicDowncastIfAvailable<EncodedAsyncInputStream>(*input.get())) {
    // We can avoid putting our inner streams into identity encoding if the input and output both
    // have the same encoding. Since ReadableStreamSource/WritableStreamSink always pump everything
    // (there is no `amount` parameter like in the KJ equivalents), we can assume that we will
    // always stop at a valid endpoint.
    //
    // Note that even if we have to pump in identity encoding, there is no reason to return nullptr.
    // We can still optimize the pump a little by registering only a single pending event rather
    // than falling back to the heavier weight algorithm in ReadableStreamSource, which depends on
    // tryRead() and write() registering their own individual events on every call.
    if (nativeInput.encodings.asPtr() != encodings.asPtr()) {
      ensureIdentityEncoding();
      nativeInput.ensureIdentityEncoding();
    }

    // Since this is a system stream, the pump task is eligible to be deferred past IoContext
    // lifetime!
    return kj::Promise<DeferredProxy<void>>(
        DeferredProxy<void>{pumpFromNative(kj::mv(input), end)});
  }

  return kj::none;
}

// A coroutine, so that its frame holds a counted pointer to each end for the whole pump, which can
// outlive the IoContext. The caller must still keep both ends alive until the pump settles; with
// pointer counting enabled, destroying either one early is caught rather than read after free.
kj::Promise<void> EncodedAsyncOutputStream::pumpFromNative(
    kj::Ptr<ReadableStreamSource> source, bool end) {
  auto self = addPtrToThis();
  auto& nativeInput = kj::downcast<EncodedAsyncInputStream>(source.asRef());
  auto& input = *nativeInput.inner;
  auto& output = getInner();
  // The optimized pump bypasses decoded reads. Its source is consumed while the pump runs;
  // only successful completion establishes a remaining identity length of zero.
  nativeInput.identityLength = kj::none;

  // When the input advertises its length, pump exactly that length and then verify EOF with
  // a direct read on the input. A single unbounded pump-to-EOF can deadlock: if the
  // destination adopts the pump (e.g. kj's AsyncPipe) and its reader consumes exactly the
  // expected number of bytes and then stops reading while keeping the read end open, no one
  // ever issues the read that would observe the input's EOF, and the pump never settles.
  // The explicit read still drains the input through EOF, so the producer observes clean
  // completion rather than a mid-stream drop.
  KJ_IF_SOME(length, input.tryGetLength()) {
    co_await input.pumpTo(output, length);
    kj::byte extra;
    auto n = co_await input.tryRead(&extra, 1, 1);
    JSG_REQUIRE(n == 0, TypeError, "Stream produced more data than its advertised length.");
  } else {
    co_await input.pumpTo(output);
  }
  nativeInput.identityLength = uint64_t{0};

  if (end) {
    // Not end(): this pump may outlive the IoContext, so it must not register a pending event.
    co_await endInner();
  }
}

StreamEncoding EncodedAsyncOutputStream::disownEncodingResponsibility() {
  if (encodings.size() > 1) {
    // A chain of multiple encodings cannot be handed to the caller as a single StreamEncoding,
    // so we keep responsibility for applying it. Identity writes remain correct either way.
    return StreamEncoding::IDENTITY;
  }
  StreamEncoding result = encodings.size() == 1 ? encodings[0] : StreamEncoding::IDENTITY;
  encodings = nullptr;
  return result;
}

kj::Promise<void> EncodedAsyncOutputStream::end() {
  if (inner.is<Ended>()) return kj::READY_NOW;

  return endInner().attach(ioContext.registerPendingEvent());
}

kj::Promise<void> EncodedAsyncOutputStream::endInner() {
  kj::Promise<void> promise = kj::READY_NOW;

  // TODO(cleanup): When KJ streams are refactored to have a general end(), this stupid switch
  //   can go away.
  KJ_SWITCH_ONEOF(inner) {
    KJ_CASE_ONEOF(stream, kj::Own<kj::AsyncOutputStream>) {
      KJ_IF_SOME(ee, kj::dynamicDowncastIfAvailable<capnp::ExplicitEndOutputStream>(*stream)) {
        promise = ee.end().attach(kj::mv(stream));
      } else KJ_IF_SOME(aio, kj::dynamicDowncastIfAvailable<kj::AsyncIoStream>(*stream)) {
        aio.shutdownWrite();
        promise = promise.attach(kj::mv(stream));
      }
    }
    KJ_CASE_ONEOF(gz, kj::Own<GzipAsyncOutputStream>) {
      promise = endInnerLayers(gz->end()).attach(kj::mv(gz), kj::mv(innerLayers));
    }
    KJ_CASE_ONEOF(br, kj::Own<BrotliAsyncOutputStream>) {
      promise = endInnerLayers(br->end()).attach(kj::mv(br), kj::mv(innerLayers));
    }
    KJ_CASE_ONEOF(e, Ended) {}
  }

  inner.init<Ended>();

  return promise;
}

void EncodedAsyncOutputStream::abort(kj::Exception reason) {
  KJ_SWITCH_ONEOF(inner) {
    KJ_CASE_ONEOF(stream, kj::Own<kj::AsyncOutputStream>) {
      stream->abortWrite(kj::mv(reason));
    }
    KJ_CASE_ONEOF(gz, kj::Own<GzipAsyncOutputStream>) {
      gz->abortWrite(kj::mv(reason));
    }
    KJ_CASE_ONEOF(br, kj::Own<BrotliAsyncOutputStream>) {
      br->abortWrite(kj::mv(reason));
    }
    KJ_CASE_ONEOF(e, Ended) {}
  }
  inner.init<Ended>();
  // Layers are destroyed back-to-front, i.e. outermost first.
  innerLayers.clear();
}

void EncodedAsyncOutputStream::ensureIdentityEncoding() {
  // Compression gets added to the stream here if needed based on the content encoding chain.
  KJ_DASSERT(!inner.is<Ended>(), "the EncodedAsyncOutputStream has been ended or aborted");
  if (encodings.size() == 0) {
    return;
  }

  // This is safe because only a kj::AsyncOutputStream can have non-identity encoding.
  auto base = kj::mv(inner.get<kj::Own<kj::AsyncOutputStream>>());

  // Codings are listed in the order they were applied: writes must pass through the compressors
  // in list order, so the compressor for the last-applied coding is created first, closest to
  // the wire, and takes ownership of the original stream. Any further layers stack on top of it;
  // the compressor for the first-listed coding becomes the outermost stream in `inner`. With a
  // single coding this reduces to wrapping the original stream directly, exactly as before.
  kj::AsyncOutputStream* target = base.get();
  for (size_t i = encodings.size(); i > 1; i--) {
    StreamEncoding encoding = encodings[i - 1];
    bool innermost = i == encodings.size();
    if (encoding == StreamEncoding::GZIP) {
      auto layer = innermost
          ? kj::heap<GzipAsyncOutputStream>(*target, flushAfterWrite).attach(kj::mv(base))
          : kj::heap<GzipAsyncOutputStream>(*target, flushAfterWrite);
      target = layer.get();
      innerLayers.add(kj::mv(layer));
    } else if (encoding == StreamEncoding::BROTLI) {
      auto layer = innermost
          ? kj::heap<BrotliAsyncOutputStream>(*target, flushAfterWrite).attach(kj::mv(base))
          : kj::heap<BrotliAsyncOutputStream>(*target, flushAfterWrite);
      target = layer.get();
      innerLayers.add(kj::mv(layer));
    } else {
      // We currently support gzip and brotli as non-identity content encodings.
      KJ_FAIL_ASSERT("unsupported content encoding in chain");
    }
  }

  StreamEncoding outermost = encodings[0];
  if (outermost == StreamEncoding::GZIP) {
    if (encodings.size() == 1) {
      inner = kj::heap<GzipAsyncOutputStream>(*target, flushAfterWrite).attach(kj::mv(base));
    } else {
      inner = kj::heap<GzipAsyncOutputStream>(*target, flushAfterWrite);
    }
  } else if (outermost == StreamEncoding::BROTLI) {
    if (encodings.size() == 1) {
      inner = kj::heap<BrotliAsyncOutputStream>(*target, flushAfterWrite).attach(kj::mv(base));
    } else {
      inner = kj::heap<BrotliAsyncOutputStream>(*target, flushAfterWrite);
    }
  } else {
    // We currently support gzip and brotli as non-identity content encodings.
    KJ_FAIL_ASSERT("unsupported content encoding in chain");
  }
  encodings = nullptr;
}

kj::Promise<void> EncodedAsyncOutputStream::endInnerLayers(kj::Promise<void> promise) {
  for (size_t i = innerLayers.size(); i > 0; i--) {
    KJ_SWITCH_ONEOF(innerLayers[i - 1]) {
      KJ_CASE_ONEOF(gz, kj::Own<GzipAsyncOutputStream>) {
        promise = promise.then([&gz = *gz]() { return gz.end(); });
      }
      KJ_CASE_ONEOF(br, kj::Own<BrotliAsyncOutputStream>) {
        promise = promise.then([&br = *br]() { return br.end(); });
      }
    }
  }
  return promise;
}

kj::AsyncOutputStream& EncodedAsyncOutputStream::getInner() {
  KJ_SWITCH_ONEOF(inner) {
    KJ_CASE_ONEOF(stream, kj::Own<kj::AsyncOutputStream>) {
      return *stream;
    }
    KJ_CASE_ONEOF(gz, kj::Own<GzipAsyncOutputStream>) {
      return *gz;
    }
    KJ_CASE_ONEOF(br, kj::Own<BrotliAsyncOutputStream>) {
      return *br;
    }
    KJ_CASE_ONEOF(ended, Ended) {
      KJ_FAIL_ASSERT("the EncodedAsyncOutputStream has been ended or aborted.");
    }
  }

  KJ_UNREACHABLE;
}

}  // namespace

kj::Own<ReadableStreamSource> newSystemStream(kj::Own<kj::AsyncInputStream> inner,
    StreamEncoding encoding,
    IoContext& context,
    kj::Maybe<uint64_t> identityLength) {
  return kj::heap<EncodedAsyncInputStream>(
      kj::mv(inner), toEncodingChain(encoding), context, identityLength);
}
kj::Own<ReadableStreamSource> newSystemStream(kj::Own<kj::AsyncInputStream> inner,
    kj::Array<StreamEncoding> encodings,
    IoContext& context,
    kj::Maybe<uint64_t> identityLength) {
  return kj::heap<EncodedAsyncInputStream>(
      kj::mv(inner), kj::mv(encodings), context, identityLength);
}
kj::Own<WritableStreamSink> newSystemStream(kj::Own<kj::AsyncOutputStream> inner,
    StreamEncoding encoding,
    IoContext& context,
    FlushCompressionAfterWrite flushAfterWrite) {
  return kj::heap<EncodedAsyncOutputStream>(
      kj::mv(inner), toEncodingChain(encoding), context, flushAfterWrite);
}
kj::Own<WritableStreamSink> newSystemStream(kj::Own<kj::AsyncOutputStream> inner,
    kj::Array<StreamEncoding> encodings,
    IoContext& context,
    FlushCompressionAfterWrite flushAfterWrite) {
  return kj::heap<EncodedAsyncOutputStream>(
      kj::mv(inner), kj::mv(encodings), context, flushAfterWrite);
}

SystemMultiStream newSystemMultiStream(kj::Rc<kj::AsyncIoStream> stream, IoContext& context) {

  return {.readable = kj::heap<EncodedAsyncInputStream>(stream.addRef().toOwn(), nullptr, context),
    .writable = kj::heap<EncodedAsyncOutputStream>(
        kj::mv(stream).toOwn(), nullptr, context, FlushCompressionAfterWrite::NO)};
}

ContentEncodingOptions::ContentEncodingOptions(CompatibilityFlags::Reader flags)
    : brotliEnabled(flags.getBrotliContentEncoding()),
      chainEnabled(flags.getContentEncodingChain()) {}

namespace {

// Upper bound on the number of codings we are willing to decode from one Content-Encoding
// header, counted after skipping "identity" tokens and empty list elements (neither names a
// transformation to undo). Longer lists are passed through unchanged. The value matches
// undici's maxContentEncodings, though undici counts raw list elements and fails the fetch
// instead of passing the body through.
constexpr size_t MAX_CONTENT_ENCODINGS = 5;

// Parse a Content-Encoding header value as the comma-separated list of codings RFC 9110 defines,
// listed in the order they were applied. Empty list elements are ignored, as RFC 9110 5.6.1.2
// says recipients should, and "identity" tokens denote no transformation, so neither contributes
// to the chain. If any coding is unsupported (or the chain is too long), returns the empty chain
// so the body is passed through unchanged, consistent with the longstanding behavior for a
// single unsupported value.
kj::Array<StreamEncoding> parseContentEncodings(
    kj::StringPtr value, ContentEncodingOptions options) {
  kj::Vector<StreamEncoding> encodings;
  for (kj::ArrayPtr<const char> token: value.asArray().split(',')) {
    // Trim optional whitespace (SP / HTAB) around the coding.
    while (token.size() > 0 && (token.front() == ' ' || token.front() == '\t')) {
      token = token.slice(1, token.size());
    }
    while (token.size() > 0 && (token.back() == ' ' || token.back() == '\t')) {
      token = token.first(token.size() - 1);
    }
    if (token.size() == 0 || token == "identity"_kj.asArray()) {
      // No transformation to undo; does not count toward the cap.
      continue;
    }
    if (encodings.size() == MAX_CONTENT_ENCODINGS) {
      return nullptr;
    }
    if (token == "gzip"_kj.asArray()) {
      encodings.add(StreamEncoding::GZIP);
    } else if (options.brotliEnabled && token == "br"_kj.asArray()) {
      encodings.add(StreamEncoding::BROTLI);
    } else {
      return nullptr;
    }
  }
  return encodings.releaseAsArray();
}

}  // namespace

kj::Array<StreamEncoding> getContentEncoding(IoContext& context,
    const kj::HttpHeaders& headers,
    Response::BodyEncoding bodyEncoding,
    ContentEncodingOptions options) {
  if (bodyEncoding == Response::BodyEncoding::MANUAL) {
    return nullptr;
  }
  KJ_IF_SOME(encodingStr, headers.get(context.getHeaderIds().contentEncoding)) {
    if (options.chainEnabled) {
      return parseContentEncodings(encodingStr, options);
    }
    // Without content_encoding_chain, only a header that is exactly "gzip" or "br" names a
    // coding; anything else, including a list, means the body passes through unchanged.
    if (encodingStr == "gzip") {
      return kj::arr(StreamEncoding::GZIP);
    } else if (options.brotliEnabled && encodingStr == "br") {
      return kj::arr(StreamEncoding::BROTLI);
    }
  }
  return nullptr;
}

}  // namespace workerd::api
