// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/blob.h>
#include <workerd/api/js-readable-stream.h>
#include <workerd/api/js-streams-bridge.h>
#include <workerd/api/js-writable-stream.h>
#include <workerd/api/streams/common.h>
#include <workerd/api/streams/standard.h>
#include <workerd/io/features.h>
#include <workerd/jsg/iterator.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/strong-bool.h>

#include <kj/common.h>
#include <kj/debug.h>

namespace workerd::api {

namespace {

// The exact error message produced when attempting to consume an already-consumed body. This
// text is user-visible: it matches the message historically produced by the
// Body mixin (see http.c++) and must not change.
constexpr kj::StringPtr kBodyUsedError =
    "Body has already been used. It can only be used once. Use tee() first if you need to "
    "read it twice."_kj;

bool getReadableStreamIsDisturbed(jsg::Lock& js, jsg::JsObject obj) {
  return webstreams::dispatchCall(js, "getReadableStreamIsDisturbed", obj).isTrue();
}

// The constructor stamps a V8-private brand on every TypeScript ReadableStream, including
// subclasses. Reading it executes no JS, so recognition also works during RPC deserialization.
// Private properties are not reflected, inherited, or serialized. Proxies do not convey the
// brand, matching the TypeScript private-field check.
bool isTypeScriptReadableStream(jsg::Lock& js, jsg::JsObject obj) {
  if (v8::Local<v8::Value>(obj)->IsProxy()) {
    return false;
  }
  return obj.getPrivate(js, "kReadableStreamBrand"_kj).isTrue();
}

bool getReadableStreamIsLocked(jsg::Lock& js, jsg::JsObject obj) {
  return webstreams::dispatchCall(js, "isReadableStreamLocked", obj).isTrue();
}

jsg::Promise<void> readableStreamCancel(
    jsg::Lock& js, jsg::JsObject obj, jsg::Optional<jsg::JsValue>& reason) {
  jsg::JsValue result =
      webstreams::dispatchCall(js, "readableStreamCancel", obj, reason.orDefault(js.undefined()));
  // The result must be a promise
  jsg::JsPromise promise = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(result));
  return js.toVoidPromise(promise);
}

void setReadableStreamPendingClosure(jsg::Lock& js, jsg::JsObject obj) {
  // The result is undefined/ignored
  auto res KJ_UNUSED = webstreams::dispatchCall(js, "setReadableStreamPendingClosure", obj);
}

jsg::Promise<void> getReadableStreamOnEof(jsg::Lock& js, jsg::JsObject obj) {
  jsg::JsValue result = webstreams::dispatchCall(js, "getReadableStreamOnEof", obj);
  // The result must be a promise
  jsg::JsPromise promise = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(result));
  return js.toVoidPromise(promise);
}

kj::Maybe<uint64_t> getReadableStreamExpectedLength(jsg::Lock& js, jsg::JsObject obj) {
  jsg::JsValue result = webstreams::dispatchCall(js, "getReadableStreamExpectedLength", obj);
  KJ_IF_SOME(bi, JSG_TRY_CAST(result, JsBigInt)) {
    KJ_IF_SOME(len, bi.tryToUint64(js)) {
      return len;
    }
  }
  return kj::none;
}

// Starts collecting the stream's bytes in JavaScript. Every body consumption of a TypeScript stream
// builds its result from them in C++, as the legacy implementation does from readAllBytes() and
// readAllText(). The promise resolves with a null-prototype record holding an ArrayBuffer, not
// with the ArrayBuffer itself: resolving a promise with an object looks up its then, which a
// patched Object.prototype.then would supply. Unwrap the record with consumedBuffer().
jsg::Promise<jsg::Value> consumeReadableStreamBuffer(
    jsg::Lock& js, jsg::JsObject obj, uint64_t limit) {
  jsg::JsValue result = webstreams::dispatchCall(
      js, "consumeReadableStreamAsArrayBufferRecord", obj, js.bigInt(limit));
  jsg::JsPromise promise = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(result));
  return js.toPromise(promise);
}

jsg::JsArrayBuffer consumedBuffer(jsg::Lock& js, jsg::Value& record) {
  // If it throws, it manifests as an internal error. That's intended.
  auto obj = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(jsg::JsValue(record.getHandle(js))));
  return KJ_REQUIRE_NONNULL(JSG_TRY_CAST_ARRAYBUFFER(obj.get(js, "buffer"_kj)));
}

// The bytes collectNativeSource() read, in the buffers it read them into.
struct CollectedNativeBytes {
  struct Part {
    kj::Array<kj::byte> buffer;
    size_t filled;
  };
  kj::Vector<Part> parts;
  size_t length = 0;

  void copyTo(kj::ArrayPtr<kj::byte> out) {
    size_t offset = 0;
    for (auto& part: parts) {
      out.slice(offset, offset + part.filled).copyFrom(part.buffer.first(part.filled));
      offset += part.filled;
    }
  }
};

// Large reads, as the legacy AllReader makes: a body declaring a length of up to
// kNativeCollectDeclaredReadSize takes one.
constexpr size_t kNativeCollectReadSize = 128 * 1024;
constexpr size_t kNativeCollectDeclaredReadSize = 512 * 1024;

// Collects every byte of a native source that a body consumption extracted
// (extractNativeSourceForCollection in webstreams/readable.ts), failing as the JavaScript
// collector would for the same stream. `bound` is the stream's declared expectedLength if
// `declared`, an exact total that the native conduit enforces (see #accountDelivery and
// closeFromSource in webstreams/native.ts); a breach fails with the conduit's error and, as
// there, leaves the source uncanceled. Otherwise it is the memory limit, whose breach
// collectChunks() reports and cancels the source with.
kj::Promise<CollectedNativeBytes> collectNativeSource(
    kj::Own<ReadableStreamSource> source, uint64_t bound, bool declared) {
  CollectedNativeBytes collected;
  size_t readSize = declared ? kNativeCollectDeclaredReadSize : kNativeCollectReadSize;
  while (true) {
    // Room for one byte more than the bound allows, so a breach shows without reading on.
    size_t size = kj::min(bound - collected.length + 1, readSize);
    auto buffer = kj::heapArray<kj::byte>(size);
    size_t amount = co_await source->tryRead(buffer.begin(), size, size);
    if (amount == 0) break;
    if (collected.length + amount > bound) {
      JSG_REQUIRE(!declared, RangeError,
          "native source delivered more bytes than its declared expectedLength");
      auto error = JSG_KJ_EXCEPTION(FAILED, TypeError, "Memory limit exceeded before EOF.");
      source->cancel(error.clone());
      kj::throwFatalException(kj::mv(error));
    }
    collected.length += amount;
    collected.parts.add(CollectedNativeBytes::Part{kj::mv(buffer), amount});
    // A read returns fewer than its minimum only at EOF.
    if (amount < size) break;
  }
  JSG_REQUIRE(!declared || collected.length == bound, RangeError,
      "native source closed before producing its declared expectedLength");
  co_return kj::mv(collected);
}

// The native source of a native-backed stream that a body consumption can collect in C++,
// extracted from the stream, with the bound to collect it under; kj::none, leaving the stream
// untouched, when the JavaScript collector must consume it. See
// extractNativeSourceForCollection in webstreams/readable.ts.
struct NativeCollection {
  kj::Own<ReadableStreamSource> source;
  uint64_t bound;
  bool declared;
  // The stream's onEof subscription, resolved once the source reaches EOF, before the
  // consumption resolves, as the conduit resolves it.
  kj::Maybe<jsg::JsRef<jsg::JsFunction>> onEof;

  kj::Promise<CollectedNativeBytes> collect() {
    return collectNativeSource(kj::mv(source), bound, declared);
  }

  kj::Maybe<kj::ArrayPtr<const kj::byte>> tryGetBufferedBody() {
    KJ_IF_SOME(bytes, source->tryGetBufferedBody()) {
      // Let the collector handle limit and declared-length failures, including cancellation.
      if (declared ? bytes.size() == bound : bytes.size() <= bound) return bytes;
    }
    return kj::none;
  }

  static void signalEof(jsg::Lock& js, kj::Maybe<jsg::JsRef<jsg::JsFunction>>& onEof) {
    KJ_IF_SOME(resolve, onEof) {
      resolve.getHandle(js).call(js, js.undefined());
    }
  }
};

kj::Maybe<NativeCollection> tryExtractNativeSourceForCollection(
    jsg::Lock& js, jsg::JsObject obj, uint64_t limit) {
  // Only native-backed streams carry the private extraction slot; collecting needs the
  // IoContext that the native source's reads belong to.
  if (!IoContext::hasCurrent() || !obj.hasPrivate(js, "kExtractNativeSource"_kj)) {
    return kj::none;
  }
  auto result =
      webstreams::dispatchCall(js, "extractNativeSourceForCollection", obj, js.bigInt(limit));
  KJ_IF_SOME(record, JSG_TRY_CAST_OBJECT(result)) {
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto source = KJ_ASSERT_NONNULL(handler.tryUnwrap(js, record.get(js, "source"_kj)),
        "extractNativeSourceForCollection() did not return a ReadableStreamNativeSource");
    auto bound = KJ_ASSERT_NONNULL(
        KJ_ASSERT_NONNULL(record.get(js, "bound"_kj).tryCast<jsg::JsNumber>()).value(js));
    return NativeCollection{
      .source = source->releaseForPump(js),
      .bound = static_cast<uint64_t>(bound),
      .declared = record.get(js, "declared"_kj).isTrue(),
      .onEof =
          record.get(js, "onEof"_kj).tryCast<jsg::JsFunction>().map([&](jsg::JsFunction resolve) {
      return resolve.addRef(js);
    }),
    };
  }
  return kj::none;
}

// Calls `func` with the stream's bytes in an ArrayBuffer once they are all collected: in C++
// from a native source the stream hands over, and otherwise by the JavaScript collector.
template <typename Func>
auto consumeReadableStreamArrayBuffer(jsg::Lock& js, jsg::JsObject obj, uint64_t limit, Func func) {
  KJ_IF_SOME(collection, tryExtractNativeSourceForCollection(js, obj, limit)) {
    KJ_IF_SOME(bytes, collection.tryGetBufferedBody()) {
      auto buffer = jsg::JsArrayBuffer::create(js, bytes);
      NativeCollection::signalEof(js, collection.onEof);
      return js.resolvedPromise(func(js, buffer));
    }
    // The source may be fed by JavaScript in this isolate, so collecting it holds no pending
    // event; see awaitIoWithoutPendingEvent(). The legacy readAllBytes() waits the same way.
    return IoContext::current().awaitIoWithoutPendingEvent(js, collection.collect(),
        [func = kj::mv(func), onEof = kj::mv(collection.onEof)](
            jsg::Lock& js, CollectedNativeBytes collected) mutable {
      NativeCollection::signalEof(js, onEof);
      auto buffer = jsg::JsArrayBuffer::create(js, collected.length);
      collected.copyTo(buffer.asArrayPtr());
      return func(js, buffer);
    });
  }
  return consumeReadableStreamBuffer(js, obj, limit)
      .then(js, [func = kj::mv(func)](jsg::Lock& js, jsg::Value record) mutable {
    return func(js, consumedBuffer(js, record));
  });
}

// The text of a body's bytes, as the legacy readAllText() builds it: under the
// strip_bom_in_read_all_text compatibility flag, less a leading UTF-8 byte order mark. See
// JsReadableStream::text().
kj::String consumedText(jsg::Lock& js, kj::ArrayPtr<const kj::byte> bytes) {
  KJ_IF_SOME(flags, FeatureFlags::tryGet(js)) {
    if (flags.getStripBomInReadAllText() && hasUtf8Bom(bytes)) {
      bytes = bytes.slice(UTF8_BOM_SIZE);
    }
  }
  return kj::heapString(bytes.asChars());
}

jsg::Promise<jsg::JsRef<jsg::JsArrayBuffer>> getReadableStreamArrayBuffer(
    jsg::Lock& js, jsg::JsObject obj, uint64_t limit) {
  return consumeReadableStreamArrayBuffer(
      js, obj, limit, [](jsg::Lock& js, jsg::JsArrayBuffer buffer) { return buffer.addRef(js); });
}

jsg::Promise<jsg::JsRef<jsg::JsUint8Array>> getReadableStreamBytes(
    jsg::Lock& js, jsg::JsObject obj, uint64_t limit) {
  return consumeReadableStreamArrayBuffer(
      js, obj, limit, [](jsg::Lock& js, jsg::JsArrayBuffer buffer) {
    return jsg::JsUint8Array::create(js, buffer).addRef(js);
  });
}

jsg::Promise<kj::String> getReadableStreamText(jsg::Lock& js, jsg::JsObject obj, uint64_t limit) {
  // Collects bytes rather than decoded text, matching the legacy readAllText(): see
  // JsReadableStream::text(). Bytes collected in C++ never become an ArrayBuffer.
  KJ_IF_SOME(collection, tryExtractNativeSourceForCollection(js, obj, limit)) {
    KJ_IF_SOME(bytes, collection.tryGetBufferedBody()) {
      auto text = consumedText(js, bytes);
      NativeCollection::signalEof(js, collection.onEof);
      return js.resolvedPromise(kj::mv(text));
    }
    // As in consumeReadableStreamArrayBuffer(), collecting holds no pending event.
    return IoContext::current().awaitIoWithoutPendingEvent(js, collection.collect(),
        [onEof = kj::mv(collection.onEof)](jsg::Lock& js, CollectedNativeBytes collected) mutable {
      NativeCollection::signalEof(js, onEof);
      if (collected.parts.size() == 1) {
        auto& part = collected.parts[0];
        return consumedText(js, part.buffer.first(part.filled));
      }
      auto bytes = kj::heapArray<kj::byte>(collected.length);
      collected.copyTo(bytes);
      return consumedText(js, bytes);
    });
  }
  return consumeReadableStreamBuffer(js, obj, limit).then(js, [](jsg::Lock& js, jsg::Value record) {
    return consumedText(js, consumedBuffer(js, record).asArrayPtr());
  });
}

