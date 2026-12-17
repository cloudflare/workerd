#include "io-thread-context.h"

#include <kj/debug.h>

namespace workerd {

ThreadContext::HeaderIdBundle::HeaderIdBundle(kj::HttpHeaderTable::Builder& builder)
    : table(builder.getFutureTable()),
      contentEncoding(builder.add("Content-Encoding")),
      cfCacheStatus(builder.add("CF-Cache-Status")),
      cacheControl(builder.add("Cache-Control")),
      pragma(builder.add("Pragma")),
      cfCacheNamespace(builder.add("CF-Cache-Namespace")),
      range(builder.add("Range")),
      ifModifiedSince(builder.add("If-Modified-Since")),
      ifNoneMatch(builder.add("If-None-Match")),
      cfKvMetadata(builder.add("CF-KV-Metadata")),
      cfR2ErrorHeader(builder.add("CF-R2-Error")),
      cfBlobMetadataSize(builder.add("CF-R2-Metadata-Size")),
      cfBlobRequest(builder.add("CF-R2-Request")),
      authorization(builder.add("Authorization")),
      cfQueuesErrorCode(builder.add("CF-Queues-Error-Code")),
      cfQueuesErrorCause(builder.add("CF-Queues-Error-Cause")),
      secWebSocketProtocol(builder.add("Sec-WebSocket-Protocol")),
      userAgent(builder.add("User-Agent")),
      contentType(builder.add("Content-Type")),
      contentLength(builder.add("Content-Length")),
      accept(builder.add("Accept")),
      acceptEncoding(builder.add("Accept-Encoding")),
      cfRay(builder.add("CF-Ray")),
      origin(builder.add("Origin")) {}

ThreadContext::ThreadContext(kj::Timer& timer,
    kj::EntropySource& entropySource,
    HeaderIdBundle headerIds,
    capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
    capnp::ByteStreamFactory& byteStreamFactory)
    : timer(timer),
      entropySource(entropySource),
      headerIds(headerIds),
      httpOverCapnpFactory(httpOverCapnpFactory),
      byteStreamFactory(byteStreamFactory),
      tasks(*this) {}

void ThreadContext::taskFailed(kj::Exception&& exception) {
  KJ_LOG(ERROR, "ThreadContext task failed", exception);
}

void ThreadContext::CrossThreadWakeup::schedule(kj::Function<void()>&& callback) const {
  auto lock = state.lockExclusive();
  KJ_IF_SOME(s, *lock) {
    s.callbacks.add(kj::mv(callback));
    KJ_IF_SOME(fulfiller, s.fulfiller) {
      fulfiller->fulfill();
    }
  }
}

kj::Promise<void> ThreadContext::CrossThreadWakeup::resetSignal() const {
  auto lock = state.lockExclusive();
  KJ_IF_SOME(s, *lock) {
    KJ_IF_SOME(fulfiller, s.fulfiller) {
      KJ_ASSERT(!fulfiller->isWaiting());
    }
    auto paf = kj::newPromiseAndCrossThreadFulfiller<void>();
    s.fulfiller = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  } else {
    return kj::NEVER_DONE;
  }
}

kj::Array<kj::Function<void()>> ThreadContext::CrossThreadWakeup::takeCallbacks() const {
  auto lock = state.lockExclusive();
  KJ_IF_SOME(s, *lock) {
    return s.callbacks.releaseAsArray();
  }
  return nullptr;
}

void ThreadContext::CrossThreadWakeup::shutdown() const {
  auto lock = state.lockExclusive();
  KJ_IF_SOME(s, *lock) {
    kj::AllowAsyncDestructorsScope scope;
    s.fulfiller = kj::none;
  }
  *lock = kj::none;
}

ThreadContext::CrossThreadWakeupHandle::~CrossThreadWakeupHandle() noexcept(false) {
  KJ_IF_SOME(w, wakeup) {
    w->shutdown();
  }
}

kj::Arc<ThreadContext::CrossThreadWakeup> ThreadContext::getCrossThreadWakeup() {
  KJ_IF_SOME(w, crossThreadWakeup.wakeup) {
    return w.addRef();
  }
  auto wakeup = kj::arc<CrossThreadWakeup>();
  auto signal = wakeup->resetSignal();
  auto ret = wakeup.addRef();
  crossThreadWakeup.wakeup = wakeup.addRef();
  tasks.add([](kj::Arc<CrossThreadWakeup> wakeup, kj::Promise<void> signal) -> kj::Promise<void> {
    for (;;) {
      co_await signal;
      signal = wakeup->resetSignal();
      for (auto& callback: wakeup->takeCallbacks()) {
        KJ_IF_SOME(ex, kj::runCatchingExceptions([&]() { callback(); })) {
          KJ_LOG(ERROR, "CrossThreadWakeup callback failed", ex);
        }
      }
    }
  }(kj::mv(wakeup), kj::mv(signal)));
  return ret;
}

}  // namespace workerd
