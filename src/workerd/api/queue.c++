// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "queue.h"

#include "util.h"

#include <workerd/api/global-scope.h>
#include <workerd/api/js-event-target.h>
#include <workerd/io/features.h>
#include <workerd/io/tracer.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/ser.h>
#include <workerd/util/mimetype.h>
#include <workerd/util/strings.h>

#include <kj/encoding.h>

#include <memory>

namespace workerd::api {

namespace {

// Header for the message format.
static constexpr kj::StringPtr HDR_MSG_FORMAT = "X-Msg-Fmt"_kj;

// The upstream service sends 0 when there is "no data" available on a timestamp field (e.g. no `oldestMessageTimestamp`).
// This method converts it to kj::none so users see `undefined`.
void clearEpochSentinel(jsg::Optional<kj::Date>& ts) {
  KJ_IF_SOME(date, ts) {
    if (date == kj::UNIX_EPOCH) {
      ts = kj::none;
    }
  }
}

// Returns a callback suitable for IoContext::awaitIo() that parses a JSON response string into
// a typed struct via the given TypeHandler, then clears the epoch sentinel on
// oldestMessageTimestamp.
//
// The returned callback captures `handler` by reference. TypeHandler instances are managed by
// the JSG type registration system and live for the lifetime of the isolate, so this is safe.
//
// getOldestMessageTimestamp: (T&) -> jsg::Optional<kj::Date>&
template <typename T>
auto parseQueueResponse(
    const jsg::TypeHandler<T>& handler, kj::StringPtr errorMsg, auto getOldestMessageTimestamp) {
  return [&handler, errorMsg, getOldestMessageTimestamp](jsg::Lock& js, kj::String text) -> T {
    auto parsed = jsg::JsValue::fromJson(js, text);
    auto result = JSG_REQUIRE_NONNULL(handler.tryUnwrap(js, parsed), Error, errorMsg, text);
    clearEpochSentinel(getOldestMessageTimestamp(result));
    return kj::mv(result);
  };
}

// Header for the message delivery delay.
static constexpr kj::StringPtr HDR_MSG_DELAY = "X-Msg-Delay-Secs"_kj;

auto buildQueueErrorMessage(
    const kj::HttpClient::Response& response, const ThreadContext::HeaderIdBundle& headerIds) {
  auto errorCode = response.headers->get(headerIds.cfQueuesErrorCode).orDefault("15000"_kj);
  auto errorCause =
      response.headers->get(headerIds.cfQueuesErrorCause).orDefault("Unknown Internal Error"_kj);

  return kj::str(errorCause, " (", errorCode, ")");
}

kj::StringPtr validateContentType(kj::StringPtr contentType) {
  auto lowerCase = toLower(contentType);
  if (lowerCase == IncomingQueueMessage::ContentType::TEXT) {
    return IncomingQueueMessage::ContentType::TEXT;
  } else if (lowerCase == IncomingQueueMessage::ContentType::BYTES) {
    return IncomingQueueMessage::ContentType::BYTES;
  } else if (lowerCase == IncomingQueueMessage::ContentType::JSON) {
    return IncomingQueueMessage::ContentType::JSON;
  } else if (lowerCase == IncomingQueueMessage::ContentType::V8) {
    return IncomingQueueMessage::ContentType::V8;
  } else {
    JSG_FAIL_REQUIRE(TypeError, kj::str("Unsupported queue message content type: ", contentType));
  }
}

struct Serialized {
  kj::Maybe<kj::OneOf<kj::String, kj::Array<kj::byte>, std::shared_ptr<v8::BackingStore>>> own;
  // Holds onto the owner of a given array of serialized data.
  kj::ArrayPtr<kj::byte> data;
  // A pointer into that data that can be directly written into an outgoing queue send, regardless
  // of its holder.
};

Serialized serializeV8(jsg::Lock& js, const jsg::JsValue& body) {
  // Use a specific serialization version to avoid sending messages using a new version before all
  // runtimes at the edge know how to read it.
  jsg::Serializer serializer(js,
      jsg::Serializer::Options{
        .version = 15,
        .omitHeader = false,
      });
  serializer.write(js, jsg::JsValue(body));
  kj::Array<kj::byte> bytes = serializer.release().data;
  Serialized result;
  result.data = bytes;
  result.own = kj::mv(bytes);
  return kj::mv(result);
}

// Control whether serialize() copies the ArrayBuffer or holds a shallow reference.
//
// send() uses DEEP_COPY, which memcpys into a kj-heap allocation.  sendBatch() uses
// SHALLOW_REFERENCE, which does not detach the buffer and observes mutations made by later
// messages' serialization before encoding the batch. DEEP_COPY detaches detachable buffers;
// sendBatch() callers can reuse their buffers after the call.
//
// SHALLOW_REFERENCE holds a raw pointer into the BackingStore.  This is safe for
// non-resizable buffers (the BackingStore shared_ptr prevents deallocation), but
// resizable buffers can have pages decommitted by resize(0) while the pointer is held.
// The SHALLOW_REFERENCE path deep-copies resizable buffers to prevent this.
//
// SHALLOW_REFERENCE for non-resizable buffers additionally aliases pkey-protected V8
// sandbox memory when MPK is enabled.  Callers MUST consume the bytes synchronously under
// the isolate lock and not hand the ArrayPtr to async I/O that runs after the lock is
// released; the I/O thread would not have the sender's pkey and the access would fault.
// sendBatch() relies on this: it base64-encodes the bytes into a fresh kj-heap buffer
// before any co_await.  New SHALLOW_REFERENCE callers must preserve this invariant or
// switch to DEEP_COPY.
enum class SerializeArrayBufferBehavior {
  DEEP_COPY,
  SHALLOW_REFERENCE,
};

Serialized serialize(jsg::Lock& js,
    const jsg::JsValue& body,
    kj::StringPtr contentType,
    SerializeArrayBufferBehavior bufferBehavior) {
  if (contentType == IncomingQueueMessage::ContentType::TEXT) {
    JSG_REQUIRE(body.isString(), TypeError,
        kj::str("Content Type \"", IncomingQueueMessage::ContentType::TEXT,
            "\" requires a value of type string, but received: ", body.typeOf(js)));

    kj::String s = body.toString(js);
    Serialized result;
    result.data = s.asBytes();
    result.own = kj::mv(s);
    return kj::mv(result);
  } else if (contentType == IncomingQueueMessage::ContentType::BYTES) {
    auto source = JSG_REQUIRE_NONNULL(body.tryCast<jsg::JsArrayBufferView>(), TypeError,
        kj::str("Content Type \"", IncomingQueueMessage::ContentType::BYTES,
            "\" requires a value of type ArrayBufferView, but received: ", body.typeOf(js)));

    if (bufferBehavior == SerializeArrayBufferBehavior::SHALLOW_REFERENCE) {
      if (source.isResizable()) {
        // Resizable buffers can have pages decommitted by resize(0) while
        // the shallow reference is held. Deep-copy to prevent OOB read.
        kj::Array<kj::byte> bytes = jsg::JsBufferSource(source).copy();
        Serialized result;
        result.data = bytes;
        result.own = kj::mv(bytes);
        return kj::mv(result);
      }
      // Retain the native allocation, not just the JS view: a later message's serialization
      // can detach the ArrayBuffer. Mutations before batch encoding remain visible.
      v8::Local<v8::ArrayBufferView> view = source;
      Serialized result;
      result.own = view->GetBuffer()->GetBackingStore();
      result.data = source.asArrayPtr();
      return kj::mv(result);
    } else {
      // DEEP_COPY: the data is held across an async boundary and read by I/O code that runs
      // without the isolate lock.  When MPK protects isolate memory, the V8 sandbox backing
      // store pages are tagged with the isolate's pkey and are inaccessible from other
      // threads, so we memcpy into an unprotected kj-heap allocation.
      //
      // Detach first when the buffer is detachable.  The copy makes detaching unnecessary
      // for our own purposes, but send() detaching its argument is observable from JS and
      // applications may depend on it.
      jsg::JsBufferSource taken(
          source.isDetachable() ? source.detachAndTake(js) : jsg::JsArrayBufferView(source));
      kj::Array<kj::byte> bytes = taken.copy();
      Serialized result;
      result.data = bytes;
      result.own = kj::mv(bytes);
      return kj::mv(result);
    }
  } else if (contentType == IncomingQueueMessage::ContentType::JSON) {
    kj::String s = body.toJson(js);
    Serialized result;
    result.data = s.asBytes();
    result.own = kj::mv(s);
    return kj::mv(result);
  } else if (contentType == IncomingQueueMessage::ContentType::V8) {
    return serializeV8(js, body);
  } else {
    JSG_FAIL_REQUIRE(TypeError, kj::str("Unsupported queue message content type: ", contentType));
  }
}

struct SerializedWithOptions {
  Serialized body;
  kj::Maybe<kj::StringPtr> contentType;
  kj::Maybe<int> delaySeconds;
};

jsg::JsValue deserialize(
    jsg::Lock& js, kj::Array<kj::byte> body, kj::Maybe<kj::StringPtr> contentType) {
  auto type = contentType.orDefault(IncomingQueueMessage::ContentType::V8);

  if (type == IncomingQueueMessage::ContentType::TEXT) {
    return js.str(body.asChars());
  } else if (type == IncomingQueueMessage::ContentType::BYTES) {
    return jsg::JsUint8Array::create(js, body);
  } else if (type == IncomingQueueMessage::ContentType::JSON) {
    return jsg::JsValue::fromJson(js, body.asChars());
  } else if (type == IncomingQueueMessage::ContentType::V8) {
    return jsg::JsValue(jsg::Deserializer(js, body.asPtr()).readValue(js));
  } else {
    JSG_FAIL_REQUIRE(TypeError, kj::str("Unsupported queue message content type: ", type));
  }
}

jsg::JsValue deserialize(jsg::Lock& js, rpc::QueueMessage::Reader message) {
  kj::StringPtr type = message.getContentType();
  if (type == "") {
    // default to v8 format
    type = IncomingQueueMessage::ContentType::V8;
  }

  if (type == IncomingQueueMessage::ContentType::TEXT) {
    return js.str(message.getData().asChars());
  } else if (type == IncomingQueueMessage::ContentType::BYTES) {
    return jsg::JsUint8Array::create(js, message.getData().asBytes());
  } else if (type == IncomingQueueMessage::ContentType::JSON) {
    return jsg::JsValue::fromJson(js, message.getData().asChars());
  } else if (type == IncomingQueueMessage::ContentType::V8) {
    return jsg::JsValue(jsg::Deserializer(js, message.getData()).readValue(js));
  } else {
    JSG_FAIL_REQUIRE(TypeError, kj::str("Unsupported queue message content type: ", type));
  }
}
}  // namespace

jsg::Promise<WorkerQueue::SendResponse> WorkerQueue::send(jsg::Lock& js,
    jsg::JsValue body,
    jsg::Optional<SendOptions> options,
    const jsg::TypeHandler<SendResponse>& responseHandler) {
  auto& context = IoContext::current();

  JSG_REQUIRE(!body.isUndefined(), TypeError, "Message body cannot be undefined");

  auto headers = kj::HttpHeaders(context.getHeaderTable());
  headers.set(kj::HttpHeaderId::CONTENT_TYPE, MimeType::OCTET_STREAM.toString());

  kj::Maybe<kj::StringPtr> contentType;
  KJ_IF_SOME(opts, options) {
    KJ_IF_SOME(type, opts.contentType) {
      auto validatedType = validateContentType(type);
      headers.addPtrPtr(HDR_MSG_FORMAT, validatedType);
      contentType = validatedType;
    }
    KJ_IF_SOME(secs, opts.delaySeconds) {
      headers.addPtr(HDR_MSG_DELAY, kj::str(secs));
    }
  }

  Serialized serialized;
  KJ_IF_SOME(type, contentType) {
    serialized = serialize(js, body, type, SerializeArrayBufferBehavior::DEEP_COPY);
  } else if (workerd::FeatureFlags::get(js).getQueuesJsonMessages()) {
    headers.addPtrPtr("X-Msg-Fmt", IncomingQueueMessage::ContentType::JSON);
    serialized = serialize(
        js, body, IncomingQueueMessage::ContentType::JSON, SerializeArrayBufferBehavior::DEEP_COPY);
  } else {
    serialized = serializeV8(js, body);
  }

  auto client = context.getHttpClient(
      subrequestChannel, true, kj::none, "queue_send"_kjc, SpanAwaitedNext::YES);
  const auto& headerIds = context.getHeaderIds();
  const auto exposeErrorCodes = workerd::FeatureFlags::get(js).getQueueExposeErrorCodes();

  static constexpr auto handleSend = [](auto outputLock, auto headers, auto serialized, auto client,
                                         auto& headerIds,
                                         bool exposeErrorCodes) -> kj::Promise<kj::String> {
    KJ_IF_SOME(lock, outputLock) {
      // For Durable Objects, defer the send until the output gate is open so we never emit a
      // message before confirmed storage writes.
      co_await lock;
    }
    auto req = client->request(
        kj::HttpMethod::POST, "https://fake-host/message"_kjc, headers, serialized.data.size());
    co_await req.body->write(serialized.data);
    auto response = co_await req.response;

    if (exposeErrorCodes) {
      JSG_REQUIRE(response.statusCode == 200, Error, buildQueueErrorMessage(response, headerIds));
    } else {
      JSG_REQUIRE(
          response.statusCode == 200, Error, kj::str("Queue send failed: ", response.statusText));
    }

    auto responseBody = co_await response.body->readAllBytes();
    co_return kj::str(responseBody.asChars());
  };

  auto promise = handleSend(context.waitForOutputLocksIfNecessary(), kj::mv(headers),
      kj::mv(serialized), kj::mv(client), headerIds, exposeErrorCodes);

  return context.awaitIo(js, kj::mv(promise),
      parseQueueResponse(responseHandler, "Failed to parse queue send response"_kj,
          [](SendResponse& r) -> auto& { return r.metadata.metrics.oldestMessageTimestamp; }));
}

jsg::Promise<WorkerQueue::Metrics> WorkerQueue::metrics(
    jsg::Lock& js, const jsg::TypeHandler<Metrics>& metricsHandler) {
  auto& context = IoContext::current();

  auto headers = kj::HttpHeaders(context.getHeaderTable());

  auto client = context.getHttpClient(
      subrequestChannel, true, kj::none, "queue_metrics"_kjc, SpanAwaitedNext::YES);
  auto req = client->request(
      kj::HttpMethod::GET, "https://fake-host/metrics"_kjc, headers, static_cast<uint64_t>(0));
  const auto& headerIds = context.getHeaderIds();

  static constexpr auto handleMetrics = [](auto req, auto client,
                                            auto& headerIds) -> kj::Promise<kj::String> {
    auto response = co_await req.response;

    JSG_REQUIRE(response.statusCode == 200, Error, buildQueueErrorMessage(response, headerIds));

    co_return co_await response.body->readAllText();
  };

  auto promise = handleMetrics(kj::mv(req), kj::mv(client), headerIds);

  return context.awaitIo(js, kj::mv(promise),
      parseQueueResponse(metricsHandler, "Failed to parse queue metrics response"_kj,
          [](Metrics& m) -> auto& { return m.oldestMessageTimestamp; }));
}

jsg::Promise<WorkerQueue::SendBatchResponse> WorkerQueue::sendBatch(jsg::Lock& js,
    jsg::Sequence<MessageSendRequest> batch,
    jsg::Optional<SendBatchOptions> options,
    const jsg::TypeHandler<SendBatchResponse>& responseHandler) {
  auto& context = IoContext::current();

  JSG_REQUIRE(batch.size() > 0, TypeError, "sendBatch() requires at least one message");

  size_t totalSize = 0;
  size_t largestMessage = 0;
  auto messageCount = batch.size();
  auto builder = kj::heapArrayBuilder<SerializedWithOptions>(messageCount);
  for (auto& message: batch) {
    auto body = message.body.getHandle(js);
    JSG_REQUIRE(!body.isUndefined(), TypeError, "Message body cannot be undefined");

    SerializedWithOptions item;
    KJ_IF_SOME(secs, message.delaySeconds) {
      item.delaySeconds = secs;
    }

    KJ_IF_SOME(contentType, message.contentType) {
      auto validatedType = validateContentType(contentType);
      item.contentType = validatedType;
      item.body =
          serialize(js, body, validatedType, SerializeArrayBufferBehavior::SHALLOW_REFERENCE);
    } else if (workerd::FeatureFlags::get(js).getQueuesJsonMessages()) {
      item.contentType = IncomingQueueMessage::ContentType::JSON;
      item.body = serialize(js, body, IncomingQueueMessage::ContentType::JSON,
          SerializeArrayBufferBehavior::SHALLOW_REFERENCE);
    } else {
      item.body = serializeV8(js, body);
    }

    builder.add(kj::mv(item));
    totalSize += builder.back().body.data.size();
    largestMessage = kj::max(largestMessage, builder.back().body.data.size());
  }
  auto serializedBodies = builder.finish();

  auto estimatedSize = (totalSize + 2) / 3 * 4 + messageCount * 64 + 32;
  kj::Vector<char> bodyBuilder(estimatedSize);
  bodyBuilder.addAll("{\"messages\":["_kj);
  for (size_t i = 0; i < messageCount; ++i) {
    bodyBuilder.addAll("{\"body\":\""_kj);
    bodyBuilder.addAll(kj::encodeBase64(serializedBodies[i].body.data));
    bodyBuilder.add('"');

    KJ_IF_SOME(contentType, serializedBodies[i].contentType) {
      bodyBuilder.addAll(",\"contentType\":\""_kj);
      bodyBuilder.addAll(contentType);
      bodyBuilder.add('"');
    }

    KJ_IF_SOME(delaySecs, serializedBodies[i].delaySeconds) {
      bodyBuilder.addAll(",\"delaySecs\": "_kj);
      bodyBuilder.addAll(kj::str(delaySecs));
    }

    bodyBuilder.addAll("}"_kj);
    if (i < messageCount - 1) {
      bodyBuilder.add(',');
    }
  }
  bodyBuilder.addAll("]}"_kj);
  bodyBuilder.add('\0');
  KJ_DASSERT(bodyBuilder.size() <= estimatedSize);
  kj::String body(bodyBuilder.releaseAsArray());
  KJ_DASSERT(jsg::JsValue::fromJson(js, body).isObject());

  auto client = context.getHttpClient(
      subrequestChannel, true, kj::none, "queue_send"_kjc, SpanAwaitedNext::YES);

  auto headers = kj::HttpHeaders(context.getHeaderTable());
  headers.addPtr("CF-Queue-Batch-Count"_kj, kj::str(messageCount));
  headers.addPtr("CF-Queue-Batch-Bytes"_kj, kj::str(totalSize));
  headers.addPtr("CF-Queue-Largest-Msg"_kj, kj::str(largestMessage));
  headers.set(kj::HttpHeaderId::CONTENT_TYPE, MimeType::JSON.toString());

  KJ_IF_SOME(opts, options) {
    KJ_IF_SOME(secs, opts.delaySeconds) {
      headers.addPtr(HDR_MSG_DELAY, kj::str(secs));
    }
  }

  const auto& headerIds = context.getHeaderIds();
  const auto exposeErrorCodes = workerd::FeatureFlags::get(js).getQueueExposeErrorCodes();
  static constexpr auto handleWrite = [](auto outputLock, auto headers, auto body, auto client,
                                          auto& headerIds,
                                          bool exposeErrorCodes) -> kj::Promise<kj::String> {
    KJ_IF_SOME(lock, outputLock) {
      // For Durable Objects, defer the send until the output gate is open so we never emit a
      // message before confirmed storage writes.
      co_await lock;
    }
    auto req =
        client->request(kj::HttpMethod::POST, "https://fake-host/batch"_kjc, headers, body.size());
    co_await req.body->write(body.asBytes());
    auto response = co_await req.response;

    if (exposeErrorCodes) {
      JSG_REQUIRE(response.statusCode == 200, Error, buildQueueErrorMessage(response, headerIds));
    } else {
      JSG_REQUIRE(response.statusCode == 200, Error,
          kj::str("Queue sendBatch failed: ", response.statusText));
    }

    auto responseBody = co_await response.body->readAllBytes();
    co_return kj::str(responseBody.asChars());
  };

  auto promise = handleWrite(context.waitForOutputLocksIfNecessary(), kj::mv(headers), kj::mv(body),
      kj::mv(client), headerIds, exposeErrorCodes);

  return context.awaitIo(js, kj::mv(promise),
      parseQueueResponse(responseHandler, "Failed to parse queue send response"_kj,
          [](SendBatchResponse& r) -> auto& { return r.metadata.metrics.oldestMessageTimestamp; }));
}

QueueMessage::QueueMessage(
    jsg::Lock& js, rpc::QueueMessage::Reader message, IoOwn<QueueEventResult> result)
    : id(kj::str(message.getId())),
      timestamp(message.getTimestampNs() * kj::NANOSECONDS + kj::UNIX_EPOCH),
      body(deserialize(js, message).addRef(js)),
      attempts(message.getAttempts()),
      result(kj::mv(result)) {}
// Note that we must make deep copies of all data here since the incoming Reader may be
// deallocated while JS's GC wrappers still exist.

QueueMessage::QueueMessage(
    jsg::Lock& js, IncomingQueueMessage message, IoOwn<QueueEventResult> result)
    : id(kj::mv(message.id)),
      timestamp(message.timestamp),
      body(deserialize(js, kj::mv(message.body), message.contentType).addRef(js)),
      attempts(message.attempts),
      result(kj::mv(result)) {}

jsg::JsValue QueueMessage::getBody(jsg::Lock& js) {
  return body.getHandle(js);
}

void QueueMessage::retry(jsg::Optional<QueueRetryOptions> options) {
  if (result->ackAll) {
    auto msg = kj::str("Received a call to retry() on message ", id,
        " after ackAll() was already called. "
        "Calling retry() on a message after calling ackAll() has no effect.");
    IoContext::current().logWarning(msg);
    return;
  }

  if (result->explicitAcks.contains(id)) {
    auto msg = kj::str("Received a call to retry() on message ", id,
        " after ack() was already called. "
        "Calling retry() on a message after calling ack() has no effect.");
    IoContext::current().logWarning(msg);
    return;
  }

  auto& entry = result->retries.upsert(kj::heapString(id), {});
  KJ_IF_SOME(opts, options) {
    KJ_IF_SOME(secs, opts.delaySeconds) {
      entry.value.delaySeconds = secs;
    }
  }
}

void QueueMessage::ack() {
  if (result->ackAll) {
    return;
  }

  if (result->retryBatch.retry) {
    auto msg = kj::str("Received a call to ack() on message ", id,
        " after retryAll() was already called. "
        "Calling ack() on a message after calling retryAll() has no effect.");
    IoContext::current().logWarning(msg);
    return;
  }

  if (result->retries.find(id) != kj::none) {
    auto msg = kj::str("Received a call to ack() on message ", id,
        " after retry() was already called. "
        "Calling ack() on a message after calling retry() has no effect.");
    IoContext::current().logWarning(msg);
    return;
  }
  result->explicitAcks.findOrCreate(id, [this]() { return kj::heapString(id); });
}

QueueEvent::QueueEvent(
    jsg::Lock& js, rpc::EventDispatcher::QueueParams::Reader params, IoOwn<QueueEventResult> result)
    : ExtendableEvent("queue"),
      queueName(kj::heapString(params.getQueueName())),
      result(kj::mv(result)) {
  // Note that we must make deep copies of all data here since the incoming Reader may be
  // deallocated while JS's GC wrappers still exist.
  auto incoming = params.getMessages();
  auto& context = IoContext::current();
  auto messagesBuilder = kj::heapArrayBuilder<jsg::Ref<QueueMessage>>(incoming.size());
  for (auto i: kj::indices(incoming)) {
    // Each QueueMessage gets its own owning IoOwn<QueueEventResult> via addRef so that
    // QueueEventResult outlives all JS wrappers even if QueueCustomEvent is freed first.
    auto msgResult = context.addObject(kj::addRef(*this->result));
    messagesBuilder.add(js.alloc<QueueMessage>(js, incoming[i], kj::mv(msgResult)));
  }
  messages = messagesBuilder.finish();

  // Extract metadata. If the sender didn't set the field, capnp defaults all to the zero values.
  auto m = params.getMetadata().getMetrics();
  jsg::Optional<kj::Date> oldestTimestamp;
  if (m.getOldestMessageTimestamp() != 0) {
    oldestTimestamp =
        kj::UNIX_EPOCH + static_cast<int64_t>(m.getOldestMessageTimestamp()) * kj::MILLISECONDS;
  }
  metadata = MessageBatchMetadata{
    .metrics =
        MessageBatchMetrics{
          .backlogCount = m.getBacklogCount(),
          .backlogBytes = m.getBacklogBytes(),
          .oldestMessageTimestamp = oldestTimestamp,
        },
  };
}

QueueEvent::QueueEvent(jsg::Lock& js, Params params, IoOwn<QueueEventResult> result)
    : ExtendableEvent("queue"),
      queueName(kj::mv(params.queueName)),
      metadata(kj::mv(params.metadata)),
      result(kj::mv(result)) {
  clearEpochSentinel(metadata.metrics.oldestMessageTimestamp);

  auto& context = IoContext::current();
  auto messagesBuilder = kj::heapArrayBuilder<jsg::Ref<QueueMessage>>(params.messages.size());
  for (auto i: kj::indices(params.messages)) {
    // Each QueueMessage gets its own owning IoOwn<QueueEventResult> via addRef.
    auto msgResult = context.addObject(kj::addRef(*this->result));
    auto msg = kj::mv(params.messages[i]);
    messagesBuilder.add(js.alloc<QueueMessage>(js, kj::mv(msg), kj::mv(msgResult)));
  }
  messages = messagesBuilder.finish();
}

void QueueEvent::retryAll(jsg::Optional<QueueRetryOptions> options) {
  if (result->ackAll) {
    IoContext::current().logWarning(
        "Received a call to retryAll() after ackAll() was already called. "
        "Calling retryAll() after calling ackAll() has no effect.");
    return;
  }

  result->retryBatch.retry = true;
  KJ_IF_SOME(opts, options) {
    KJ_IF_SOME(secs, opts.delaySeconds) {
      result->retryBatch.delaySeconds = secs;
    }
  }
}

void QueueEvent::ackAll() {
  if (result->retryBatch.retry) {
    IoContext::current().logWarning(
        "Received a call to ackAll() after retryAll() was already called. "
        "Calling ackAll() after calling retryAll() has no effect.");
    return;
  }
  result->ackAll = true;
}

namespace {

struct StartQueueEventResponse {
  jsg::Ref<QueueEvent> event = nullptr;
  kj::Maybe<kj::Promise<void>> exportedHandlerProm;
  bool isServiceWorkerHandler = false;
};

StartQueueEventResponse startQueueEvent(EventTarget& globalEventTarget,
    IoContext& context,
    kj::OneOf<rpc::EventDispatcher::QueueParams::Reader, QueueEvent::Params> params,
    IoOwn<QueueEventResult> result,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler,
    const jsg::TypeHandler<QueueExportedHandler>& handlerHandler) {
  jsg::Lock& js = lock;
  jsg::Ref<QueueEvent> event(nullptr);
  KJ_SWITCH_ONEOF(params) {
    KJ_CASE_ONEOF(p, rpc::EventDispatcher::QueueParams::Reader) {
      event = js.alloc<QueueEvent>(js, p, kj::mv(result));
    }
    KJ_CASE_ONEOF(p, QueueEvent::Params) {
      event = js.alloc<QueueEvent>(js, kj::mv(p), kj::mv(result));
    }
  }

  kj::Maybe<kj::Promise<void>> exportedHandlerProm;
  bool isServiceWorkerHandler = false;
  KJ_IF_SOME(h, exportedHandler) {
    auto queueHandler = KJ_ASSERT_NONNULL(handlerHandler.tryUnwrap(lock, h.self.getHandle(lock)));
    KJ_IF_SOME(f, queueHandler.queue) {
      auto promise =
          f(lock, js.alloc<QueueController>(event.addRef()),
              jsg::JsValue(h.env.getHandle(js)).addRef(js), h.getCtx(js))
              .then([event = event.addRef(), weakContext = context.getWeakRef()]() mutable {
        event->setCompletionStatus(QueueEvent::CompletedSuccessfully{});
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before queue handler completed");
        KJ_IF_SOME(t, context.getWorkerTracer()) {
          t.setReturn(context.now());
        }
      }, [event = event.addRef()](kj::Exception&& e) mutable {
        event->setCompletionStatus(QueueEvent::CompletedWithError{e.clone()});
        return kj::mv(e);
      });
      if (FeatureFlags::get(js).getQueueConsumerNoWaitForWaitUntil()) {
        exportedHandlerProm = kj::mv(promise);
      } else {
        event->waitUntil(kj::mv(promise));
      }
    } else {
      lock.logWarningOnce("Received a QueueEvent but we lack a handler for QueueEvents. "
                          "Did you remember to export a queue() function?");
      JSG_FAIL_REQUIRE(Error, "Handler does not export a queue() function.");
    }
  } else {
    isServiceWorkerHandler = true;
    auto target = JsEventTarget::from(js, globalEventTarget);
    if (target.getListenerCount(js, "queue"_kj) == 0) {
      lock.logWarningOnce("Received a QueueEvent but we lack an event listener for queue events. "
                          "Did you remember to call addEventListener(\"queue\", ...)?");
      JSG_FAIL_REQUIRE(Error, "No event listener registered for queue messages.");
    }
    target.dispatch(js, event.addRef());
    event->setCompletionStatus(QueueEvent::CompletedSuccessfully{});
  }

  return StartQueueEventResponse{
    kj::mv(event), kj::mv(exportedHandlerProm), isServiceWorkerHandler};
}

}  // namespace

tracing::EventInfo QueueCustomEvent::getEventInfo() const {
  kj::String queueName;
  uint32_t batchSize;
  KJ_SWITCH_ONEOF(params) {
    KJ_CASE_ONEOF(p, rpc::EventDispatcher::QueueParams::Reader) {
      queueName = kj::heapString(p.getQueueName());
      batchSize = p.getMessages().size();
    }
    KJ_CASE_ONEOF(p, QueueEvent::Params) {
      queueName = kj::heapString(p.queueName);
      batchSize = p.messages.size();
    }
  }

  return tracing::QueueEventInfo(kj::mv(queueName), batchSize);
}

kj::Promise<WorkerInterface::CustomEvent::Result> QueueCustomEvent::run(
    kj::Own<IoContext_IncomingRequest> incomingRequest,
    kj::Maybe<kj::StringPtr> entrypointName,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    Frankenvalue props,
    kj::TaskSet& waitUntilTasks,
    bool isDynamicDispatch) {
  // This method has three main chunks of logic:
  // 1. Do all necessary setup work. This starts right below this comment.
  // 2. Call into the worker's queue event handler.
  // 3. Wait on the necessary portions of the worker's code to complete.
  incomingRequest->delivered("queue"_kj);
  auto& context = incomingRequest->getContext();

  // This vestigial type used to hold more than just this bool.
  // TODO(cleanup): There's probably a better way to pass this bool through.
  struct QueueEventHolder: public kj::Refcounted {
    bool isServiceWorkerHandler = false;
  };
  auto queueEventHolder = kj::refcounted<QueueEventHolder>();

  // 2. This is where we call into the worker's queue event handler
  auto runProm = context.run(
      [self = kj::addRef(*this), entrypointName = entrypointName,
          queueEvent = kj::addRef(*queueEventHolder), versionInfo = kj::mv(versionInfo),
          props = kj::mv(props), access = incomingRequest->getAccess(),
          isDynamicDispatch](Worker::Lock& lock, IoContext& context) mutable -> kj::Promise<void> {
    jsg::AsyncContextFrame::StorageScope traceScope = context.makeAsyncTraceScope(lock);
    jsg::AsyncContextFrame::StorageScope userTraceScope = context.makeUserAsyncTraceScope(lock);

    auto& typeHandler = lock.getWorker().getIsolate().getApi().getQueueTypeHandler(lock);
    // Pass an owning IoOwn<QueueEventResult> (via addRef) so that QueueEventResult stays
    // alive as long as the JSG QueueEvent/QueueMessage wrappers exist, even after
    // QueueCustomEvent is destroyed. This prevents a use-after-free under Durable Objects
    // where the IoContext outlives individual queue dispatches.
    auto startResp = startQueueEvent(lock.getGlobalScope(), context, kj::mv(self->params),
        context.addObject(kj::addRef(*self->result)), lock,
        lock.getExportedHandler(entrypointName, kj::mv(versionInfo), kj::mv(props),
            context.getActor(), kj::mv(access), isDynamicDispatch),
        typeHandler);
    queueEvent->isServiceWorkerHandler = startResp.isServiceWorkerHandler;

    KJ_IF_SOME(p, startResp.exportedHandlerProm) {
      return kj::mv(p);
    } else {
      return kj::READY_NOW;
    }
  });

  // 3. Now that we've (asynchronously) called into the event handler, wait on all necessary async
  // work to complete. This logic is split into two completely separate code paths depending on
  // whether the queueConsumerNoWaitForWaitUntil compatibility flag is enabled.
  // * In the enabled path, the queue event can be considered complete as soon as the event handler
  //   returns and the promise that it returns (if any) has resolved.
  // * In the disabled path, the queue event isn't complete until all waitUntil'ed promises resolve.
  //   This was how Queues originally worked, but made for a poor user experience.
  auto compatFlags = context.getWorker().getIsolate().getApi().getFeatureFlags();
  if (compatFlags.getQueueConsumerNoWaitForWaitUntil()) {
    // The user has opted in to only waiting on their event handler rather than all waitUntil'd
    // promises.
    auto timeoutPromise = context.getLimitEnforcer().limitScheduled();
    // Start invoking the queue handler. The promise chain here is intended to mimic the behavior of
    // finishScheduled, but only waiting on the promise returned by the event handler rather than on
    // all waitUntil'ed promises.
    auto outcome = co_await runProm
                       .then([]() mutable -> kj::Promise<EventOutcome> { return EventOutcome::OK; })
                       .catch_([weakIoctx = context.getWeakRef()](kj::Exception&& e) {
      // If any exceptions were thrown, mark the outcome accordingly.
      weakIoctx->runIfAlive([&e](IoContext& context) { context.getMetrics().reportFailure(e); });
      return EventOutcome::EXCEPTION;
    })
                       .exclusiveJoin(timeoutPromise.then([] {
      // Join everything against a timeout to ensure queue handlers can't run forever.
      return EventOutcome::EXCEEDED_WALL_TIME;
    })).exclusiveJoin(context.onAbort().then([] {
      // Also handle anything that might cause the worker to get aborted.
      // This is a change from the outcome we returned on abort before the compat flag, but better
      // matches the behavior of fetch() handlers and the semantics of what's actually happening.
      // abortFulfiller should only ever be rejected instead of being fulfilled, return an
      // internalError outcome if it does happen
      return EventOutcome::INTERNAL_ERROR;
    }, [weakIoctx = context.getWeakRef()](kj::Exception&& e) {
      weakIoctx->runIfAlive([&e](IoContext& context) { context.getMetrics().reportFailure(e); });
      return EventOutcome::EXCEPTION;
    }));

    if (outcome == EventOutcome::OK && queueEventHolder->isServiceWorkerHandler) {
      // HACK: For service-worker syntax, we effectively ignore the compatibility flag and wait
      // for all waitUntil tasks anyway, since otherwise there's no way to do async work from an
      // event listener callback.
      // It'd be nicer if we could fall through to the code below for the non-compat-flag logic in
      // this case, but we don't even know if the worker uses service worker syntax until after
      // runProm resolves, so we just copy the bare essentials here.
      auto scheduledResult = co_await incomingRequest->finishScheduled(kj::mv(incomingRequest));
      outcome = scheduledResult.outcome;
    } else {
      // We're responsible for calling drain() on the incomingRequest to ensure that waitUntil tasks
      // can continue to run in the backgound for a while even after we return a result to the
      // caller of this event. But this is only needed in this code path because in all other code
      // paths we call incomingRequest->finishScheduled(), which already takes care of waiting on
      // waitUntil tasks.
      incomingRequest = incomingRequest.attach(kj::addRef(*queueEventHolder), kj::addRef(*this));

      // If we happen to already know that a limit was exceeded, set the outcome here. If it
      // happens later during the drain, that's just too late to report. Oh well. (Note that the
      // `finishScheduled()` route already handles limit-exceeded outcomes internally.)
      KJ_IF_SOME(status, context.getLimitEnforcer().getLimitsExceeded()) {
        outcome = status;
      }

      incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
    }

    co_return WorkerInterface::CustomEvent::Result{.outcome = outcome};
  } else {
    // The user has not opted in to the new waitUntil behavior, so we need to add the queue()
    // handler's promise to the waitUntil promises and then wait on them all to finish.
    context.addWaitUntil(kj::mv(runProm));

    // We reuse the finishScheduled() method for convenience, since queues use the same wall clock
    // timeout as scheduled workers.
    auto scheduledResult = co_await incomingRequest->finishScheduled(kj::mv(incomingRequest));
    co_return WorkerInterface::CustomEvent::Result{
      .outcome = scheduledResult.outcome,
    };
  }
}

kj::Promise<WorkerInterface::CustomEvent::Result> QueueCustomEvent::sendRpc(
    capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
    capnp::ByteStreamFactory& byteStreamFactory,
    FrankenvalueHandler& frankenvalueHandler,
    rpc::EventDispatcher::Client dispatcher) {
  auto req = dispatcher.castAs<rpc::EventDispatcher>().queueRequest();
  KJ_SWITCH_ONEOF(params) {
    KJ_CASE_ONEOF(p, rpc::EventDispatcher::QueueParams::Reader) {
      req.setQueueName(p.getQueueName());
      req.setMessages(p.getMessages());
      req.setMetadata(p.getMetadata());
    }
    KJ_CASE_ONEOF(p, QueueEvent::Params) {
      req.setQueueName(p.queueName);
      auto messages = req.initMessages(p.messages.size());
      for (auto i: kj::indices(p.messages)) {
        messages[i].setId(p.messages[i].id);
        messages[i].setTimestampNs((p.messages[i].timestamp - kj::UNIX_EPOCH) / kj::NANOSECONDS);
        messages[i].setData(p.messages[i].body);
        KJ_IF_SOME(contentType, p.messages[i].contentType) {
          messages[i].setContentType(contentType);
        }
        messages[i].setAttempts(p.messages[i].attempts);
      }
      {
        auto metadataBuilder = req.initMetadata();
        auto metricsBuilder = metadataBuilder.initMetrics();
        metricsBuilder.setBacklogCount(p.metadata.metrics.backlogCount);
        metricsBuilder.setBacklogBytes(p.metadata.metrics.backlogBytes);
        KJ_IF_SOME(ts, p.metadata.metrics.oldestMessageTimestamp) {
          metricsBuilder.setOldestMessageTimestamp((ts - kj::UNIX_EPOCH) / kj::MILLISECONDS);
        }
      }
    }
  }

  return req.send().then([self = addWeakToThis()](auto resp) {
    auto& event = self.assertLive();
    auto respResult = resp.getResult();
    event.result->ackAll = respResult.getAckAll();
    auto retryBatch = respResult.getRetryBatch();
    event.result->retryBatch.retry = retryBatch.getRetry();
    if (retryBatch.isDelaySeconds()) {
      event.result->retryBatch.delaySeconds = retryBatch.getDelaySeconds();
    }

    event.result->explicitAcks.clear();
    for (const auto& msgId: respResult.getExplicitAcks()) {
      event.result->explicitAcks.insert(kj::heapString(msgId));
    }
    event.result->retries.clear();
    for (const auto& retry: respResult.getRetryMessages()) {
      auto& entry = event.result->retries.upsert(kj::heapString(retry.getMsgId()), {});
      if (retry.isDelaySeconds()) {
        entry.value.delaySeconds = retry.getDelaySeconds();
      }
    }

    return WorkerInterface::CustomEvent::Result{
      .outcome = respResult.getOutcome(),
    };
  });
}

kj::Array<QueueRetryMessage> QueueCustomEvent::getRetryMessages() const {
  auto retryMsgs = kj::heapArrayBuilder<QueueRetryMessage>(result->retries.size());
  for (const auto& entry: result->retries) {
    retryMsgs.add(QueueRetryMessage{
      .msgId = kj::heapString(entry.key), .delaySeconds = entry.value.delaySeconds});
  }
  return retryMsgs.finish();
}

kj::Array<kj::String> QueueCustomEvent::getExplicitAcks() const {
  auto ackArray = kj::heapArrayBuilder<kj::String>(result->explicitAcks.size());
  for (const auto& msgId: result->explicitAcks) {
    ackArray.add(kj::heapString(msgId));
  }
  return ackArray.finish();
}

kj::Maybe<kj::Own<jsg::Wrappable>> WorkerQueue::snapshotClone() const {
  return ownAsWrappable(kj::refcounted<WorkerQueue>(subrequestChannel));
}

}  // namespace workerd::api