jsg::Promise<jsg::JsRef<jsg::JsValue>> getReadableStreamJson(
    jsg::Lock& js, jsg::JsObject obj, uint64_t limit) {
  // Parses text(), as the legacy arm parses readAllText() and Body::json() parses text().
  return getReadableStreamText(js, obj, limit).then(js, [](jsg::Lock& js, kj::String text) {
    auto parsed = js.parseJson(text);
    return jsg::JsValue(parsed.getHandle(js)).addRef(js);
  });
}

jsg::Promise<jsg::Ref<Blob>> getReadableStreamBlob(
    jsg::Lock& js, jsg::JsObject obj, uint64_t limit, kj::String contentType) {
  return consumeReadableStreamArrayBuffer(js, obj, limit,
      [contentType = kj::mv(contentType)](jsg::Lock& js, jsg::JsArrayBuffer buffer) mutable {
    return js.alloc<Blob>(js, jsg::JsBufferSource(buffer), kj::mv(contentType));
  });
}

// Adapts a ReadableStreamSource into a kj::AsyncInputStream so that it can feed
// kj::newTee() -- the generic tee fallback for sources without an optimized tryTee().
class TeeInputAdapter final: public kj::AsyncInputStream {
 public:
  TeeInputAdapter(kj::Own<ReadableStreamSource> inner): inner(kj::mv(inner)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return inner->tryRead(buffer, minBytes, maxBytes);
  }

  kj::Maybe<uint64_t> tryGetLength() override {
    return inner->tryGetLength(StreamEncoding::IDENTITY);
  }

 private:
  kj::Own<ReadableStreamSource> inner;
};

// Adapts a kj::newTee() branch back into a ReadableStreamSource so that a branch
// ReadableStreamNativeSource can own it.
class TeeBranchSource final: public ReadableStreamSource {
 public:
  TeeBranchSource(kj::Own<kj::AsyncInputStream> inner): inner(kj::mv(inner)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return inner->tryRead(buffer, minBytes, maxBytes);
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    // kj::newTee's branches serve already-buffered data synchronously.
    return inner->tryReadSync(buffer, minBytes);
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return inner->tryGetLength();
    }
    return kj::none;
  }

  void cancel(kj::Exception reason) override {
    // Nothing to do here: dropping the branch is the real cancellation (kj::newTee
    // releases the upstream once every branch is gone), and the owning
    // ReadableStreamNativeSource drops us right after this call. This matches the legacy
    // internal controller's tee branches, whose cancel() is likewise a no-op.
  }

 private:
  kj::Own<kj::AsyncInputStream> inner;
};

// An always-EOF ReadableStreamSource, used when pumping a native-backed stream whose
// source already completed (extraction of closed streams is legal per the contract; the
// pump simply finishes).
class NullSource final: public ReadableStreamSource {
 public:
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return static_cast<size_t>(0);
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    // Always at EOF, which is a valid synchronous answer.
    return static_cast<size_t>(0);
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    return static_cast<uint64_t>(0);
  }

  void cancel(kj::Exception reason) override {
    // Nothing to do here.
  }
};

// Serves the given prefix bytes, then delegates to the inner source. Used for the rare
// pump-with-stashed-bytes case (a tee-seeded branch extracted before being read).
class PrefixedSource final: public ReadableStreamSource {
 public:
  PrefixedSource(kj::Array<kj::byte> prefix, kj::Own<ReadableStreamSource> inner)
      : maybePrefix(kj::mv(prefix)),
        inner(kj::mv(inner)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto dest = kj::arrayPtr(static_cast<kj::byte*>(buffer), maxBytes);
    KJ_IF_SOME(prefix, maybePrefix) {
      if (prefix.view != nullptr) {
        size_t amount = kj::min(dest.size(), prefix.view.size());
        // Because the AI review agent likes to flag this, the dest.write(...)
        // will advance the internal pointer of dest by amount, so the tryRead
        // below picks up at the right place and does not overwrite the prefix
        // bytes.
        dest.write(prefix.view.first(amount));
        prefix.view = prefix.view.slice(amount);
        if (prefix.view == nullptr) {
          // We have fully consumed the prefix. Clear it out.
          maybePrefix = kj::none;
        }
        if (amount >= minBytes) {
          co_return amount;
        }
        minBytes -= amount;
        maxBytes -= amount;
        size_t n = co_await inner->tryRead(dest.begin(), minBytes, maxBytes);
        co_return amount + n;
      } else {
        maybePrefix = kj::none;
      }
    }
    co_return co_await inner->tryRead(buffer, minBytes, maxBytes);
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    KJ_REQUIRE(minBytes <= buffer.size());
    KJ_IF_SOME(prefix, maybePrefix) {
      if (prefix.view != nullptr) {
        size_t amount = kj::min(buffer.size(), prefix.view.size());
        if (amount >= minBytes) {
          // The prefix alone satisfies the read: serve it synchronously. (buffer is a
          // by-value view; write() advancing it does not affect the caller.)
          buffer.write(prefix.view.first(amount));
          prefix.view = prefix.view.slice(amount);
          if (prefix.view == nullptr) {
            maybePrefix = kj::none;
          }
          return amount;
        }
        // The prefix alone cannot satisfy minBytes, so the remainder must come from the
        // inner source. Probe the inner source into the tail of the buffer FIRST: a
        // declined synchronous read must have no side effects, so the prefix may only be
        // consumed once the combined read is known to complete. Note that amount <
        // minBytes <= buffer.size() implies amount == prefix.view.size(), so completing
        // consumes the entire prefix.
        KJ_IF_SOME(n, inner->tryReadSync(buffer.slice(amount, buffer.size()), minBytes - amount)) {
          buffer.write(prefix.view.first(amount));
          maybePrefix = kj::none;
          return amount + n;
        }
        return kj::none;
      }
      // An empty prefix behaves identically to no prefix. Leave the normalization to the
      // asynchronous paths: a declined synchronous read must have no side effects.
    }
    return inner->tryReadSync(buffer, minBytes);
  }

  kj::Promise<DeferredProxy<void>> pumpTo(kj::Ptr<WritableStreamSink> output, bool end) override {
    // Write the (kj-heap) prefix bytes in the pre-proxy phase, then delegate to the inner
    // source's own pump so its deferred-proxy classification passes through: once the
    // inner pump's outer promise resolves, this pump enters deferred proxying itself and
    // rides the inner proxy task.
    KJ_IF_SOME(prefix, maybePrefix) {
      if (prefix.view != nullptr) {
        co_await output->write(prefix.view);
      }
      maybePrefix = kj::none;
    }
    auto deferred = co_await inner->pumpTo(kj::mv(output), end);
    KJ_CO_MAGIC BEGIN_DEFERRED_PROXYING;
    co_await deferred.proxyTask;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      KJ_IF_SOME(length, inner->tryGetLength(encoding)) {
        size_t prefixSize = 0;
        KJ_IF_SOME(prefix, maybePrefix) {
          prefixSize = prefix.view.size();
        }
        return length + prefixSize;
      }
    }
    return kj::none;
  }

  void cancel(kj::Exception reason) override {
    maybePrefix = kj::none;
    inner->cancel(kj::mv(reason));
  }

 private:
  struct Prefix {
    kj::Array<kj::byte> owned;
    kj::ArrayPtr<const kj::byte> view;
    Prefix(kj::Array<kj::byte> owned): owned(kj::mv(owned)), view(this->owned.asPtr()) {}
  };
  kj::Maybe<Prefix> maybePrefix;
  kj::Own<ReadableStreamSource> inner;
};

// The tee input for a source teed while a read was in flight on it. Waits for that read to
// finish, then serves the bytes read so far (the stash, then the in-flight read's bytes)
// ahead of the source, so nothing reaches the source before its in-flight read is done.
//
// `length` is the total this source will produce (stash, in-flight read, and the rest of
// the source), if known when teed. kj::newTee() samples tryGetLength() once, at
// construction, so it must be known up front rather than after the handoff.
class InFlightTeeSource final: public ReadableStreamSource {
 public:
  InFlightTeeSource(kj::Array<kj::byte> stash,
      kj::Promise<NativeSourceInFlightRead> inFlight,
      kj::Maybe<uint64_t> length)
      : length(length) {
    ready = inFlight
                .then([this, stash = kj::mv(stash)](NativeSourceInFlightRead read) mutable {
      kj::Own<ReadableStreamSource> source;
      KJ_IF_SOME(s, read.source) {
        source = kj::mv(s);
      } else {
        // The in-flight read reached EOF.
        source = kj::heap<NullSource>();
      }
      if (stash.size() + read.bytes.size() > 0) {
        auto prefix = kj::heapArray<kj::byte>(stash.size() + read.bytes.size());
        prefix.first(stash.size()).copyFrom(stash);
        prefix.slice(stash.size()).copyFrom(read.bytes);
        source = kj::heap<PrefixedSource>(kj::mv(prefix), kj::mv(source));
      }
      inner = kj::mv(source);
    }).fork();
  }

  // `ready`'s continuation captures `this`.
  KJ_DISALLOW_COPY_AND_MOVE(InFlightTeeSource);

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    co_await ready.addBranch();
    co_return co_await KJ_ASSERT_NONNULL(inner)->tryRead(buffer, minBytes, maxBytes);
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    KJ_IF_SOME(source, inner) {
      return source->tryReadSync(buffer, minBytes);
    }
    return kj::none;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    KJ_IF_SOME(source, inner) {
      return source->tryGetLength(encoding);
    }
    if (encoding == StreamEncoding::IDENTITY) {
      return length;
    }
    return kj::none;
  }

  void cancel(kj::Exception reason) override {
    KJ_IF_SOME(source, inner) {
      source->cancel(kj::mv(reason));
    }
  }

 private:
  kj::Maybe<uint64_t> length;
  kj::Maybe<kj::Own<ReadableStreamSource>> inner;
  kj::ForkedPromise<void> ready = nullptr;
};

// Pumps an extracted native source into the sink. Shares the legacy internal controller's pump
// (see pumpOwnedSourceToSink()): the sink and source stay alive through both deferred-proxy
// phases; dropping the pump cancels the source; a pump failure, or the sink disconnecting first,
// aborts the sink and cancels the source.
kj::Promise<DeferredProxy<void>> pumpExtractedSource(
    kj::Own<ReadableStreamSource> source, kj::Own<WritableStreamSink> sink, bool end) {
  return pumpOwnedSourceToSink(kj::mv(source), kj::mv(sink), end);
}

// The reason a queued pump gives its source, with spec_compliant_streams, when the destination
// goes away: the pump is dropped before it settles, or the sink fails with a plain disconnect
// (see isPlainDisconnect()). When a client disconnects, the drop, the sink's disconnect watch and
// a failed write race to cancel the source, so all three report it this way, whichever comes
// first. A sink failure that carries a JavaScript error, such as an RPC peer's cancel reason,
// gives the source that error instead. Without the flag, the pump reports it as the C++ streams
// do; see DisconnectReporting.
kj::Exception destinationDisconnected() {
  return JSG_KJ_EXCEPTION(
      DISCONNECTED, DOMAbortError, "The stream's destination was disconnected.");
}

// Whether `exception` says only that the destination went away: a DISCONNECTED failure that
// carries no JavaScript error, either tunneled or serialized as a cancel reason.
bool isPlainDisconnect(const kj::Exception& exception) {
  return exception.getType() == kj::Exception::Type::DISCONNECTED &&
      !jsg::isTunneledException(exception.getDescription()) &&
      exception.getDetail(jsg::TUNNELED_EXCEPTION_DETAIL_ID) == kj::none &&
      exception.getDetail(SERIALIZED_CANCEL_REASON_DETAIL_ID) == kj::none;
}

// What the writer of a C++ IdentityTransformStream sees once a KJ pump of its readable has been
// dropped, or stopped by its destination's disconnect while it waited for a read. JavaScript sees
// this plain disconnect as "Network connection lost.".
kj::Exception readerCanceled() {
  return KJ_EXCEPTION(DISCONNECTED, "reader canceled");
}

// How a queued pump reports to its source that the destination went away.
enum class DisconnectReporting {
  // With spec_compliant_streams: destinationDisconnected().
  SPEC,
  // Without it, for a JavaScript source, as the C++ streams' pump of a JavaScript stream does: the
  // source is canceled with the sink's exception, which for a plain disconnect JavaScript sees as
  // "Network connection lost.", or with undefined when the pump is dropped.
  CPP_JS_SOURCE,
  // Without it, for a stream C++ implements as an internal one, such as an
  // IdentityTransformStream's readable: C++ pumps it through KJ. A pump dropped or stopped by the
  // sink's disconnect drops its read, and the writer sees readerCanceled(), so the source is
  // canceled with that. A write the sink fails cancels it with the sink's exception, as for a
  // JavaScript source.
  CPP_INTERNAL_SOURCE,
};

