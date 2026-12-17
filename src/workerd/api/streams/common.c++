// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "common.h"

#include "../util.h"

#include <workerd/io/features.h>
#include <workerd/util/autogate.h>

namespace workerd::api {

bool isTypeScriptStreamsEnabled(CompatibilityFlags::Reader flags) {
  return util::Autogate::isEnabled(util::AutogateKey::TS_WEB_STREAMS) ||
      flags.getTypeScriptImplementedStreams();
}

bool isTypeScriptStreamsEnabled(jsg::Lock& js) {
  return isTypeScriptStreamsEnabled(FeatureFlags::get(js));
}

WritableStreamController::PendingAbort::PendingAbort(
    jsg::Lock& js, jsg::PromiseResolverPair<void> prp, jsg::JsValue reason, bool reject)
    : resolver(kj::mv(prp.resolver)),
      promise(kj::mv(prp.promise)),
      reason(reason.addRef(js)),
      reject(reject) {}

WritableStreamController::PendingAbort::PendingAbort(
    jsg::Lock& js, jsg::JsValue reason, bool reject)
    : WritableStreamController::PendingAbort(js, js.newPromiseAndResolver<void>(), reason, reject) {
}

void WritableStreamController::PendingAbort::complete(jsg::Lock& js) {
  if (reject) {
    fail(js, reason.getHandle(js));
  } else {
    maybeResolvePromise(js, resolver);
  }
}

void WritableStreamController::PendingAbort::fail(jsg::Lock& js, jsg::JsValue reason) {
  maybeRejectPromise<void>(js, resolver, reason);
}

// =======================================================================================
// MemoryInputStream

namespace {

// A ReadableStreamSource backed by in-memory data that does NOT support deferred proxying.
// This is critical when the backing memory may have V8 heap provenance - if we allowed
// deferred proxying, the IoContext could complete and V8 GC could free the memory while
// the deferred pump is still running, causing a use-after-free.
class MemoryInputStream final: public ReadableStreamSource {
  struct SharedBacking {
    kj::Own<const void> owner;
  };

 public:
  MemoryInputStream(kj::ArrayPtr<const kj::byte> bytes, kj::Own<const void> backing)
      : backing(kj::mv(backing)),
        unread(bytes) {}

  MemoryInputStream(kj::ArrayPtr<const kj::byte> bytes, kj::Arc<SharedBacking> backing)
      : backing(kj::mv(backing)),
        unread(bytes) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    syncBytes = 0;
    return read(kj::arrayPtr(static_cast<kj::byte*>(buffer), maxBytes));
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    // Reader loops can chain microtasks without yielding. Fall back to tryRead() before
    // exceeding the budget, but always allow a zero-byte EOF read.
    if (pumpStarted || kj::min(buffer.size(), unread.size()) > kMaxSyncBytes - syncBytes) {
      return kj::none;
    }
    auto amount = read(buffer);
    syncBytes += amount;
    return amount;
  }

  kj::Maybe<kj::ArrayPtr<const kj::byte>> tryGetBufferedBody() const override {
    // Bound the work done under the isolate lock, as in AllReader.
    if (pumpStarted || unread.size() > kMaxSyncBytes) return kj::none;
    return unread;
  }

  bool matchesUnconsumedBuffer(kj::ArrayPtr<const kj::byte> expectedView) const override {
    return !pumpStarted && unread.begin() == expectedView.begin() &&
        unread.size() == expectedView.size();
  }

  kj::Maybe<Tee> tryTee(uint64_t) override {
    if (pumpStarted) return kj::none;

    // Sharing immutable bytes needs no tee buffer, so its limit doesn't apply. Share the owner
    // on the first split only, so repeated tee()s don't build a chain of owners.
    KJ_IF_SOME(owner, backing.tryGet<kj::Own<const void>>()) {
      backing = kj::arc<SharedBacking>(SharedBacking{kj::mv(owner)});
    }
    auto& shared = backing.get<kj::Arc<SharedBacking>>();
    return Tee{.branches = {kj::heap<MemoryInputStream>(unread, shared.addRef()),
                 kj::heap<MemoryInputStream>(unread, shared.addRef())}};
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return unread.size();
    }
    return kj::none;
  }

