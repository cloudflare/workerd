#pragma once

#include <capnp/compat/http-over-capnp.h>
#include <kj/async.h>
#include <kj/compat/http.h>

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

  // `peerHttpOverCapnpFactory` is what getPeerHttpOverCapnpFactory() returns, if given.
  ThreadContext(kj::Timer& timer,
      kj::EntropySource& entropySource,
      HeaderIdBundle headerIds,
      capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory,
      kj::Maybe<capnp::HttpOverCapnpFactory&> peerHttpOverCapnpFactory = kj::none);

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
  // The factory for serving HTTP requests over RPC, and for making them to any server.
  inline capnp::HttpOverCapnpFactory& getHttpOverCapnpFactory() const {
    return httpOverCapnpFactory;
  }
  // The factory for HTTP requests to RPC peers that run this same code, which is what an
  // RpcWorkerInterface talks to. An embedder that knows what those peers support can provide one
  // with a higher optimization level than is safe toward a server it knows nothing about.
  // Without one, this is getHttpOverCapnpFactory().
  //
  // A factory only keeps its own requests in order (see
  // capnp::HttpOverCapnpFactory::flushHeldRequests()), so everything that has to reach one peer
  // in the order in which it was made has to use the same factory.
  inline capnp::HttpOverCapnpFactory& getPeerHttpOverCapnpFactory() const {
    return peerHttpOverCapnpFactory;
  }
  inline capnp::ByteStreamFactory& getByteStreamFactory() const {
    return byteStreamFactory;
  }

  // Runs `task` on this thread, independently of any IoContext. The task is canceled when the
  // ThreadContext is destroyed.
  void addTask(kj::Promise<void> task) {
    tasks.add(kj::mv(task));
  }

 private:
  // NOTE: This timer only updates when entering the event loop!
  kj::Timer& timer;
  kj::EntropySource& entropySource;
  HeaderIdBundle headerIds;
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  capnp::HttpOverCapnpFactory& peerHttpOverCapnpFactory;
  capnp::ByteStreamFactory& byteStreamFactory;
  kj::TaskSet tasks;

  void taskFailed(kj::Exception&& exception) override;
};

}  // namespace workerd