// Whether the worker has spec_compliant_streams. Where the lock has no flags, as in some unit
// tests, it counts as not having it, as it does for the TypeScript streams.
bool isTypeScriptStreamsSpecCompliant(jsg::Lock& js) {
  KJ_IF_SOME(flags, FeatureFlags::tryGet(js)) {
    return flags.getSpecCompliantStreams();
  }
  return false;
}

// The reason to cancel the source with, in place of the sink's `exception`, when a write or end()
// of the sink fails with it; kj::none to cancel with the exception.
kj::Maybe<kj::Exception> sinkFailureReplacement(
    DisconnectReporting reporting, const kj::Exception& exception) {
  switch (reporting) {
    case DisconnectReporting::SPEC:
      if (isPlainDisconnect(exception)) return destinationDisconnected();
      return kj::none;
    case DisconnectReporting::CPP_JS_SOURCE:
    case DisconnectReporting::CPP_INTERNAL_SOURCE:
      return kj::none;
  }
  KJ_UNREACHABLE;
}

// The reason to cancel the source with when the sink reports `exception` through its disconnect
// watch, while the pump waits for a read.
kj::Exception sinkDisconnectCancelReason(DisconnectReporting reporting, kj::Exception exception) {
  if (reporting == DisconnectReporting::CPP_INTERNAL_SOURCE) return readerCanceled();
  KJ_IF_SOME(replacement, sinkFailureReplacement(reporting, exception)) {
    return kj::mv(replacement);
  }
  return kj::mv(exception);
}

// The reason to cancel the source of a dropped pump with, or kj::none for undefined.
kj::Maybe<kj::Exception> droppedPumpCancelReason(DisconnectReporting reporting) {
  switch (reporting) {
    case DisconnectReporting::SPEC:
      return destinationDisconnected();
    case DisconnectReporting::CPP_JS_SOURCE:
      return kj::none;
    case DisconnectReporting::CPP_INTERNAL_SOURCE:
      return readerCanceled();
  }
  KJ_UNREACHABLE;
}

// Writes one drained batch to the sink and, when this is the final batch, ends it.
kj::Promise<void> queuedWriteStep(
    kj::Ptr<WritableStreamSink> sink, kj::Array<kj::Array<const kj::byte>> pieces, EndStream end) {
  if (pieces.size() > 0) {
    auto ptrs = KJ_MAP(piece, pieces) -> kj::ArrayPtr<const kj::byte> { return piece.asPtr(); };
    co_await sink->write(ptrs.asPtr());
  }
  if (end) {
    co_await sink->end();
  }
}

struct QueuedPumpState {
  QueuedPumpState(jsg::JsRef<jsg::JsObject> reader,
      IoOwn<WritableStreamSink> sink,
      DisconnectReporting reporting)
      : reader(kj::mv(reader)),
        sink(kj::mv(sink)),
        reporting(reporting) {}

  jsg::JsRef<jsg::JsObject> reader;
  IoOwn<WritableStreamSink> sink;
  // Chosen when the pump is set up, since the KJ-side continuations that report a destination
  // that went away hold no isolate lock to read the flag with.
  DisconnectReporting reporting;
  // Set when a sink operation fails. The loop then cancels the reader, waits for the cancel to
  // settle and resolves, and the pump fails with this exception; see awaitQueuedPump(). The C++
  // streams' pump does the same, as does pipeTo() when its destination errors. Rejecting the loop
  // with the exception instead would convert it to JavaScript and back, and awaiting the loop
  // would log it as an uncaught exception. Set from within the operation's promise, through a weak
  // reference to the state; see queuedPumpStep().
  kj::Maybe<kj::Exception> sinkException;
  // Set along with sinkException if sinkFailureReplacement() gives a reason in place of the sink's
  // exception: the loop cancels the reader with it.
  kj::Maybe<kj::Exception> sinkFailureCancelReason;
  // Wraps each sink operation so that dropping the pump can cancel the one in flight. Declared
  // after `sink` so that it is destroyed first.
  kj::Canceler writeCanceler;
  // Cancels the reader if the sink disconnects while the pump is running; see
  // pumpQueuedTsStream(). Declared after `sink` so that it is destroyed first.
  kj::Maybe<IoOwn<kj::Promise<void>>> sinkDisconnectWatch;
  // Set once the pump is dropped; see awaitQueuedPump(). The loop then winds down without
  // touching the sink again.
  bool dropped = false;
};

// Cancels `reader` (a ReadableStreamDrainingReader) with `exception` as the reason, from outside
// any JS-lock scope: the work is queued on the IoContext, which may already be gone, in which case
// there is nothing left to cancel.
void cancelReaderFromKj(
    IoContext::WeakRef& weakContext, jsg::JsRef<jsg::JsObject> reader, kj::Exception exception) {
  weakContext.runIfAlive([&](IoContext& context) {
    context.addTask(context.run(
        [reader = kj::mv(reader), exception = kj::mv(exception)](Worker::Lock& lock) mutable {
      jsg::Lock& js = lock;
      auto reason = exceptionToCancelReason(js, kj::mv(exception));
      auto result = webstreams::invokeMethod(js, reader.getHandle(js), "cancel"_kj, reason);
      KJ_IF_SOME(promise, JSG_TRY_CAST_PROMISE(result)) {
        promise.markAsHandled(js);
      }
    }));
  });
}

// Called from awaitQueuedPump()'s frame teardown when the pump is dropped before settling. Like
// the legacy implementation's cancelSourceOfDroppedPump(), the cancel runs in a waitUntil task,
// which keeps the IoContext alive until the source's cancel algorithm has run; nothing waits for
// plain tasks once the request is done. If the IoContext is gone or being destroyed, or no
// incoming request is left to run the task, the source is left alone. The reason is `exception`,
// or undefined for kj::none.
//
// Cancellation here is best-effort cleanup. It rejects if the source errored the stream before
// the drop, and that must not surface as a failed waitUntil task.
void cancelReaderOfDroppedPump(IoContext::WeakRef& weakContext,
    jsg::JsRef<jsg::JsObject> reader,
    kj::Maybe<kj::Exception> exception) {
  weakContext.runIfAlive([&](IoContext& context) {
    if (!context.hasCurrentIncomingRequest()) return;
    context.addWaitUntil(context
                             .run([reader = kj::mv(reader), exception = kj::mv(exception)](
                                      Worker::Lock& lock) mutable -> kj::Promise<void> {
      jsg::Lock& js = lock;
      auto reason =
          exception.map([&](kj::Exception& e) {
        return exceptionToCancelReason(js, kj::mv(e));
      }).orDefault(js.undefined());
      auto result = webstreams::invokeMethod(js, reader.getHandle(js), "cancel"_kj, reason);
      KJ_IF_SOME(promise, JSG_TRY_CAST_PROMISE(result)) {
        return IoContext::current().awaitJs(js, js.toVoidPromise(promise));
      }
      return kj::READY_NOW;
    }).catch_([](kj::Exception&&) {}));
  });
}

// Awaits the queued pump's JS loop. Dropping the returned promise before the loop settles (for
// example, because the client disconnected and the HTTP layer dropped the response body) cancels
// the sink operation in flight, stops the loop from writing to or ending the sink, and cancels the
// reader with droppedPumpCancelReason(), so that the source's cancel algorithm runs and it stops
// producing data. Dropping the promise alone would do none of this: the JS loop, which owns the
// pump state, would stay parked on its pending read, or go on writing to a sink nothing consumes.
//
// `reader` is the state's reader, passed separately because taking a reference to it requires the
// isolate lock, which the frame teardown does not hold.
kj::Promise<void> awaitQueuedPump(IoContext& context,
    kj::Promise<void> loop,
    kj::Rc<QueuedPumpState> state,
    jsg::JsRef<jsg::JsObject> reader) {
  auto invocation = KJ_CO_MAGIC kj::CURRENT_INVOCATION;
  auto weakContext = context.getWeakRef();
  KJ_DEFER(if (invocation.isCanceling()) {
    state->dropped = true;
    state->writeCanceler.cancel(KJ_EXCEPTION(DISCONNECTED, "The pump was canceled."));
    cancelReaderOfDroppedPump(
        *weakContext, kj::mv(reader), droppedPumpCancelReason(state->reporting));
  });
  co_await loop;
  KJ_IF_SOME(exception, state->sinkException) {
    kj::throwException(kj::mv(exception));
  }
}

// One iteration of the queued-backend pump: collect everything the draining reader has
// buffered (one isolate-lock trip per batch), copy it to KJ-owned memory, perform a
// vectored write, and recurse until done. All JS state (the reader) travels through the
// jsg promise chain.
jsg::Promise<void> queuedPumpStep(jsg::Lock& js, kj::Rc<QueuedPumpState> state, EndStream end) {
  auto& context = IoContext::current();
  auto readResult = webstreams::invokeMethod(js, state->reader.getHandle(js), "read"_kj);
  auto readPromise = JSG_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(readResult), TypeError,
      "ReadableStreamDrainingReader.read() did not return a promise.");
  return js.toPromise(readPromise)
      .then(js,
          context.addFunctor([state = kj::mv(state), end](jsg::Lock& js, IoContext& context,
                                 jsg::Value value) mutable -> jsg::Promise<void> {
    if (state->dropped) {
      return js.resolvedPromise();
    }
    auto result = JSG_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(jsg::JsValue(value.getHandle(js))),
        TypeError, "ReadableStreamDrainingReader.read() promise did not resolve to an object.");
    bool done = result.get(js, "done"_kj).isTrue();
    auto chunks = JSG_REQUIRE_NONNULL(JSG_TRY_CAST(result.get(js, "chunks"_kj), JsArray), TypeError,
        "ReadableStreamDrainingReader.read() promise did not resolve to an object "
        "with a chunks array.");

    // ArrayBuffer/ArrayBufferView chunks are written as their bytes, and strings as their
    // UTF-8 encoding (lone surrogates replaced with U+FFFD), as the legacy pump's
    // valueToBytes() writes them. Everything else rejects. JS body consumption (text() and
    // the like) rejects strings in both implementations; only pumps encode them.
    auto pieces = kj::Vector<kj::Array<const kj::byte>>(chunks.size());
    for (uint32_t i = 0; i < chunks.size(); i++) {
      auto chunk = chunks.get(js, i);
      KJ_IF_SOME(view, JSG_TRY_CAST(chunk, JsArrayBufferView)) {
        pieces.add(jsg::JsBufferSource(view).copy());
      } else KJ_IF_SOME(buffer, JSG_TRY_CAST_ARRAYBUFFER(chunk)) {
        pieces.add(jsg::JsBufferSource(buffer).copy());
      } else KJ_IF_SOME(str, chunk.tryCast<jsg::JsString>()) {
        pieces.add(webstreams::stringToBytes(str.toUSVString(js)));
      } else {
        JSG_FAIL_REQUIRE(TypeError, "This ReadableStream did not return bytes.");
      }
    }

    // The continuation refers to the state weakly. A strong reference could make it the state's
    // last owner and so destroy the canceler from within a promise the canceler wraps.
    auto writeStep = state->writeCanceler.wrap(
        queuedWriteStep(state->sink->getPtr(), pieces.releaseAsArray(), done ? end : EndStream::NO)
            .catch_(
                [weakState = state.downgrade()](kj::Exception&& exception) -> kj::Promise<void> {
      KJ_IF_SOME(s, weakState.tryGet()) {
        s.sinkException = exception.clone();
        s.sinkFailureCancelReason = sinkFailureReplacement(s.reporting, exception);
      }
      return kj::mv(exception);
    }));
    // The sink may be consumed by JavaScript in this isolate, such as HTMLRewriter's handlers, so
    // the write holds no pending event; see awaitIoWithoutPendingEvent(). The legacy pump writes
    // the same way.
    return context.awaitIoWithoutPendingEvent(js, kj::mv(writeStep),
        context.addFunctor([state = kj::mv(state), end, done](jsg::Lock& js, IoContext&) mutable {
      return done || state->dropped ? js.resolvedPromise() : queuedPumpStep(js, kj::mv(state), end);
    }));
  }));
}

