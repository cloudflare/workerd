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
    capnp::ByteStreamFactory& byteStreamFactory,
    kj::Maybe<capnp::HttpOverCapnpFactory&> peerHttpOverCapnpFactory)
    : timer(timer),
      entropySource(entropySource),
      headerIds(headerIds),
      httpOverCapnpFactory(httpOverCapnpFactory),
      peerHttpOverCapnpFactory(peerHttpOverCapnpFactory.orDefault(httpOverCapnpFactory)),
      byteStreamFactory(byteStreamFactory),
      tasks(*this) {}

void ThreadContext::taskFailed(kj::Exception&& exception) {
  KJ_LOG(ERROR, "ThreadContext task failed", exception);
}

}  // namespace workerd