  kj::Promise<DeferredProxy<void>> pumpTo(kj::Ptr<WritableStreamSink> output, bool end) override {
    // Explicitly NOT using KJ_CO_MAGIC BEGIN_DEFERRED_PROXYING here!
    // The backing memory may be tied to V8 heap (e.g., ArrayBuffer, Blob data),
    // so we must complete all I/O before the IoContext can be released.
    pumpStarted = true;
    if (unread.size() > 0) {
      auto data = unread;
      unread = nullptr;
      co_await output->write(data);
    }
    if (end) {
      co_await output->end();
    }
    co_return;
  }

  void cancel(kj::Exception reason) override {
    // Nothing to do - we're just reading from memory.
    unread = nullptr;
  }

 private:
  size_t read(kj::ArrayPtr<kj::byte> buffer) {
    auto amount = kj::min(buffer.size(), unread.size());
    if (amount > 0) {
      buffer.write(unread.first(amount));
      unread = unread.slice(amount);
    }
    return amount;
  }

  kj::OneOf<kj::Own<const void>, kj::Arc<SharedBacking>> backing;
  kj::ArrayPtr<const kj::byte> unread;
  size_t syncBytes = 0;
  bool pumpStarted = false;
};

// An AsyncInputStream wrapper that translates tee-related kj::Exceptions from read
// operations into jsg::Exceptions.
// TODO(later): We might be able to get rid of this and use a KJ exception detail instead.
class TeeErrorAdapter final: public kj::AsyncInputStream {
 public:
  static kj::Own<kj::AsyncInputStream> wrap(kj::Own<kj::AsyncInputStream> inner) {
    // We make a best effort to avoid double-wrapping.
    if (dynamic_cast<TeeErrorAdapter*>(inner.get()) == nullptr) {
      return kj::heap<TeeErrorAdapter>(kj::mv(inner));
    } else {
      return kj::mv(inner);
    }
  }

  explicit TeeErrorAdapter(kj::Own<AsyncInputStream> inner): inner(kj::mv(inner)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return translateErrors([&] { return inner->tryRead(buffer, minBytes, maxBytes); });
  }

  kj::Maybe<uint64_t> tryGetLength() override {
    return inner->tryGetLength();
  };

  kj::Promise<uint64_t> pumpTo(kj::AsyncOutputStream& output, uint64_t amount) override {
    return translateErrors([&] { return inner->pumpTo(output, amount); });
  }

  kj::Maybe<kj::Own<kj::AsyncInputStream>> tryTee(uint64_t limit) override {
    return inner->tryTee(limit);
  }

 private:
  kj::Own<AsyncInputStream> inner;

  template <typename Func>
  static auto translateErrors(Func&& f) -> decltype(kj::fwd<Func>(f)()) {
    try {
      co_return co_await f();
    } catch (...) {
      auto exception = kj::getCaughtExceptionAsKj();
      KJ_IF_SOME(translated,
          translateKjException(exception,
              {
                {"tee buffer size limit exceeded"_kj,
                  "ReadableStream.tee() buffer limit exceeded. This error usually occurs "
                  "when a Request or Response with a large body is cloned, then only one "
                  "of the clones is read, forcing the Workers runtime to buffer the entire "
                  "body in memory. To fix this issue, remove unnecessary calls to "
                  "Request/Response.clone() and ReadableStream.tee(), and always read "
                  "clones/tees in parallel."_kj},
              })) {
        kj::throwException(kj::mv(translated));
      } else {
        kj::throwException(kj::mv(exception));
      }
    }
  }
};

}  // namespace

kj::Own<ReadableStreamSource> newMemorySource(
    kj::ArrayPtr<const kj::byte> bytes, kj::Maybe<kj::Own<const void>> maybeBacking) {
  KJ_IF_SOME(backing, maybeBacking) {
    return kj::heap<MemoryInputStream>(bytes, kj::mv(backing));
  }
  // No backing provided - make a copy of the bytes.
  auto copy = kj::heapArray<kj::byte>(bytes);
  auto ptr = copy.asPtr();
  return kj::heap<MemoryInputStream>(ptr, kj::heap(kj::mv(copy)));
}

kj::Own<kj::AsyncInputStream> wrapTeeBranch(kj::Own<kj::AsyncInputStream> branch) {
  return TeeErrorAdapter::wrap(kj::mv(branch));
}

}  // namespace workerd::api