// Pumps a queued-backed (JS underlying source) TypeScript stream into the sink by
// driving the internal ReadableStreamDrainingReader. Isolate-bound (the JS conduit is in
// the data path), so the deferred-proxy phase is a no-op. Dropping the pump before it settles
// cancels the source; see awaitQueuedPump(). `reporting` says what the source is canceled with
// when the destination goes away.
kj::Promise<DeferredProxy<void>> pumpQueuedTsStream(jsg::Lock& js,
    IoContext& context,
    jsg::JsObject reader,
    kj::Own<WritableStreamSink> sink,
    EndStream end,
    DisconnectReporting reporting) {

  auto state =
      kj::rc<QueuedPumpState>(reader.addRef(js), context.addObject(kj::mv(sink)), reporting);

  // Should the sink report that its writes can no longer succeed (for example, the peer of an
  // RPC-transferred stream canceled it), cancel the reader with sinkDisconnectCancelReason() rather
  // than waiting for the source to produce data whose write would fail. The pending read then
  // settles as done and the loop winds down; its final end() is best-effort against a destination
  // that is already gone. The watch is owned by the pump state so that it ends with the pump, and
  // it reaches the IoContext through a weak reference because it fires outside any JS-lock scope.
  state->sinkDisconnectWatch = context.addObject(kj::heap<kj::Promise<void>>(
      state->sink->whenWriteDisconnected()
          .then([](kj::Exception&& exception) { return kj::mv(exception); },
              [](kj::Exception&& exception) { return kj::mv(exception); })
          .then([weakContext = context.getWeakRef(), weakState = state.downgrade(),
                    reader = reader.addRef(js), reporting](kj::Exception exception) mutable {
    KJ_IF_SOME(s, weakState.tryGet()) {
      // A dropped pump cancels the reader itself.
      if (s.dropped) return;
    }
    cancelReaderFromKj(
        *weakContext, kj::mv(reader), sinkDisconnectCancelReason(reporting, kj::mv(exception)));
  }).eagerlyEvaluate(nullptr)));

  // cpp-compat (BR-4): without spec_compliant_streams, the first read waits for a later turn of
  // the event loop, as the C++ streams' pump of a JavaScript stream makes its reads through
  // IoContext::run(). This decides what the receiver of a stream sent over RPC within the process
  // sees when the source fails at once. A pump that fails at once drops its sink while the RPC
  // stream is still probing for a shorter path, which cancels the receiver's read ('Network
  // connection lost.'). One that fails a turn later ends the stream without end(), as C++'s does
  // ('ReadableStream received over RPC disconnected prematurely.').
  auto first = isTypeScriptStreamsSpecCompliant(js)
      ? queuedPumpStep(js, state.addRef(), end)
      : context.awaitIoWithoutPendingEvent(js, kj::evalLater([]() {}),
            context.addFunctor([state = state.addRef(), end](jsg::Lock& js, IoContext&) mutable {
    return state->dropped ? js.resolvedPromise() : queuedPumpStep(js, kj::mv(state), end);
  }));
  // The error handler returns a promise, so that the loop can wait for the cancel of the reader to
  // settle, which catch_() does not allow.
  auto loop = kj::mv(first).then(js, [](jsg::Lock& js) { return js.resolvedPromise(); },
      context.addFunctor([state = state.addRef()](jsg::Lock& js, IoContext&,
                             jsg::Value exception) mutable -> jsg::Promise<void> {
    if (state->dropped) {
      // Nothing awaits the result any more, and the drop cancels the reader itself.
      return js.resolvedPromise();
    }
    // The pump failed: abort the sink, cancel the reader, then propagate the failure.
    auto reason = jsg::JsValue(exception.getHandle(js));
    auto kjException = js.exceptionToKj(reason);
    if (state->dropped) return js.resolvedPromise();

    auto cancelReason = reason;
    KJ_IF_SOME(sinkException, state->sinkException) {
      // The sink has already failed, so there is nothing to abort. The cancel gets the sink's own
      // exception rather than `reason`, which has been through JavaScript and lost its details,
      // such as the reason the far end of an RPC-transferred stream canceled with.
      KJ_IF_SOME(replacement, state->sinkFailureCancelReason) {
        cancelReason = exceptionToCancelReason(js, replacement.clone());
      } else {
        cancelReason = exceptionToCancelReason(js, sinkException.clone());
      }
    } else {
      state->sink->abort(kj::mv(kjException));
    }
    auto cancelResult =
        webstreams::invokeMethod(js, state->reader.getHandle(js), "cancel"_kj, cancelReason);
    auto maybeCancelPromise = JSG_TRY_CAST_PROMISE(cancelResult);
    if (state->sinkException != kj::none) {
      // The pump fails with the sink's exception once the cancel settles, or with the cancel's
      // rejection; see QueuedPumpState::sinkException.
      KJ_IF_SOME(promise, maybeCancelPromise) {
        return js.toVoidPromise(promise);
      }
      return js.resolvedPromise();
    }
    KJ_IF_SOME(promise, maybeCancelPromise) {
      promise.markAsHandled(js);
    }
    js.throwException(kj::mv(exception));
  }));
  return addNoopDeferredProxy(awaitQueuedPump(
      context, context.awaitJs(js, kj::mv(loop)), kj::mv(state), reader.addRef(js)));
}
}  // namespace

// The -Wdangling-field warnings below are false positives. view captures the heap buffer pointer
// managed by data, not the address of the data parameter itself. Moving data into owned transfers
// ownership of that heap buffer without changing its address, so view remains valid.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdangling-field"
JsReadableStream::Buffer::Buffer(jsg::Lock& js, kj::Array<const kj::byte> data)
    : owned(kj::mv(data)),
      view(owned),
      externalMemoryAdjustment(js.getExternalMemoryAdjustment(owned.size())) {}
#pragma clang diagnostic pop

// Blob contents live in a V8 ArrayBuffer.  The streams built from this Buffer are read on the
// kj event loop, where the isolate's MPK-protected sandbox pages are unreadable, so take a
// kj-heap copy.  It is shared by every stream derived from this Buffer -- rewinds and tee
// branches alike.
JsReadableStream::Buffer::Buffer(jsg::Lock& js, jsg::Ref<Blob> data)
    : Buffer(js, kj::heapArray(data->getData(js))) {}

namespace {

// Constructs the stream backing a JsReadableStream over the given native data source. This
// is the compatibility-flag dispatch point shared by create() and bufferBackedImpl(): when
// the typescript_implemented_streams compat flag is enabled, the source is wrapped in a
// ReadableStreamNativeSource -- whose instances are born carrying the kNativeSource marker
// (JSG_PRIVATE_SYMBOL) that the TypeScript ReadableStream constructor detects -- and the
// TypeScript stream is constructed over it via the constructor exposed through the
// bootstrap's cpp_exports module. Otherwise the legacy C++ ReadableStream is used.
JsReadableStream::StreamImpl newBackingStream(
    jsg::Lock& js, IoContext& ioContext, kj::Own<ReadableStreamSource> source) {
  if (isTypeScriptStreamsEnabled(js)) {
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto sourceObj = jsg::JsValue(
        handler.wrap(js, js.alloc<ReadableStreamNativeSource>(ioContext, kj::mv(source))));
    auto constructor = webstreams::getCppExport(js, "ReadableStream");
    return JsReadableStream::StreamImpl(constructor.newInstance(js, sourceObj).addRef(js));
  }
  // The legacy arm of the dispatch that JsReadableStream::create() delegates to.
  // NOLINTNEXTLINE(workerd-legacy-stream-alloc)
  return JsReadableStream::StreamImpl(js.alloc<ReadableStream>(ioContext, kj::mv(source)));
}

}  // namespace

JsReadableStream::Impl JsReadableStream::bufferBackedImpl(jsg::Lock& js, kj::Arc<Buffer> buffer) {
  // Use newMemorySource() rather than newSystemStream() wrapping a memory input stream:
  // it reads the Buffer's bytes in place, so every stream derived from this Buffer -- rewinds
  // and tee branches alike -- shares the one allocation.
  auto view = buffer->view;
  auto source = newMemorySource(view, buffer.addRef().toOwn());
  return Impl{
    .stream = newBackingStream(js, IoContext::current(), kj::mv(source)),
    .maybeOwnedBuffer = kj::mv(buffer),
  };
}

JsReadableStream::JsReadableStream(jsg::Ref<ReadableStream> stream)
    : impl(Impl{
        .stream = StreamImpl(kj::mv(stream)),
        .maybeOwnedBuffer = kj::none,
      }) {}

JsReadableStream::JsReadableStream(jsg::Lock&, jsg::JsRef<jsg::JsObject> obj)
    : impl(Impl{
        .stream = StreamImpl(kj::mv(obj)),
      }) {}

JsReadableStream::JsReadableStream(jsg::Lock& js, kj::Array<const kj::byte> data)
    : impl(bufferBackedImpl(js, kj::arc<Buffer>(js, kj::mv(data)))) {}

JsReadableStream::JsReadableStream(jsg::Lock& js, kj::String data)
    : JsReadableStream(js, webstreams::stringToBytes(kj::mv(data))) {}

JsReadableStream::JsReadableStream(jsg::Lock& js, jsg::JsRef<jsg::JsBufferSource> view)
    : JsReadableStream(js, view.getHandle(js).copy()) {}

JsReadableStream::JsReadableStream(jsg::Lock& js, jsg::Ref<Blob> blob)
    : impl(bufferBackedImpl(js, kj::arc<Buffer>(js, kj::mv(blob)))) {}

JsReadableStream JsReadableStream::create(
    jsg::Lock& js, IoContext& ioContext, kj::Own<ReadableStreamSource> source) {
  return JsReadableStream(Impl{.stream = newBackingStream(js, ioContext, kj::mv(source))});
}

JsReadableStream JsReadableStream::from(jsg::Lock& js, jsg::AsyncGenerator<jsg::Value> generator) {
  if (!isTypeScriptStreamsEnabled(js)) {
    return JsReadableStream(ReadableStream::from(js, kj::mv(generator)));
  }

  // TypeScript arm: construct a TypeScript ReadableStream over a C++-built JS underlying
  // source whose pull/cancel hooks drive the generator, following the same algorithm as
  // the legacy ReadableStream::from(): one generator.next() per pull, promise-typed
  // values awaited before enqueue (jsg's sync-iterator fallback does not apply
  // async-from-sync value wrapping itself, so the pull compensates -- for async
  // iterators this awaiting is technically beyond what the spec asks, matching the
  // legacy arm), close on completion, cancel forwarding to the generator's return().
  // Pull rejections (generator.next() failure or a rejected value promise) propagate to
  // the standard machinery, which errors the stream with the same reason.

  auto pull = js.wrapPromiseReturningFunction(js.v8Context(),
      JSG_VISITABLE_LAMBDA((generator = generator.addRef(js)), (generator),
          (jsg::Lock & js, const v8::FunctionCallbackInfo<v8::Value>& info) mutable {
            auto controller =
                jsg::JsRef(js, KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>()));
            return generator.next(js).then(js,
                JSG_VISITABLE_LAMBDA((controller = kj::mv(controller)), (controller),
                    (jsg::Lock & js,
                        kj::Maybe<jsg::Value> value) mutable->jsg::Promise<jsg::Value> {
                      KJ_IF_SOME(v, value) {
                      auto handle = v.getHandle(js);
                      if (handle->IsPromise()) {
                      return js.toPromise(handle.As<v8::Promise>())
                          .then(js,
                              JSG_VISITABLE_LAMBDA((controller = kj::mv(controller)), (controller),
                                  (jsg::Lock & js, jsg::Value val) mutable {
                                    webstreams::dispatchCall(js, "readableControllerEnqueue",
                                        jsg::JsValue(controller.getHandle(js)),
                                        jsg::JsValue(val.getHandle(js)));
                                    return js.v8Ref<v8::Value>(js.v8Undefined());
                                  }));
                      }
                      webstreams::dispatchCall(js, "readableControllerEnqueue",
                          jsg::JsValue(controller.getHandle(js)), jsg::JsValue(handle));
                      } else {
                      webstreams::dispatchCall(
                          js, "readableControllerClose", jsg::JsValue(controller.getHandle(js)));
                      }
                      return js.resolvedPromise(js.v8Ref<v8::Value>(js.v8Undefined()));
                    }));
          }));

  auto cancel = js.wrapPromiseReturningFunction(js.v8Context(),
      JSG_VISITABLE_LAMBDA((generator = generator.addRef(js)), (generator),
          (jsg::Lock & js, const v8::FunctionCallbackInfo<v8::Value>& info) mutable {
            return generator.return_(js, js.v8Ref<v8::Value>(v8::Local<v8::Value>(info[0])))
                .then(js, [](jsg::Lock& js, kj::Maybe<jsg::Value>) {
              // The generator might produce a value on return and might even want to continue,
              // but the stream has been canceled at this point, so we stop here.
              return js.v8Ref<v8::Value>(js.v8Undefined());
            });
          }));

  auto sourceObj = js.obj();
  sourceObj.set(js, "pull"_kj, jsg::JsValue(pull));
  sourceObj.set(js, "cancel"_kj, jsg::JsValue(cancel));
  // Demand-driven pulls only, per the spec's ReadableStreamFromIterable (and the legacy
  // arm's StreamQueuingStrategy{.highWaterMark = 0}).
  auto strategyObj = js.obj();
  strategyObj.set(js, "highWaterMark"_kj, jsg::JsValue(js.num(0)));

  auto constructor = webstreams::getCppExport(js, "ReadableStream");
  return JsReadableStream(js,
      constructor.newInstance(js, jsg::JsValue(sourceObj), jsg::JsValue(strategyObj)).addRef(js));
}

