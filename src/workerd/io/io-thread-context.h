#pragma once

#include <capnp/compat/http-over-capnp.h>
#include <kj/async.h>
#include <kj/compat/http.h>
#include <kj/function.h>
#include <kj/mutex.h>
#include <kj/refcount.h>
#include <kj/vector.h>

namespace workerd {

// Thread-level stuff needed to construct a IoContext. One of these is created for each
// request-handling thread.
class ThreadContext final: private kj::TaskSet::ErrorHandler {
 public:
  struct HeaderIdBundle {
    HeaderIdBundle(kj::HttpHeaderTable::Builder& builder);

    const kj::HttpHeaderTable& table;

    const kj::HttpHeaderId contentEncoding;
    const kj::HttpHeaderId cfCacheStatus;  // used by cache API implementation
    const kj::HttpHeaderId cacheControl;
    const kj::HttpHeaderId pragma;
    const kj::HttpHeaderId cfCacheNamespace;  // used by Cache binding implementation
    const kj::HttpHeaderId range;
    const kj::HttpHeaderId ifModifiedSince;
    const kj::HttpHeaderId ifNoneMatch;
    const kj::HttpHeaderId cfKvMetadata;        // used by KV binding implementation
    const kj::HttpHeaderId cfR2ErrorHeader;     // used by R2 binding implementation
    const kj::HttpHeaderId cfBlobMetadataSize;  // used by R2 binding implementation
    const kj::HttpHeaderId cfBlobRequest;       // used by R2 binding implementation
    const kj::HttpHeaderId authorization;       // used by R2 binding implementation
    const kj::HttpHeaderId cfQueuesErrorCode;   // used by Queue binding implementation
    const kj::HttpHeaderId cfQueuesErrorCause;  // used by Queue binding implementation
    const kj::HttpHeaderId secWebSocketProtocol;
    const kj::HttpHeaderId userAgent;       // used in tracing instrumentation
    const kj::HttpHeaderId contentType;     // used in tracing instrumentation
    const kj::HttpHeaderId contentLength;   // used in tracing instrumentation
    const kj::HttpHeaderId accept;          // used in tracing instrumentation
    const kj::HttpHeaderId acceptEncoding;  // used in tracing instrumentation
    const kj::HttpHeaderId cfRay;           // used in tracing instrumentation
    const kj::HttpHeaderId origin;
  };

  ThreadContext(kj::Timer& timer,
      kj::EntropySource& entropySource,
      HeaderIdBundle headerIds,
      capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory);

  // This should only be used to construct TimerChannel. Everything else should use TimerChannel.
  inline kj::Timer& getUnsafeTimer() const {
    return timer;
  }
  inline kj::EntropySource& getEntropySource() const {
    return entropySource;
  }
  inline const kj::HttpHeaderTable& getHeaderTable() const {
    return headerIds.table;
  }
  inline const HeaderIdBundle& getHeaderIds() const {
    return headerIds;
  }
  inline capnp::HttpOverCapnpFactory& getHttpOverCapnpFactory() const {
    return httpOverCapnpFactory;
  }
  inline capnp::ByteStreamFactory& getByteStreamFactory() const {
    return byteStreamFactory;
  }

  // Runs `task` on this thread, independently of any IoContext. The task is canceled when the
  // ThreadContext is destroyed.
  void addTask(kj::Promise<void> task) {
    tasks.add(kj::mv(task));
  }

  // Thread-shared cross-thread wakeup channel used by IoContext / DeleteQueue so each IoContext
  // does not allocate its own cross-thread fulfiller and signal coroutine on startup.
  class CrossThreadWakeup final: public kj::AtomicRefcounted {
   public:
    CrossThreadWakeup() = default;

    // Schedules `callback` to run on the ThreadContext's event loop thread and wakes it.
    // Thread-safe; silently drops `callback` if the ThreadContext has already been destroyed.
    void schedule(kj::Function<void()>&& callback) const;

   private:
    friend class ThreadContext;
    struct State {
      kj::Vector<kj::Function<void()>> callbacks;
      kj::Maybe<kj::Own<kj::CrossThreadPromiseFulfiller<void>>> fulfiller;
    };
    kj::MutexGuarded<kj::Maybe<State>> state{State{}};

    kj::Promise<void> resetSignal() const;
    kj::Array<kj::Function<void()>> takeCallbacks() const;
    void shutdown() const;
  };

  // Returns this thread's shared CrossThreadWakeup, starting its dispatcher task on first use.
  // Must be called on this ThreadContext's event loop thread.
  kj::Arc<CrossThreadWakeup> getCrossThreadWakeup();

 private:
  struct CrossThreadWakeupHandle {
    kj::Maybe<kj::Arc<CrossThreadWakeup>> wakeup;
    CrossThreadWakeupHandle() = default;
    KJ_DISALLOW_COPY_AND_MOVE(CrossThreadWakeupHandle);
    ~CrossThreadWakeupHandle() noexcept(false);
  };

  // NOTE: This timer only updates when entering the event loop!
  kj::Timer& timer;
  kj::EntropySource& entropySource;
  HeaderIdBundle headerIds;
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  capnp::ByteStreamFactory& byteStreamFactory;
  // Declared before `tasks` so `tasks` cancels the dispatcher coroutine before `shutdown()` runs.
  CrossThreadWakeupHandle crossThreadWakeup;
  kj::TaskSet tasks;

  void taskFailed(kj::Exception&& exception) override;
};

}  // namespace workerd