JsReadableStream JsReadableStream::fromPull(jsg::Lock& js,
    jsg::Function<jsg::Promise<kj::Maybe<jsg::Value>>()> pull,
    jsg::Function<jsg::Promise<void>()> cancel) {
  if (!isTypeScriptStreamsEnabled(js)) {
    UnderlyingSource underlyingSource;
    underlyingSource.cancel = JSG_VISITABLE_LAMBDA((cancel = kj::mv(cancel)), (cancel),
        (jsg::Lock & js, jsg::JsValue) mutable { return cancel(js); });
    underlyingSource.pull = JSG_VISITABLE_LAMBDA((pull = kj::mv(pull)), (pull),
        (jsg::Lock & js, UnderlyingSource::Controller c) mutable->jsg::Promise<void> {
          auto defaultController =
              KJ_ASSERT_NONNULL(c.tryGet<jsg::Ref<ReadableStreamDefaultController>>()).addRef();
          return pull(js).then(js,
              JSG_VISITABLE_LAMBDA((defaultController = kj::mv(defaultController)),
                  (defaultController), (jsg::Lock & js, kj::Maybe<jsg::Value> value) mutable {
                    KJ_IF_SOME(v, value) {
                    defaultController->enqueue(js, jsg::JsValue(v.getHandle(js)));
                    } else {
                    defaultController->close(js);
                    }
                  }));
        });
    return JsReadableStream(ReadableStream::createJsBacked(
        js, kj::mv(underlyingSource), StreamQueuingStrategy{.highWaterMark = 0}));
  }

  // TypeScript arm: same idea as from()'s TypeScript arm, but driving `pull` directly rather
  // than an async generator's next().
  auto tsPull = js.wrapPromiseReturningFunction(js.v8Context(),
      JSG_VISITABLE_LAMBDA((pull = kj::mv(pull)), (pull),
          (jsg::Lock & js, const v8::FunctionCallbackInfo<v8::Value>& info) mutable {
            auto controller =
                jsg::JsRef(js, KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>()));
            return pull(js).then(js,
                JSG_VISITABLE_LAMBDA((controller = kj::mv(controller)), (controller),
                    (jsg::Lock & js,
                        kj::Maybe<jsg::Value> value) mutable->jsg::Promise<jsg::Value> {
                      KJ_IF_SOME(v, value) {
                      webstreams::dispatchCall(js, "readableControllerEnqueue",
                          jsg::JsValue(controller.getHandle(js)), jsg::JsValue(v.getHandle(js)));
                      } else {
                      webstreams::dispatchCall(
                          js, "readableControllerClose", jsg::JsValue(controller.getHandle(js)));
                      }
                      return js.resolvedPromise(js.v8Ref<v8::Value>(js.v8Undefined()));
                    }));
          }));

  auto tsCancel = js.wrapPromiseReturningFunction(js.v8Context(),
      JSG_VISITABLE_LAMBDA((cancel = kj::mv(cancel)), (cancel),
          (jsg::Lock & js, const v8::FunctionCallbackInfo<v8::Value>&)mutable {
            return cancel(js).then(
                js, [](jsg::Lock& js) { return js.v8Ref<v8::Value>(js.v8Undefined()); });
          }));
  auto stream = webstreams::dispatchCall(
      js, "createInternalReadableStream", jsg::JsValue(tsPull), jsg::JsValue(tsCancel));
  return JsReadableStream(js, KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(stream)).addRef(js));
}

kj::Maybe<JsReadableStream> JsReadableStream::tryUnwrapTs(
    jsg::Lock& js, v8::Local<v8::Value> handle) {
  // Without the flag there is no TypeScript implementation (and no bootstrap export to
  // ask), so nothing can match. This also keeps the flag-off unwrap path allocation- and
  // JS-call-free.
  if (!isTypeScriptStreamsEnabled(js)) {
    return kj::none;
  }
  KJ_IF_SOME(obj, JSG_TRY_CAST_OBJECT(jsg::JsValue(handle))) {
    if (isTypeScriptReadableStream(js, obj)) {
      return JsReadableStream(js, obj.addRef(js));
    }
  }
  return kj::none;
}

JsReadableStream JsReadableStream::addRef(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return JsReadableStream(Impl{
          .stream = StreamImpl(stream.addRef()),
          .maybeOwnedBuffer = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); }),
        });
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return JsReadableStream(Impl{
          .stream = StreamImpl(obj.addRef(js)),
          .maybeOwnedBuffer = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); }),
        });
      }
    }
    KJ_UNREACHABLE;
  }
  // addRef() of a null stream is a null stream.
  return JsReadableStream();
}

bool JsReadableStream::isNull() const {
  return impl == kj::none;
}

bool JsReadableStream::isBufferBacked() const {
  KJ_IF_SOME(i, impl) {
    return i.maybeOwnedBuffer != kj::none;
  }
  return false;
}

bool JsReadableStream::isDisturbed(jsg::Lock& js) {
  // Disturbed is a one-way switch
  if (cachedIsDisturbed) return true;
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return cachedIsDisturbed = stream->isDisturbed();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        if (js.isJavascriptExecutionDisallowed()) {
          // Asking the TypeScript side would execute JS, which is forbidden here. The only
          // no-JS scope in which TypeScript-backed streams are reachable is RPC
          // deserialization (V8 forbids JS for the whole value-graph read; the legacy
          // queue's drain scope never touches TS-backed streams), and every TS stream
          // reachable there is hydration-fresh: it was just constructed by
          // RpcDeserializerExternalHandler::prepare(), user code has never had it, and no
          // transition mechanism exists inside the scope. Fresh streams are undisturbed by
          // construction.
          return false;
        }
        return cachedIsDisturbed = getReadableStreamIsDisturbed(js, obj.getHandle(js));
      }
    }
    KJ_UNREACHABLE;
  }
  return false;
}

bool JsReadableStream::isLocked(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return stream->isLocked();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        if (js.isJavascriptExecutionDisallowed()) {
          // Hydration-fresh by the same reasoning as isDisturbed() above; fresh streams are
          // unlocked by construction.
          return false;
        }
        return getReadableStreamIsLocked(js, obj.getHandle(js));
      }
    }
    KJ_UNREACHABLE;
  }
  return false;
}

jsg::Promise<void> JsReadableStream::cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return stream->cancel(js, kj::mv(reason));
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        // Reject-if-locked precondition (parity with ReadableStream::cancel, including the
        // rejection text), then the lock-blind internal cancel; the check-then-act pair is
        // atomic under the isolate lock. Composed here from cppExports operations rather
        // than invoking the prototype method, which user code can patch. forceCancel() is
        // the variant that skips the lock check.
        auto handle = obj.getHandle(js);
        if (getReadableStreamIsLocked(js, handle)) {
          return js.rejectedPromise<void>(
              js.typeError("This ReadableStream is currently locked to a reader."_kj));
        }
        return readableStreamCancel(js, handle, reason);
      }
    }
    KJ_UNREACHABLE;
  }
  // Canceling a null stream is a no-op.
  return js.resolvedPromise();
}

jsg::Promise<void> JsReadableStream::forceCancel(
    jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        // Going through the controller (rather than ReadableStream::cancel()) deliberately
        // bypasses the "is locked" check: this cancels the stream out from under any reader.
        return stream->getController().cancel(js, kj::mv(reason));
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return readableStreamCancel(js, obj.getHandle(js), reason);
      }
    }
    KJ_UNREACHABLE;
  }
  // Canceling a null stream is a no-op.
  return js.resolvedPromise();
}

void JsReadableStream::setPendingClosure(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return stream->getController().setPendingClosure();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return setReadableStreamPendingClosure(js, obj.getHandle(js));
      }
    }
    KJ_UNREACHABLE;
  }
}

jsg::Promise<void> JsReadableStream::onEof(jsg::Lock& js) {
  auto& i = KJ_ASSERT_NONNULL(impl, "onEof() called on a null JsReadableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
      return stream->onEof(js);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      return getReadableStreamOnEof(js, obj.getHandle(js));
    }
  }
  KJ_UNREACHABLE;
}

kj::Maybe<uint64_t> JsReadableStream::tryGetLength(jsg::Lock& js, StreamEncoding encoding) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return stream->tryGetLength(encoding);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        auto handle = obj.getHandle(js);
        if (encoding == StreamEncoding::IDENTITY) {
          // The controller-level expected length is an identity byte count (declared by
          // the source or the expectedLength extension), for both backends.
          return getReadableStreamExpectedLength(js, handle);
        }
        // Non-identity encodings: only a native underlying source can answer (parity with
        // the legacy internal controller, which forwards the encoding to its source).
        // Queued streams answer kj::none -- their identity-byte expectedLength is never a
        // valid encoded length. (The legacy JS controller ignores the encoding and reports
        // its identity expectedLength anyway; that is a wire-protocol footgun -- a wrong
        // Content-Length for an encoded body -- that this arm deliberately does not
        // reproduce.)
        auto sourceValue = webstreams::dispatchCall(js, "getReadableStreamNativeSource", handle);
        if (sourceValue.isUndefined()) {
          return kj::none;
        }
        auto& handler =
            KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
        auto source = KJ_REQUIRE_NONNULL(handler.tryUnwrap(js, sourceValue),
            "getReadableStreamNativeSource did not return a ReadableStreamNativeSource");
        return source->tryGetLength(encoding);
      }
    }
    KJ_UNREACHABLE;
  }
  return kj::none;
}

kj::Maybe<uint64_t> JsReadableStream::tryGetLength(
    jsg::Lock& js, kj::ArrayPtr<const StreamEncoding> encodings) {
  if (encodings.size() == 0) {
    return tryGetLength(js, StreamEncoding::IDENTITY);
  } else if (encodings.size() == 1) {
    return tryGetLength(js, encodings[0]);
  }
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return stream->tryGetLength(encodings);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        // A chain of more than one coding can only be answered by a native underlying source
        // (see the single-encoding overload above for why queued streams answer kj::none for
        // any encoded query).
        auto handle = obj.getHandle(js);
        auto sourceValue = webstreams::dispatchCall(js, "getReadableStreamNativeSource", handle);
        if (sourceValue.isUndefined()) {
          return kj::none;
        }
        auto& handler =
            KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
        auto source = KJ_REQUIRE_NONNULL(handler.tryUnwrap(js, sourceValue),
            "getReadableStreamNativeSource did not return a ReadableStreamNativeSource");
        return source->tryGetLength(encodings);
      }
    }
    KJ_UNREACHABLE;
  }
  return kj::none;
}

StreamEncoding JsReadableStream::getPreferredEncoding(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        return stream->getController().getPreferredEncoding();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        // Only a native underlying source can prefer a non-identity encoding; queued
        // (JS-sourced) streams produce identity bytes.
        auto sourceValue =
            webstreams::dispatchCall(js, "getReadableStreamNativeSource", obj.getHandle(js));
        if (sourceValue.isUndefined()) {
          return StreamEncoding::IDENTITY;
        }
        auto& handler =
            KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
        auto source = KJ_REQUIRE_NONNULL(handler.tryUnwrap(js, sourceValue),
            "getReadableStreamNativeSource did not return a ReadableStreamNativeSource");
        return source->getPreferredEncoding();
      }
    }
    KJ_UNREACHABLE;
  }
  return StreamEncoding::IDENTITY;
}

jsg::Promise<jsg::JsRef<jsg::JsArrayBuffer>> JsReadableStream::arrayBuffer(
    jsg::Lock& js, uint64_t limit) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        if (stream->isDisturbed()) {
          return js.rejectedPromise<jsg::JsRef<jsg::JsArrayBuffer>>(js.typeError(kBodyUsedError));
        }
        return stream->getController().readAllBytes(js, limit);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return getReadableStreamArrayBuffer(js, obj.getHandle(js), limit);
      }
    }
    KJ_UNREACHABLE;
  }

  // A null stream yields an empty result.
  return js.resolvedPromise(jsg::JsArrayBuffer::create(js, 0).addRef(js));
}

jsg::Promise<kj::String> JsReadableStream::text(jsg::Lock& js, uint64_t limit) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        if (stream->isDisturbed()) {
          return js.rejectedPromise<kj::String>(js.typeError(kBodyUsedError));
        }
        return stream->getController().readAllText(js, limit);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return getReadableStreamText(js, obj.getHandle(js), limit);
      }
    }
    KJ_UNREACHABLE;
  }

  // A null stream yields an empty result.
  return js.resolvedPromise(kj::String());
}

jsg::Promise<jsg::JsRef<jsg::JsUint8Array>> JsReadableStream::bytes(jsg::Lock& js, uint64_t limit) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        if (stream->isDisturbed()) {
          return js.rejectedPromise<jsg::JsRef<jsg::JsUint8Array>>(js.typeError(kBodyUsedError));
        }
        return stream->getController().readAllBytes(js, limit).then(
            js, [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> data) {
          auto handle = data.getHandle(js);
          return jsg::JsUint8Array::create(js, handle).addRef(js);
        });
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return getReadableStreamBytes(js, obj.getHandle(js), limit);
      }
    }
    KJ_UNREACHABLE;
  }

  // A null stream yields an empty result.
  return js.resolvedPromise(jsg::JsUint8Array::create(js, static_cast<size_t>(0)).addRef(js));
}

jsg::Promise<jsg::JsRef<jsg::JsValue>> JsReadableStream::json(jsg::Lock& js, uint64_t limit) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        if (stream->isDisturbed()) {
          return js.rejectedPromise<jsg::JsRef<jsg::JsValue>>(js.typeError(kBodyUsedError));
        }
        return stream->getController().readAllText(js, limit).then(
            js, [](jsg::Lock& js, kj::String text) {
          auto parsed = js.parseJson(text);
          return jsg::JsValue(parsed.getHandle(js)).addRef(js);
        });
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return getReadableStreamJson(js, obj.getHandle(js), limit);
      }
    }
    KJ_UNREACHABLE;
  }

  // A null stream is an empty body. Match Body::json() semantics exactly: resolve the empty
  // text first, then parse it in a continuation. Parsing "" as JSON throws a SyntaxError, so
  // the returned promise rejects.
  return js.resolvedPromise(kj::String()).then(js, [](jsg::Lock& js, kj::String text) {
    auto parsed = js.parseJson(text);
    return jsg::JsValue(parsed.getHandle(js)).addRef(js);
  });
}

jsg::Promise<jsg::Ref<Blob>> JsReadableStream::blob(
    jsg::Lock& js, uint64_t limit, kj::String contentType) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        if (stream->isDisturbed()) {
          return js.rejectedPromise<jsg::Ref<Blob>>(js.typeError(kBodyUsedError));
        }
        return stream->getController().readAllBytes(js, limit).then(js,
            [contentType = kj::mv(contentType)](
                jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> buffer) mutable {
          return js.alloc<Blob>(js, jsg::JsBufferSource(buffer.getHandle(js)), kj::mv(contentType));
        });
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return getReadableStreamBlob(js, obj.getHandle(js), limit, kj::mv(contentType));
      }
    }
    KJ_UNREACHABLE;
  }

  // A null stream yields an empty Blob with the given Content-Type.
  return js.resolvedPromise(js.alloc<Blob>(kj::mv(contentType)));
}

// pumpTo and pipeTo/pipeThrough are similar but serve different purposes.
// pumpTo is a low-level primitive that pumps bytes from a ReadableStream
// to a WritableStreamSink, always internal, and potentially supporting
// deferred proxying. pipeTo and pipeThrough are higher-level operations that
// pump data from a ReadableStream to a WritableStream.

kj::Promise<DeferredProxy<void>> JsReadableStream::pumpTo(
    jsg::Lock& js, kj::Own<WritableStreamSink> sink, EndStream end) {
  auto& i = KJ_ASSERT_NONNULL(impl, "pumpTo() called on a null JsReadableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
      return stream->pumpTo(js, kj::mv(sink), end == EndStream::YES);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // Precondition parity with the legacy arm (ReadableStream::pumpTo).
      JSG_REQUIRE(IoContext::hasCurrent(), Error,
          "Unable to consume this ReadableStream outside of a request");
      auto handle = obj.getHandle(js);
      JSG_REQUIRE(!getReadableStreamIsLocked(js, handle), TypeError,
          "The ReadableStream has been locked to a reader.");
      auto& context = IoContext::current();

      // Only native-backed streams carry the private extraction slot.
      if (handle.hasPrivate(js, "kExtractNativeSource"_kj)) {
        // Native-backed: extract the underlying source and pump entirely at the C++
        // layer, preserving each source's own deferred-proxy behavior. The extractor is
        // atomic (validate, detach, lock + disturb) and returns the source wrapper.
        auto extractor = JSG_REQUIRE_NONNULL(
            JSG_TRY_CAST_FUNCTION(handle.getPrivate(js, "kExtractNativeSource"_kj)), TypeError,
            "ReadableStream kExtractNativeSource slot is not a function");
        auto sourceObj = extractor.call(js, handle);
        auto& handler =
            KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
        auto source = JSG_REQUIRE_NONNULL(handler.tryUnwrap(js, sourceObj), TypeError,
            "The kExtractNativeSource extractor did not return a ReadableStreamNativeSource");
        return pumpExtractedSource(source->releaseForPump(js), kj::mv(sink), end == EndStream::YES);
      }

      // Queued-backed (JS underlying source): the JS conduit stays in the data path, so
      // drive the internal DrainingReader batch by batch under the isolate lock.
      auto reporting = DisconnectReporting::SPEC;
      if (!isTypeScriptStreamsSpecCompliant(js)) {
        reporting = webstreams::dispatchCall(js, "isReadableStreamCppInternal", handle).isTrue()
            ? DisconnectReporting::CPP_INTERNAL_SOURCE
            : DisconnectReporting::CPP_JS_SOURCE;
      }
      auto reader = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(
          webstreams::dispatchCall(js, "acquireReadableStreamDrainingReader", handle)));
      if (reporting != DisconnectReporting::SPEC) {
        // cpp-compat (BR-4): the first read waits a turn (see pumpQueuedTsStream()), but C++'s
        // pump disturbs the stream as it starts, so a body is used once cache.put() or
        // HTMLRewriter's transform() takes it.
        webstreams::dispatchCall(js, "setReadableStreamDisturbed", handle);
      }
      return pumpQueuedTsStream(js, context, reader, kj::mv(sink), end, reporting);
    }
  }
  KJ_UNREACHABLE;
}

jsg::Promise<void> JsReadableStream::pipeTo(
    jsg::Lock& js, JsWritableStream& destination, PipeToOptions options) {
  auto& i = KJ_ASSERT_NONNULL(impl, "pipeTo() called on a null JsReadableStream");

  KJ_REQUIRE(!destination.isNull(), "pipeTo() called with a null destination JsWritableStream");

  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(source, jsg::Ref<ReadableStream>) {
      // Both ends must be legacy C++: the TS implementation, when enabled, constructs all
      // streams as TS-backed. Mixed backends are never valid and indicate a migration bug.
      auto dest = KJ_ASSERT_NONNULL(destination.tryGetLegacy(js),
          "pipeTo: legacy ReadableStream paired with a non-legacy WritableStream; "
          "mixed backends are not supported");
      return source->pipeTo(js, dest.addRef(), kj::mv(options))
          .then(js, [source = source.addRef(), dest = kj::mv(dest)](jsg::Lock& js) {});
    }
    KJ_CASE_ONEOF(source, jsg::JsRef<jsg::JsObject>) {
      auto dest = KJ_ASSERT_NONNULL(destination.tryGetTs(js),
          "pipeTo: TS-backed ReadableStream paired with a non-TS WritableStream; "
          "mixed backends are not supported");

      // Forward the options as a StreamPipeOptions dictionary. Absent booleans are simply
      // omitted (the TS pump coerces missing members to false). The internal pipeThrough
      // marker is NOT forwarded: at this level its only effect (marking the pipe promise
      // handled) is applied by pipeThrough() itself.
      auto optionsObj = js.obj();
      KJ_IF_SOME(preventAbort, options.preventAbort) {
        optionsObj.set(js, "preventAbort"_kj, js.boolean(preventAbort));
      }
      KJ_IF_SOME(preventCancel, options.preventCancel) {
        optionsObj.set(js, "preventCancel"_kj, js.boolean(preventCancel));
      }
      KJ_IF_SOME(preventClose, options.preventClose) {
        optionsObj.set(js, "preventClose"_kj, js.boolean(preventClose));
      }
      KJ_IF_SOME(signal, options.signal) {
        optionsObj.set(js, "signal"_kj, signal.getHandle(js));
      }

      // Call out to the TypeScript implementation's shared pipeTo entry point via
      // cppExports -- NOT the user-patchable pipeTo property, so a user-replaced
      // stream.pipeTo cannot intercept internal pipes (the same captured-call discipline
      // as cancel/tee). When BOTH ends are native-backed and no prevent* option is set,
      // the pipe dispatch extracts the two endpoints and runs the pipe entirely at the
      // C++ layer via the native sink's pipeFrom hook; otherwise the JS pump drives the
      // pipe.
      auto handle = source.getHandle(js);
      auto res = JSG_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(webstreams::dispatchCall(
                                         js, "readableStreamPipeTo", handle, dest, optionsObj)),
          TypeError, "The readableStreamPipeTo function did not return a promise");
      return js.toVoidPromise(res).then(
          js, [source = source.addRef(js), dest = dest.addRef(js)](jsg::Lock& js) {});
    }
  }
  KJ_UNREACHABLE;
}

JsReadableStream JsReadableStream::pipeThrough(
    jsg::Lock& js, JsReadableWritablePair transform, PipeToOptions options) {
  JSG_REQUIRE(!isLocked(js), TypeError, "The ReadableStream has been locked to a reader.");
  JSG_REQUIRE(
      !transform.writable.isLocked(js), TypeError, "This WritableStream is locked to a writer.");
  // We set up the pipeTo promise but we don't need to await it here.
  pipeTo(js, transform.writable, kj::mv(options)).markAsHandled(js);
  return kj::mv(transform.readable);
}

JsReadableStream::Tee JsReadableStream::tee(jsg::Lock& js) {
  auto& i = KJ_ASSERT_NONNULL(impl, "tee() called on a null JsReadableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
      auto branches = stream->tee(js);
      // Both branches share the retransmit buffer (if any) so they remain independently rewindable.
      auto buffer1 = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); });
      auto buffer2 = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); });

      // tee() consumes `this`: the original stream is now locked/disturbed and unusable, so
      // represent that by nullifying. Everything needed for the result has already been extracted
      // into locals above.
      impl = kj::none;

      return Tee{
        .branch1 = JsReadableStream(Impl{
          .stream = StreamImpl(kj::mv(branches[0])),
          .maybeOwnedBuffer = kj::mv(buffer1),
        }),
        .branch2 = JsReadableStream(Impl{
          .stream = StreamImpl(kj::mv(branches[1])),
          .maybeOwnedBuffer = kj::mv(buffer2),
        }),
      };
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // Delegate to the TypeScript implementation's internal tee (the same
      // backend-dispatched machinery ReadableStream.prototype.tee uses, including the
      // native-source tee hook for C++-backed streams). It throws (e.g. for a locked
      // stream) exactly as the legacy arm does; the exception propagates as-is.
      auto result = webstreams::dispatchCall(js, "readableStreamTee", obj.getHandle(js));
      auto branches = KJ_REQUIRE_NONNULL(
          JSG_TRY_CAST(result, JsArray), "readableStreamTee must return an array");
      KJ_REQUIRE(branches.size() == 2, "readableStreamTee must return two branches");
      auto branch1 = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(branches.get(js, 0)));
      auto branch2 = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(branches.get(js, 1)));

      // TS-backed streams cannot currently be buffer-backed (bufferBackedImpl always
      // constructs the legacy arm; design-doc open question F), but carry the buffer
      // through anyway so this arm stays correct if F ever changes that.
      auto buffer1 = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); });
      auto buffer2 = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); });

      // Same consumption contract as the legacy arm: the original JS stream object is
      // left locked by the tee (spec behavior); this wrapper drops its handle.
      impl = kj::none;

      return Tee{
        .branch1 = JsReadableStream(Impl{
          .stream = StreamImpl(branch1.addRef(js)),
          .maybeOwnedBuffer = kj::mv(buffer1),
        }),
        .branch2 = JsReadableStream(Impl{
          .stream = StreamImpl(branch2.addRef(js)),
          .maybeOwnedBuffer = kj::mv(buffer2),
        }),
      };
    }
  }
  KJ_UNREACHABLE;
}

kj::Maybe<JsReadableStream> JsReadableStream::tryClone(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_IF_SOME(buffer, i.maybeOwnedBuffer) {
      // Non-mutating: build a fresh stream over the same buffer bytes, carrying the buffer forward
      // so the clone is itself rewindable. `this` is left untouched.
      return JsReadableStream(bufferBackedImpl(js, buffer.addRef()));
    }
  }
  // Null or not buffer-backed: nothing to rewind.
  return kj::none;
}

JsReadableStream JsReadableStream::detach(jsg::Lock& js, IgnoreDisturbed ignoreDisturbed) {
  auto& i = KJ_ASSERT_NONNULL(impl, "detach() called on a null JsReadableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
      // ReadableStream::detach() takes over the internal state, leaving the original stream (i.e.
      // `this`) locked and disturbed. `this` retains a reference to the retransmit buffer.
      auto detached = stream->detach(js, ignoreDisturbed == IgnoreDisturbed::YES);
      return JsReadableStream(Impl{
        .stream = StreamImpl(kj::mv(detached)),
        .maybeOwnedBuffer = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); }),
      });
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // The TypeScript-side detach performs the whole takeover atomically: precondition
      // checks (legacy-exact error texts), internal-state transfer into a fresh stream,
      // and neutralization of the original (permanently locked + disturbed).
      auto detached = webstreams::dispatchCall(js, "detachReadableStream", obj.getHandle(js),
          js.boolean(ignoreDisturbed == IgnoreDisturbed::YES));
      auto detachedObj = KJ_REQUIRE_NONNULL(
          JSG_TRY_CAST_OBJECT(detached), "detachReadableStream did not return a stream");
      return JsReadableStream(Impl{
        .stream = StreamImpl(detachedObj.addRef(js)),
        .maybeOwnedBuffer = i.maybeOwnedBuffer.map([](kj::Arc<Buffer>& b) { return b.addRef(); }),
      });
    }
  }
  KJ_UNREACHABLE;
}

void JsReadableStream::nullify() {
  impl = kj::none;
}

void JsReadableStream::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  auto& i = KJ_ASSERT_NONNULL(impl, "serialize() called on a null JsReadableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
      stream->serialize(js, serializer);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // Mirrors ReadableStream::serialize(): pumpTo() performs the lock/disturb validation,
      // so the stream must not be modified before that call (the encoding/length queries are
      // non-mutating reads).
      auto& externalHandler = requireReadableStreamRpcSerializer(serializer);

      IoContext& ioctx = IoContext::current();

      auto encoding = getPreferredEncoding(js);
      auto identityLength = tryGetLength(js, StreamEncoding::IDENTITY);
      auto encodedLength =
          encoding == StreamEncoding::IDENTITY ? identityLength : tryGetLength(js, encoding);

      auto sink =
          newReadableStreamSerializeSink(externalHandler, encoding, encodedLength, identityLength);

      ioctx.addTask(ioctx.waitForDeferredProxy(pumpTo(js, kj::mv(sink), EndStream::YES))
                        .catch_([](kj::Exception&& e) {
        // Errors in pumpTo() are automatically propagated to the source and destination. We
        // don't want to throw them from here since it'll cause an uncaught exception to be
        // reported, even if the application actually does handle it!
      }));
    }
  }
}

void JsReadableStream::visitForGc(jsg::GcVisitor& visitor) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        visitor.visit(stream);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        visitor.visit(obj);
      }
    }
    // Note: the retransmit Buffer's owned Blob reference is intentionally NOT traced here, matching
    // the pre-refactor Body behavior (it is kept alive as a strong reference, not via GC tracing).
  }
}

void JsReadableStream::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<ReadableStream>) {
        tracker.trackField("stream", stream);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        // TODO(streams-ts): track the JS object's memory once TS-backed streams are supported.
        // (jsg::JsRef does not satisfy the MemoryRetainer concept, so it can't be passed to
        // trackField() directly.)
      }
    }
    KJ_IF_SOME(buffer, i.maybeOwnedBuffer) {
      tracker.trackFieldWithSize("buffer", buffer->view.size());
    }
  }
}

// =======================================================================================
// ReadableStreamNativeSource

ReadableStreamNativeSource::ReadableStreamNativeSource(
    IoContext& ioContext, kj::Own<ReadableStreamSource> source)
    : state(Active{.source = ioContext.addObject(kj::mv(source))}) {}

jsg::Promise<void> ReadableStreamNativeSource::pull(
    jsg::Lock& js, jsg::JsObject controller, JsAbortSignal signal) {
  JSG_REQUIRE(!pulling && !pullInFlight, TypeError, "pull() is already in flight.");
  pulling = true;
  KJ_DEFER({
    // Asynchronous pulls retain the guard through delivery and failure cleanup.
    if (!pullInFlight) pulling = false;
  });

  if (state != kj::none) {
    // The read mode follows the consumer: a non-null byobRequest means a BYOB read is at
    // the head of the conduit's request queue; null means a default read is.
    KJ_IF_SOME(byobRequest, JSG_TRY_CAST_OBJECT(controller.get(js, "byobRequest"_kj))) {
      return pullByob(js, controller, byobRequest, kj::mv(signal));
    }
    return pullDefault(js, controller, kj::mv(signal));
  }

  // The source already reached EOF, was canceled, or failed. The conduit stops pulling once
  // it observes close/error, so this is unreachable in practice; tolerate it defensively.
  return js.resolvedPromise();
}

jsg::Promise<void> ReadableStreamNativeSource::pullDefault(
    jsg::Lock& js, jsg::JsObject controller, JsAbortSignal signal) {
  // The controller's byobRequest getter may have canceled or teed the source.
  if (state == kj::none) return js.resolvedPromise();
  auto& active = KJ_ASSERT_NONNULL(state);

  // Bytes retained from an abandoned pull are redelivered first, before any new data.
  if (!stash.empty()) {
    // Contract: check the signal synchronously immediately before delivering. If the
    // consumer has already abandoned this read too, keep the bytes for the next pull.
    if (!signal.getAborted(js)) {
      auto chunk = jsg::JsUint8Array::create(js, stash.asPtr());
      stash.clear();
      webstreams::invokeMethod(js, controller, "enqueue"_kj, chunk);
    }
    return js.resolvedPromise();
  }

  ensureScratch(kScratchSize);

  // Fast path: complete the read synchronously when data is already available (e.g.
  // buffered tee or decompressed data), settling the pull without an event-loop round
  // trip. Skipped when the read has already been abandoned: the asynchronous path stashes
  // the bytes for redelivery in that case, and there is no reason to hurry it.
  if (!signal.getAborted(js)) {
    kj::Maybe<size_t> maybeSyncAmount;
    KJ_TRY {
      maybeSyncAmount = active.source->tryReadSync(scratch.asPtr(), 1);
    }
    KJ_CATCH(exception) {
      // tryReadSync() may throw when a synchronous read is possible but fails. Handle it
      // exactly like the asynchronous catch_ below: the source is no longer usable.
      state = kj::none;
      return js.rejectedPromise<void>(
          jsg::JsValue(js.exceptionToJs(kj::mv(exception)).getHandle(js)));
    }
    KJ_IF_SOME(amount, maybeSyncAmount) {
      // Mirrors the asynchronous continuation below, minus the in-flight-only concerns:
      // no cancel() or abandonment can have interleaved within this synchronous frame.
      if (amount == 0) {
        // EOF. Settle our own state before notifying, in case the close call re-enters.
        state = kj::none;
        webstreams::invokeMethod(js, controller, "close"_kj);
        return js.resolvedPromise();
      }
      webstreams::invokeMethod(
          js, controller, "enqueue"_kj, jsg::JsUint8Array::create(js, scratch.first(amount)));
      return js.resolvedPromise();
    }
  }

  auto& ioContext = IoContext::current();
  // Dereferencing the IoOwn throws when called from another request: start the read
  // before marking it in flight, so a pull that never started leaves no flag behind.
  auto& source = *active.source;
  auto startLength = source.tryGetLength(StreamEncoding::IDENTITY);
  auto buffer = kj::mv(scratch);
  auto read = source.tryRead(buffer.begin(), 1, buffer.size());
  pullInFlight = true;
  inFlightReadStartLength = kj::mv(startLength);
  // The source may be fed by JavaScript in this isolate, such as an HTMLRewriter's output, so the
  // read holds no pending event; see awaitIoWithoutPendingEvent(). Legacy reads wait the same way.
  return ioContext
      .awaitIoWithoutPendingEvent(js, kj::mv(read),
          [self = JSG_THIS, controller = controller.addRef(js), signal = kj::mv(signal),
              buffer = kj::mv(buffer)](jsg::Lock& js, size_t amount) mutable {
    // If delivery throws, the catch below retains the guard until teardown finishes.
    KJ_ON_SCOPE_SUCCESS(self->pulling = false);
    KJ_DEFER(self->scratch = kj::mv(buffer));
    self->pullInFlight = false;
    if (self->pendingCancel) {
      // cancel() arrived while the read was in flight: complete the deferred teardown and
      // discard the bytes (post-cancel stragglers are discarded, per the contract).
      self->pendingCancel = false;
      self->state = kj::none;
      return;
    }
    auto data = buffer.first(amount);
    if (self->handOffToTee(data, amount == 0)) return;
    if (signal.getAborted(js)) {
      // The consumer abandoned the read while it was in flight (e.g. releaseLock()).
      // Retain the bytes for redelivery on the next pull; the conduit treats this pull's
      // settlement as inert.
      self->stash.addAll(data);
      return;
    }
    if (amount == 0) {
      // EOF. Settle our own state before notifying, in case the close call re-enters.
      self->state = kj::none;
      webstreams::invokeMethod(js, controller.getHandle(js), "close"_kj);
      return;
    }
    webstreams::invokeMethod(
        js, controller.getHandle(js), "enqueue"_kj, jsg::JsUint8Array::create(js, data));
  }).catch_(js, [self = JSG_THIS](jsg::Lock& js, jsg::Value exception) mutable {
    KJ_DEFER(self->pulling = false);
    // The read failed; the source is no longer usable. Rethrow to reject the pull promise
    // -- the conduit errors the stream with the failure, even if this pull was abandoned. A
    // waiting tee's branches fail with the same error.
    self->pullInFlight = false;
    self->pendingCancel = false;
    self->state = kj::none;
    self->failTeeHandoff(js, exception);
    js.throwException(kj::mv(exception));
  });
}

jsg::Promise<void> ReadableStreamNativeSource::pullByob(
    jsg::Lock& js, jsg::JsObject controller, jsg::JsObject byobRequest, JsAbortSignal signal) {
  // Extract the request's view and minimum. The view is a Uint8Array over the remaining
  // unfilled region of the consumer's (transferred, conduit-owned) buffer; atLeast is the
  // minimum number of bytes that must be delivered to satisfy the read (>= 1). These come
  // from the module-owned conduit facade, not from user code, so shape violations indicate
  // internal errors and fail loudly.
  auto view = KJ_REQUIRE_NONNULL(
      JSG_TRY_CAST_UINT8ARRAY(byobRequest.get(js, "view"_kj)), "the BYOB request has no view");
  size_t atLeast = 1;
  KJ_IF_SOME(num, JSG_TRY_CAST(byobRequest.get(js, "atLeast"_kj), JsNumber)) {
    KJ_IF_SOME(value, num.value(js)) {
      atLeast = kj::max(static_cast<size_t>(1), static_cast<size_t>(value));
    }
  }
  // The read view's element size: every respond must cover whole elements. atLeast and
  // the view size are multiples of it.
  size_t elementSize = 1;
  KJ_IF_SOME(num, JSG_TRY_CAST(byobRequest.get(js, "elementSize"_kj), JsNumber)) {
    KJ_IF_SOME(value, num.value(js)) {
      elementSize = kj::max(static_cast<size_t>(1), static_cast<size_t>(value));
    }
  }
  auto dest = view.asArrayPtr();
  JSG_REQUIRE(dest.size() > 0, TypeError, "The BYOB request view is empty or detached.");
  JSG_REQUIRE(
      atLeast <= dest.size(), TypeError, "The BYOB request's minimum exceeds its view size.");
  JSG_REQUIRE(atLeast % elementSize == 0 && dest.size() % elementSize == 0, TypeError,
      "The BYOB request is not element-aligned.");

  // Every metadata getter above can run JavaScript and consume the source.
  if (state == kj::none) return js.resolvedPromise();
  auto& active = KJ_ASSERT_NONNULL(state);

  // Bytes retained from an abandoned pull, or a partial element left by the previous one,
  // are redelivered first. If they alone satisfy the read's minimum, no I/O is needed.
  if (stash.size() >= atLeast) {
    // Contract: check the signal synchronously immediately before delivering.
    if (!signal.getAborted(js)) {
      size_t amount = kj::min(stash.size(), dest.size());
      amount -= amount % elementSize;
      dest.write(stash.asPtr().first(amount));
      consumeStash(amount);
      webstreams::invokeMethod(js, byobRequest, "respond"_kj, js.num(static_cast<double>(amount)));
    }
    return js.resolvedPromise();
  }

  // Top up with a fresh read. Any retained bytes count toward the minimum. The underlying
  // source performs its own internal accumulation toward minBytes (KJ tryRead semantics),
  // so this single read is the source's complete answer for the read: delivering fewer
  // than the minimum in total implicitly signals EOF (the conduit commits the partial fill
  // as {done: false, value: partialView} and closes the stream; the next read observes
  // EOF — the C++-parity readAtLeast tail shape).
  size_t stashed = stash.size();
  size_t minBytes = atLeast - stashed;
  ensureScratch(kj::max(kScratchSize, minBytes));
  size_t maxBytes = kj::min(dest.size() - stashed, scratch.size());

  // Fast path: complete the read synchronously when the data is already available,
  // settling the pull without an event-loop round trip. Skipped when the read has
  // already been abandoned (matching pullDefault's fast path). Unlike the asynchronous
  // read, no JS runs between the view extraction above and the delivery below, so the
  // view cannot have been detached in between.
  if (!signal.getAborted(js)) {
    kj::Maybe<size_t> maybeSyncAmount;
    KJ_TRY {
      maybeSyncAmount = active.source->tryReadSync(scratch.first(maxBytes), minBytes);
    }
    KJ_CATCH(exception) {
      // Handle a synchronous failure exactly like the asynchronous catch_ below.
      state = kj::none;
      return js.rejectedPromise<void>(
          jsg::JsValue(js.exceptionToJs(kj::mv(exception)).getHandle(js)));
    }
    KJ_IF_SOME(amount, maybeSyncAmount) {
      // Mirrors the asynchronous continuation below, minus the in-flight-only concerns:
      // no cancel(), abandonment, or view detachment can have interleaved within this
      // synchronous frame. Fewer than minBytes is EOF (KJ semantics).
      respondByob(js, controller, byobRequest, dest, scratch.first(amount), Eof(amount < minBytes),
          elementSize);
      return js.resolvedPromise();
    }
  }

  auto& ioContext = IoContext::current();
  // As in pullDefault: start the read before marking it in flight.
  auto& source = *active.source;
  auto startLength = source.tryGetLength(StreamEncoding::IDENTITY);
  auto buffer = kj::mv(scratch);
  auto read = source.tryRead(buffer.begin(), minBytes, maxBytes);
  pullInFlight = true;
  inFlightReadStartLength = kj::mv(startLength);
  // As in pullDefault, the read holds no pending event.
  return ioContext
      .awaitIoWithoutPendingEvent(js, kj::mv(read),
          [self = JSG_THIS, controller = controller.addRef(js),
              byobRequest = byobRequest.addRef(js), view = view.addRef(js), signal = kj::mv(signal),
              buffer = kj::mv(buffer), minBytes,
              elementSize](jsg::Lock& js, size_t amount) mutable {
    KJ_ON_SCOPE_SUCCESS(self->pulling = false);
    KJ_DEFER(self->scratch = kj::mv(buffer));
    self->pullInFlight = false;
    if (self->pendingCancel) {
      // cancel() arrived while the read was in flight: complete the deferred teardown and
      // discard the bytes.
      self->pendingCancel = false;
      self->state = kj::none;
      return;
    }
    auto data = buffer.first(amount);
    if (self->handOffToTee(data, amount < minBytes)) return;
    if (signal.getAborted(js)) {
      // The consumer abandoned the read; retain the bytes (after any previously retained
      // ones, preserving order) for redelivery on the next pull.
      self->stash.addAll(data);
      return;
    }
    size_t total = self->stash.size() + amount;
    auto dest = view.getHandle(js).asArrayPtr();
    if (total > 0 && dest.size() < total) {
      // The view was detached while the read was in flight. Treat the read as abandoned:
      // retain the bytes for the next consumer.
      self->stash.addAll(data);
      return;
    }
    // Fewer than minBytes is EOF (KJ semantics).
    self->respondByob(js, controller.getHandle(js), byobRequest.getHandle(js), dest, data,
        Eof(amount < minBytes), elementSize);
  }).catch_(js, [self = JSG_THIS](jsg::Lock& js, jsg::Value exception) mutable {
    KJ_DEFER(self->pulling = false);
    self->pullInFlight = false;
    self->pendingCancel = false;
    self->state = kj::none;
    self->failTeeHandoff(js, exception);
    js.throwException(kj::mv(exception));
  });
}

void ReadableStreamNativeSource::respondByob(jsg::Lock& js,
    jsg::JsObject controller,
    jsg::JsObject byobRequest,
    kj::ArrayPtr<kj::byte> dest,
    kj::ArrayPtr<const kj::byte> data,
    Eof eof,
    size_t elementSize) {
  size_t stashed = stash.size();
  size_t total = stashed + data.size();
  size_t deliver = total;
  if (eof) {
    // Settle our own state before making the JS calls below.
    state = kj::none;
    if (total == 0) {
      // Nothing to deliver: respond(0) is forbidden; close() is the EOF signal.
      webstreams::invokeMethod(js, controller, "close"_kj);
      return;
    }
    if (total % elementSize != 0) {
      stash.clear();
      JSG_FAIL_REQUIRE(TypeError, "Insufficient bytes to fill elements in the given view");
    }
  } else {
    // Not EOF, so total >= the read's minimum, a whole number of elements larger than the
    // stash: the partial element lies within `data`.
    deliver -= total % elementSize;
  }
  KJ_ASSERT(deliver <= dest.size() && deliver >= stashed);
  auto fresh = data.first(deliver - stashed);
  // write() advances dest past the copied prefix, so the fresh bytes land immediately
  // after the redelivered stash.
  dest.write(stash.asPtr());
  dest.write(fresh);
  stash.clear();
  stash.addAll(data.slice(fresh.size()));
  webstreams::invokeMethod(js, byobRequest, "respond"_kj, js.num(static_cast<double>(deliver)));
  if (eof) {
    // Deliver the partial bytes, then explicitly signal EOF in the same pull turn. (The
    // under-delivered respond() above already implies closure to the conduit, which
    // tolerates this close as a no-op; the explicit close keeps the EOF signal unambiguous
    // rather than relying on that inference.)
    webstreams::invokeMethod(js, controller, "close"_kj);
  }
}

void ReadableStreamNativeSource::cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) {
  if (state == kj::none || pendingCancel) return;

  // Exception conversion reads user properties and may reenter cancel() or tee().
  kj::Exception exception = [&]() {
    KJ_IF_SOME(r, reason) {
      return js.exceptionToKj(r);
    }
    return JSG_KJ_EXCEPTION(DISCONNECTED, Error, "This ReadableStream was cancelled.");
  }();
  if (pendingCancel) return;

  KJ_IF_SOME(active, state) {
    active.source->cancel(kj::mv(exception));
    if (pullInFlight) {
      // A read is in flight; releasing the source now would destroy it out from under its
      // own read. Defer the release to the pull's settlement.
      pendingCancel = true;
    } else {
      state = kj::none;
    }
  }
  // Canceling an already-done source is a no-op.
}

void ReadableStreamNativeSource::release(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) {
  if (pullInFlight) {
    cancel(js, reason);
  } else {
    state = kj::none;
  }
}

kj::Array<jsg::Ref<ReadableStreamNativeSource>> ReadableStreamNativeSource::tee(jsg::Lock& js) {
  auto& active = JSG_REQUIRE_NONNULL(
      state, TypeError, "This ReadableStream source has already been consumed.");
  // Canceled mid-read, the source is done; only its release waits on the read (see
  // cancel()), whose settlement would never hand it over to a tee.
  JSG_REQUIRE(!pendingCancel, TypeError, "This ReadableStream source has already been consumed.");

  auto& ioContext = IoContext::current();
  auto limit = ioContext.getLimitEnforcer().getBufferingLimit();

  auto branches = [&]() -> ReadableStreamSource::Tee {
    if (pullInFlight) {
      // An abandoned pull's read is still in flight (the reader was released mid-pull),
      // so the source can be neither teed nor read until it finishes. The generic tee
      // runs over an InFlightTeeSource that waits for the read's settlement to hand over
      // the source and the bytes (handOffToTee()); the stash goes ahead of them. Taken
      // before the stash moves into the tee: tryGetLength() counts it.
      auto length = tryGetLength(StreamEncoding::IDENTITY);
      auto paf = kj::newPromiseAndFulfiller<NativeSourceInFlightRead>();
      teeHandoff = ioContext.addObject(kj::heap<TeeHandoff>(TeeHandoff{
        .fulfiller = kj::mv(paf.fulfiller),
        .source = kj::Own<ReadableStreamSource>(kj::mv(active.source)),
      }));
      auto tee = kj::newTee(kj::heap<TeeInputAdapter>(kj::heap<InFlightTeeSource>(
                                stash.releaseAsArray(), kj::mv(paf.promise), length)),
          limit);
      return ReadableStreamSource::Tee{
        .branches = {kj::heap<TeeBranchSource>(wrapTeeBranch(kj::mv(tee.branches[0]))),
          kj::heap<TeeBranchSource>(wrapTeeBranch(kj::mv(tee.branches[1])))},
      };
    }
    KJ_IF_SOME(tee, active.source->tryTee(limit)) {
      // The underlying source has an optimized tee implementation.
      return kj::mv(tee);
    }
    // Generic fallback (mirroring the legacy internal controller's tee): pull the source
    // out of its IoOwn and run it through kj::newTee, with each branch wrapped back into
    // a ReadableStreamSource. wrapTeeBranch applies the same tee error
    // translation the legacy path uses.
    auto tee = kj::newTee(
        kj::heap<TeeInputAdapter>(kj::Own<ReadableStreamSource>(kj::mv(active.source))), limit);
    return ReadableStreamSource::Tee{
      .branches = {kj::heap<TeeBranchSource>(wrapTeeBranch(kj::mv(tee.branches[0]))),
        kj::heap<TeeBranchSource>(wrapTeeBranch(kj::mv(tee.branches[1])))},
    };
  }();

  auto branch1 = js.alloc<ReadableStreamNativeSource>(ioContext, kj::mv(branches.branches[0]));
  auto branch2 = js.alloc<ReadableStreamNativeSource>(ioContext, kj::mv(branches.branches[1]));

  // Any bytes retained from an abandoned pull were already consumed from the underlying
  // source, so the branch sources will never produce them: seed a copy into BOTH branches
  // (they are stream content that precedes everything upstream), and let each branch
  // deliver them before any new data.
  if (!stash.empty()) {
    branch1->stash.addAll(stash.asPtr());
    branch2->stash.addAll(stash.asPtr());
    stash.clear();
  }

  // This source is consumed: per the contract it must never be pulled again.
  state = kj::none;

  return kj::arr(kj::mv(branch1), kj::mv(branch2));
}

bool ReadableStreamNativeSource::handOffToTee(kj::ArrayPtr<const kj::byte> data, bool eof) {
  KJ_IF_SOME(pending, teeHandoff) {
    auto& handoff = *pending;
    kj::Maybe<kj::Own<ReadableStreamSource>> source;
    if (!eof) {
      source = kj::mv(handoff.source);
    }
    // If both branches are already gone, the handed-over source is dropped here, which is
    // safe now that its read has finished.
    handoff.fulfiller->fulfill(NativeSourceInFlightRead{
      .bytes = kj::heapArray(data),
      .source = kj::mv(source),
    });
    teeHandoff = kj::none;
    return true;
  }
  return false;
}

void ReadableStreamNativeSource::failTeeHandoff(jsg::Lock& js, jsg::Value& exception) {
  KJ_IF_SOME(pending, kj::mv(teeHandoff)) {
    auto kjException = js.exceptionToKj(jsg::JsValue(exception.getHandle(js)));
    pending->fulfiller->reject(kj::mv(kjException));
  }
}

jsg::Optional<jsg::JsBigInt> ReadableStreamNativeSource::getExpectedLength(jsg::Lock& js) {
  KJ_IF_SOME(length, tryGetLength(StreamEncoding::IDENTITY)) {
    return js.bigInt(length);
  }
  return kj::none;
}

kj::Maybe<uint64_t> ReadableStreamNativeSource::tryGetLength(StreamEncoding encoding) {
  KJ_IF_SOME(active, state) {
    if (pendingCancel) {
      // Canceled mid-read; only the release is deferred (see cancel()).
      return kj::none;
    }
    if (encoding == StreamEncoding::IDENTITY) {
      // Mid-read, the source may already count the in-flight read's bytes as consumed
      // (see inFlightReadStartLength), so use its length from when the read was issued.
      auto sourceLength = pullInFlight ? inFlightReadStartLength
                                       : active.source->tryGetLength(StreamEncoding::IDENTITY);
      KJ_IF_SOME(length, sourceLength) {
        // Bytes retained in the stash (from an abandoned pull, or inherited from a tee
        // parent) were already consumed from the underlying source but not yet delivered,
        // so they count toward the total this source will produce. Getting this right
        // matters for tee branches: the conduit reads expectedLength at construction and
        // enforces it as an exact total.
        return length + stash.size();
      }
      return kj::none;
    }
    // Stashed bytes, and those of a read in flight, are identity bytes already drawn from
    // the source: once any exist, an encoded length no longer describes what this source
    // will deliver.
    if (!stash.empty() || pullInFlight) {
      return kj::none;
    }
    return active.source->tryGetLength(encoding);
  }
  // EOF'd, canceled, consumed, or failed: nothing more will be produced, but distinguishing
  // "closed, hence zero" from "unknown" is the stream layer's business, not the
  // source's; report unknown.
  return kj::none;
}

kj::Maybe<uint64_t> ReadableStreamNativeSource::tryGetLength(
    kj::ArrayPtr<const StreamEncoding> encodings) {
  if (encodings.size() == 0) {
    return tryGetLength(StreamEncoding::IDENTITY);
  } else if (encodings.size() == 1) {
    return tryGetLength(encodings[0]);
  }
  KJ_IF_SOME(active, state) {
    if (pendingCancel) {
      // Canceled mid-read; only the release is deferred (see cancel()).
      return kj::none;
    }
    // Stashed bytes, and those of a read in flight, are identity bytes already drawn from the
    // source: once any exist, an encoded length no longer describes what this source will
    // deliver.
    if (!stash.empty() || pullInFlight) {
      return kj::none;
    }
    return active.source->tryGetLength(encodings);
  }
  // EOF'd, canceled, consumed, or failed: report unknown, as in the single-encoding overload.
  return kj::none;
}

StreamEncoding ReadableStreamNativeSource::getPreferredEncoding() {
  KJ_IF_SOME(active, state) {
    // Stashed bytes are identity bytes already drawn from the source: once any exist, the
    // remaining content is not entirely in the source's preferred encoding, and only
    // IDENTITY describes it.
    if (!stash.empty()) {
      return StreamEncoding::IDENTITY;
    }
    return active.source->getPreferredEncoding();
  }
  // EOF'd, canceled, consumed, or failed: nothing more will be produced; IDENTITY trivially
  // describes the empty remainder.
  return StreamEncoding::IDENTITY;
}

kj::Own<ReadableStreamSource> ReadableStreamNativeSource::releaseForPump(jsg::Lock& js) {
  KJ_IF_SOME(active, state) {
    // Extraction requires an undisturbed stream, and any pull implies a read (which
    // disturbs), so no read can be in flight here.
    KJ_ASSERT(!pullInFlight);
    kj::Own<ReadableStreamSource> source(kj::mv(active.source));
    state = kj::none;
    if (!stash.empty()) {
      // Stashed bytes were already consumed from the source, so the source will never
      // produce them: serve them ahead of everything else.
      source = kj::heap<PrefixedSource>(stash.releaseAsArray(), kj::mv(source));
    }
    return source;
  }
  // The source already completed (EOF, or cancel released it); the pump simply finishes.
  return kj::heap<NullSource>();
}

void ReadableStreamNativeSource::ensureScratch(size_t capacity) {
  if (scratch.size() < capacity) {
    scratch = kj::heapArray<kj::byte>(capacity);
  }
}

void ReadableStreamNativeSource::consumeStash(size_t bytes) {
  KJ_DASSERT(bytes <= stash.size());
  if (bytes >= stash.size()) {
    stash.clear();
  } else {
    // Partial consumption: a BYOB view smaller than the current stash, or a stash ending in
    // a partial element that the read's whole-element delivery leaves behind. Rebuild from
    // the remainder rather than shifting in place: ArrayPtr::copyFrom() forbids overlapping
    // ranges.
    kj::Vector<kj::byte> remainder;
    remainder.addAll(stash.asPtr().slice(bytes, stash.size()));
    stash = kj::mv(remainder);
  }
}

void ReadableStreamNativeSource::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackFieldWithSize("scratch", scratch.size());
  tracker.trackFieldWithSize("stash", stash.size());
}

}  // namespace workerd::api
