# Copyright (c) 2017-2022 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

@0xf7958855f6746344;

using Cxx = import "/capnp/c++.capnp";
$Cxx.namespace("workerd::rpc");
# We do not use `$Cxx.allowCancellation` because runAlarm() currently depends on blocking
# cancellation.

using import "/capnp/compat/http-over-capnp.capnp".HttpMethod;
using import "/capnp/compat/http-over-capnp.capnp".HttpService;
using import "/capnp/compat/byte-stream.capnp".ByteStream;
using import "/workerd/io/outcome.capnp".EventOutcome;
using import "/workerd/io/script-version.capnp".ScriptVersion;
using import "/workerd/io/trace.capnp".TagValue;
using import "/workerd/io/trace.capnp".UserSpanData;
using import "/workerd/io/trace.capnp".SpanStatus;
using import "/workerd/io/frankenvalue.capnp".Frankenvalue;

# A 128-bit trace ID used to identify traces.
struct TraceId {
  high @0 :UInt64;
  low @1 :UInt64;
}

# TLS metadata associated with a logical socket. Presence of this struct indicates that the
# transport reported TLS, even when none of its optional fields are set (e.g. a ClientHello
# without SNI).
struct SocketTlsInfo {
  sni @0 :Text;
  # Unverified server name offered in the client's TLS ClientHello.
}

# W3C trace flags from an upstream traceparent.
# Bit 0 = sampled. Only meaningful when set to a value.
# When the field is missing or the union is unset, no upstream sampling decision
# was made and the tail worker should make its own sampling decision.
struct TraceFlags {
  value :union {
    unset @0 :Void;
    set @1 :UInt8;
  }
}

# InvocationSpanContext used to identify the current tracing context. Only used internally so far.
struct InvocationSpanContext {
  # The 128-bit ID uniquely identifying a trace.
  traceId @0 :TraceId;
  # The 128-bit ID identifying a worker stage invocation within a trace.
  invocationId @1 :TraceId;
  # The 64-bit span ID identifying an individual span within a worker stage invocation.
  spanId @2 :UInt64;
  # W3C trace flags.
  traceFlags @3 :TraceFlags;
}

# Span context for a tail event – this is provided for each tail event.
struct SpanContext {
  # The 128-bit ID uniquely identifying a trace.
  traceId @0 :TraceId;
  # spanId in which this event is handled
  # for Onset and SpanOpen events this would be the parent span id
  # for Outcome and SpanClose these this would be the span id of the opening Onset and SpanOpen events
  # For Hibernate and Mark this would be the span under which they were emitted.
  # This is only empty if:
  #  1. This is an Onset event
  #  2. We are not inheriting any SpanContext. (e.g. this is a cross-account service binding or a new top-level invocation)
  info :union {
    empty @1 :Void;
    spanId @2 :UInt64;
  }
  # W3C trace flags.
  traceFlags @3 :TraceFlags;
}

struct Trace @0x8e8d911203762d34 {
  logs @0 :List(Log);
  struct Log {
    timestampNs @0 :Int64;

    logLevel @1 :Level;
    enum Level {
      debug @0 $Cxx.name("debug_");  # avoid collision with macro on Apple platforms
      info @1;
      log @2;
      warn @3;
      error @4;
    }

    message @2 :Text;

    errorInfo @3 :List(ErrorInfoSlot);
    # Per-argument structured Error fields for the console call that produced this
    # log. The list is positional: slot `i` corresponds to the i-th argument of the
    # originating `console.*` call. Slots whose argument was not a native Error are
    # encoded as `none`. The field is absent entirely (zero-length list on the wire)
    # when none of the arguments was a native Error.
    #
    # The stringified form of the arguments remains in `message` unchanged for
    # backwards compatibility.

    truncated @4 :Bool;
    # True if `message` was truncated because it exceeded the maximum trace size. When set, the
    # streaming tail worker receives `message` as a raw string rather than parsed JSON, since a
    # truncated payload is no longer valid JSON.
  }

  struct ErrorInfo {
    # Mirrors the shape of `Exception` below, but is attached to a Log entry rather
    # than being a standalone trace item. No timestamp: the containing Log already
    # carries `timestampNs`.
    name @0 :Text;
    message @1 :Text;
    stack @2 :Text;
  }

  struct ErrorInfoSlot {
    # One slot in the per-argument errorInfo list. `info` is set when the
    # corresponding console argument was a native Error; `none` otherwise.
    union {
      none @0 :Void;
      info @1 :ErrorInfo;
    }
  }

  obsolete26 @26 :List(UserSpanData);
  # spans are unavailable in full trace objects.

  exceptions @1 :List(Exception);
  struct Exception {
    timestampNs @0 :Int64;
    name @1 :Text;
    message @2 :Text;
    stack @3 :Text;
    code :union {
      none @4 :Void;
      text @5 :Text;
      number @6 :Float64;
    }
  }

  outcome @2 :EventOutcome;
  scriptName @4 :Text;
  scriptVersion @19 :ScriptVersion;
  scriptId @23 :Text;

  eventTimestampNs @5 :Int64;

  eventInfo :union {
    none @3 :Void;
    fetch @6 :FetchEventInfo;
    jsRpc @21 :JsRpcEventInfo;
    scheduled @7 :ScheduledEventInfo;
    alarm @9 :AlarmEventInfo;
    queue @15 :QueueEventInfo;
    custom @13 :CustomEventInfo;
    email @16 :EmailEventInfo;
    trace @18 :TraceEventInfo;
    hibernatableWebSocket @20 :HibernatableWebSocketEventInfo;
    connect @29 :ConnectEventInfo;
    onHibernate @31 :OnHibernateEventInfo;
  }
  struct FetchEventInfo {
    method @0 :HttpMethod;
    url @1 :Text;
    cfJson @2 :Text;
    # Empty string indicates missing cf blob
    headers @3 :List(Header);
    struct Header {
      name @0 :Text;
      value @1 :Text;
    }
    methodName @4 :Text;
    # The method's name, if `method` is `other`. Null otherwise.
  }

  struct JsRpcEventInfo {
    methodName @0 :Text;
  }

  struct ConnectEventInfo {
  }

  struct ScheduledEventInfo {
    scheduledTime @0 :Float64;
    cron @1 :Text;
  }

  struct AlarmEventInfo {
    scheduledTimeMs @0 :Int64;
  }

  struct OnHibernateEventInfo {
    # A Durable Object's onHibernate handler.
    reason @0 :Reason;

    enum Reason {
      # Why the Durable Object is hibernating, as passed to its onHibernate handler.
      inactive @0;
      codeUpdated @1;
      system @2;
    }
  }

  struct QueueEventInfo {
    queueName @0 :Text;
    batchSize @1 :UInt32;
  }

  struct EmailEventInfo {
    mailFrom @0 :Text;
    rcptTo @1 :Text;
    rawSize @2 :UInt32;
  }

  struct TracePreviewInfo {
    id @0 :Text;
    slug @1 :Text;
    name @2 :Text;
  }

  struct TraceEventInfo {
    struct TraceItem {
      scriptName @0 :Text;
    }

    traces @0 :List(TraceItem);
  }

  struct HibernatableWebSocketEventInfo {
    type :union {
      message @0 :Void;
      close :group {
        code @1 :UInt16;
        wasClean @2 :Bool;
      }
      error @3 :Void;
    }
  }

  struct CustomEventInfo {}

  response @8 :FetchResponseInfo;
  struct FetchResponseInfo {
    statusCode @0 :UInt16;
  }

  cpuTime @10 :UInt64;
  wallTime @11 :UInt64;

  dispatchNamespace @12 :Text;
  scriptTags @14 :List(Text);

  entrypoint @22 :Text;
  preview @30 :TracePreviewInfo;
  durableObjectId @27 :Text;
  tailAttributes @28 :List(Attribute);

  diagnosticChannelEvents @17 :List(DiagnosticChannelEvent);
  struct DiagnosticChannelEvent {
    timestampNs @0 :Int64;
    channel @1 :Text;
    message @2 :Data;
  }

  # Indicates how many tail stream events were dropped in total.
  struct DroppedEvents {
    count @0 :UInt32;
  }

  struct StreamDiagnosticsEvent {
    # In the future, we plan to support several types of events here, for now only the dropped
    # events diagnostic is supported.
    diagnostic :union {
      undefined @0 :Void;
      droppedEvents @1 :DroppedEvents;
    }
  }

  truncated @24 :Bool;
  # Indicates that the trace was truncated due to reaching the maximum size limit.

  enum ExecutionModel {
    stateless @0;
    durableObject @1;
    workflow @2;
  }
  executionModel @25 :ExecutionModel;
  # the execution model of the worker being traced. Can be stateless for a regular worker,
  # durableObject for a DO worker or workflow for the upcoming Workflows feature.

  # =====================================================================================
  # Additional types for streaming tail workers

  struct Attribute {
    # An Attribute mark is used to add detail to a span over its lifetime.
    # The Attribute struct can also be used to provide arbitrary additional
    # properties for some other structs.
    # Modeled after https://opentelemetry.io/docs/concepts/signals/traces/#attributes
    name @0 :Text;
    value @1 :List(TagValue);
  }

  struct Return {
    # A Return mark is used to mark the point at which a span operation returned
    # a value. For instance, when a fetch subrequest response is received, or when
    # the fetch handler returns a Response. Importantly, it does not signal that the
    # span has closed, which may not happen for some period of time after the return
    # mark is recorded (e.g. due to things like waitUntils or waiting to fully ready
    # the response body payload, etc). Not all spans will have a Return mark.
    info :union {
      empty @0 :Void;
      fetch @1 :FetchResponseInfo;
    }
  }

  struct SpanOpen {
    # Marks the opening of a child span within the streaming tail session.
    operationName @0 :Text;
    spanId @1 :UInt64;
    # id for the span being opened by this SpanOpen event.
    info :union {
      empty @2 :Void;
      custom @3 :List(Attribute);
      fetch @4 :FetchEventInfo;
      jsRpc @5 :JsRpcEventInfo;
    }
  }

  struct SpanClose {
    # Marks the closing of a child span within the streaming tail session.
    # Once emitted, no further mark events should occur within the closed
    # span.
    outcome @0 :EventOutcome;
  }

  struct SpanUpdate {
    # Updates mutable span properties over the span's lifetime.
    info :union {
      name @0 :Text;
      status @1 :SpanStatus;
    }
  }

  struct SpanLink {
    context @0 :SpanContext;
    attributes @1 :List(Attribute);
    droppedAttributesCount @2 :UInt32;
  }

  struct SpanLinks {
    links @0 :List(SpanLink);
  }

  struct Onset {
    # The Onset and Outcome event types are special forms of SpanOpen and
    # SpanClose that explicitly mark the start and end of the root span.
    # A streaming tail session will always begin with an Onset event, and
    # always end with an Outcome event.
    executionModel @0 :ExecutionModel;
    scriptName @1 :Text;
    scriptVersion @2 :ScriptVersion;
    dispatchNamespace @3 :Text;
    scriptId @4 :Text;
    scriptTags @5 :List(Text);
    entryPoint @6 :Text;
    preview @10 :TracePreviewInfo;
    durableObjectId @11 :Text;

    struct Info { union {
      fetch @0 :FetchEventInfo;
      jsRpc @1 :JsRpcEventInfo;
      scheduled @2 :ScheduledEventInfo;
      alarm @3 :AlarmEventInfo;
      queue @4 :QueueEventInfo;
      email @5 :EmailEventInfo;
      trace @6 :TraceEventInfo;
      hibernatableWebSocket @7 :HibernatableWebSocketEventInfo;
      connect @9 :ConnectEventInfo;
      onHibernate @10 :OnHibernateEventInfo;
      custom @8 :CustomEventInfo;
    }
    }
    info @7: Info;
    spanId @8: UInt64;
    # id for the span being opened by this Onset event.
    attributes @9 :List(Attribute);
  }

  struct Outcome {
    outcome @0 :EventOutcome;
    cpuTime @1 :UInt64;
    wallTime @2 :UInt64;
  }

  struct TailEvent {
    # A streaming tail worker receives a series of Tail Events. Tail events always occur within an
    # InvocationSpanContext. The first TailEvent delivered to a streaming tail session is always an
    # Onset. The final TailEvent delivered is always an Outcome. Between those can be any number of
    # SpanOpen, SpanUpdate, SpanClose, and Mark events. Every SpanOpen *must* be associated with a
    # SpanClose unless the stream was abruptly terminated.
    # Inherited spanContext for this event.
    spanContext @0: SpanContext;
    # invocation id of the currently invoked worker stage.
    # invocation id will always be unique to every Onset event and will be the same until the Outcome event.
    invocationId @1: TraceId;
    # time for the tail event. This will be provided as I/O time from the perspective of the tail worker.
    timestampNs @2 :Int64;
    # unique sequence identifier for this tail event, starting at zero.
    sequence @3 :UInt32;
    event :union {
      onset @4 :Onset;
      outcome @5 :Outcome;
      spanOpen @6 :SpanOpen;
      spanClose @7 :SpanClose;
      attribute @8 :List(Attribute);
      return @9 :Return;
      diagnosticChannelEvent @10 :DiagnosticChannelEvent;
      exception @11 :Exception;
      log @12 :Log;
      streamDiagnostics @13 :StreamDiagnosticsEvent;
      spanUpdate @14 :SpanUpdate;
      spanLinks @15 :SpanLinks;
    }
  }
}

struct SendTracesRun @0xde913ebe8e1b82a5 {
  outcome @0 :EventOutcome;
}

struct ScheduledRun @0xd98fc1ae5c8095d0 {
  outcome @0 :EventOutcome;

  retry @1 :Bool;
}

struct AlarmRun @0xfa8ea4e97e23b03d {
  outcome @0 :EventOutcome;

  retry @1 :Bool;
  retryCountsAgainstLimit @2 :Bool = true;
  errorDescription @3 :Text;

  deduplicated @4 :Bool;
  # True if this delivery waited for another delivery of the alarm for the same scheduled time,
  # rather than running the handler itself.
}

struct QueueMessage @0x944adb18c0352295 {
  id @0 :Text;
  timestampNs @1 :Int64;
  data @2 :Data;
  contentType @3 :Text;
  attempts @4 :UInt16;
}

struct QueueRetryBatch {
  retry @0 :Bool;
  union {
    undefined @1 :Void;
    delaySeconds @2 :Int32;
  }
}

struct QueueRetryMessage {
  msgId @0 :Text;
  union {
    undefined @1 :Void;
    delaySeconds @2 :Int32;
  }
}

struct QueueResponse @0x90e98932c0bfc0de {
  outcome @0 :EventOutcome;
  ackAll @1 :Bool;
  retryBatch @2 :QueueRetryBatch;
  # Retry options for the batch.
  explicitAcks @3 :List(Text);
  # List of Message IDs that were explicitly marked as acknowledged.
  retryMessages @4 :List(QueueRetryMessage);
  # List of retry options for messages that were explicitly marked for retry.
}

struct MessageBatchMetrics {
  backlogCount @0 :Float64;
  # Number of messages remaining in the queue backlog.
  backlogBytes @1 :Float64;
  # Total bytes of messages remaining in the queue backlog.
  oldestMessageTimestamp @2 :Float64;
  # Timestamp (ms since epoch) of the oldest message in the queue.
}

struct MessageBatchMetadata {
  metrics @0 :MessageBatchMetrics;
  # Best effort queue metrics at the time the batch was dispatched.
}

struct HibernatableWebSocketEventMessage {
  payload :union {
    text @0 :Text;
    data @1 :Data;
    close :group {
      code @2 :UInt16;
      reason @3 :Text;
      wasClean @4 :Bool;
    }
    error @5 :Text;
    # TODO(someday): This could be an Exception instead of Text.
  }
  websocketId @6: Text;
  eventTimeoutMs @7: UInt32;
}

struct HibernatableWebSocketResponse {
  outcome @0 :EventOutcome;
}

interface HibernatableWebSocketEventDispatcher {
  hibernatableWebSocketEvent @0 (message: HibernatableWebSocketEventMessage )
      -> (result :HibernatableWebSocketResponse);
  # Run a hibernatable websocket event
}

enum SerializationTag {
  # Tag values for all serializable types supported by the Workers API.

  invalid @0;
  # Not assigned to anything. Reserved to make things less weird if a zero-valued tag gets written
  # by accident.

  jsRpcStub @1;

  writableStream @2;
  readableStream @3;

  headers @4;
  request @5;
  response @6;

  domException @7;
  domExceptionV2 @8;
  # Written by the C++ DOMException class that V8's has replaced, and still read, since values
  # written with them may persist. Keep in sync with SERIALIZATION_TAG_DOM_EXCEPTION_V1 and
  # SERIALIZATION_TAG_DOM_EXCEPTION_V2 in /src/workerd/jsg/ser.h.

  abortSignal @9;

  nativeError @10;
  # A JavaScript native error, such as Error, TypeError, etc. These are typically
  # not handled as host objects in V8 but we handle them as such in workers in
  # order to preserve additional information that we may attach to them.

  serviceStub @11;
  # A ServiceStub aka Fetcher aka Service Binding.
  #
  # Such stubs are different from jsRpcStub in that they don't point to a single live object, but
  # instead represent a service that can be instantiated anywhere. This means that they can be
  # passed around the world and instantiated in a different location, as well as persisted in
  # long-term storage.
  #
  # Also because of all this, service stubs can be embedded in the `env` and `ctx.props` of other
  # Workers. Regular RPC stubs cannot.

  actorClass @12;
  # An actor class reference, aka DurableObjectClass. Can be used to instantiate a facet.
  #
  # Similar to serviceStub, this refers to the entrypoint of a Worker that can be instantiated
  # anywhere and any time, and thus can be persisted and used in `env` and `ctx.props`, etc.

  r2Bucket @13;
  # An R2 bucket binding, backed by a subrequest channel. Only deserialized (e.g. from `ctx.props`);
  # cannot be serialized out of an isolate.

  kvNamespace @14;
  # A KV namespace binding, backed by a subrequest channel. Only deserialized (e.g. from
  # `ctx.props`); cannot be serialized out of an isolate.

  blob @15;
  # A Blob, serialized as its MIME type followed by its raw bytes.

  socket @16;
  # A transferred Socket. Serialized as socket metadata (see External.socket) followed by its
  # readable and writable streams, which are emitted as separate readableStream/writableStream
  # externals.

  wrappedBinding @17;
  # A "wrapped binding": an application-level object (e.g. a D1Database) implemented in TypeScript
  # inside the runtime that wraps a single inner service stub. Serializes as the inner stub's
  # payload (per `serviceStub`) followed by the wrapper module name. See api/wrapped-binding.{h,c++}.
  durableObjectSnapshot @18;
  # A Durable Object storage snapshot handle transferred over RPC.

  emailMessage @19;
  # An EmailMessage (the `cloudflare:email` class): envelope sender and recipient followed by the
  # raw message body as a readableStream. Implemented upstream of workerd; the tag is allocated here
  # so that every embedder agrees on the wire value.

  r2Checksums @20;
  # Checksums attached to an R2 object.

  r2Object @21;
  # R2 object metadata without a body.

  r2ObjectBody @22;
  # R2 object metadata with a transferred body stream.

  jsSerializable @23;
  # An instance of a class implemented in JavaScript by the runtime: its "module:Export"
  # deserializeInfo, with its data following the top-level value.
  # Keep in sync with jsg::SERIALIZATION_TAG_JS_SERIALIZABLE in /src/workerd/jsg/ser.h, which
  # describes the format.

  domExceptionV3 @24;
  quotaExceededError @25;
  # V8's DOMException and QuotaExceededError: their name, message, stack, a QuotaExceededError's
  # amounts, and, with enhanced error serialization, their other own properties. Keep in sync with
  # jsg::SERIALIZATION_TAG_DOM_EXCEPTION_V3 and jsg::SERIALIZATION_TAG_QUOTA_EXCEEDED_ERROR in
  # /src/workerd/jsg/ser.h, which describes the format.
}

enum StreamEncoding {
  # Specifies the internal content-encoding of a ReadableStream or WritableStream. This serves an
  # optimization which is not visible to the app: if we end up hooking up streams so that a source
  # is pumped to a sink that has the same encoding, we can avoid a decompression/recompression
  # round trip. However, if the application reads/writes raw bytes, then we must decode/encode
  # them under the hood.

  identity @0;
  gzip @1;
  brotli @2;
}

interface Handle {
  # Type with no methods, but something happens when you drop it.
}

struct JsValue {
  # A serialized JavaScript value being passed over RPC.

  v8Serialized @0 :Data;
  # JS value that has been serialized for network transport.

  externals @1 :List(External);
  # The serialized data may contain "externals" -- references to external resources that cannot
  # simply be serialized. If so, they are placed in this separate list of externals.
  #
  # (We could also call these "capabilities", but that word is pretty overloaded already.)

  struct External {
    struct DurableObjectSnapshot {
      capability @0 :Capability;
    }

    struct EmailFwdr {
      capability @0 :Capability;
    }

    enum SecureTransport {
      # Security transport mode for a transferred Socket. Mirrors api::SecureTransportKind.
      off @0;
      starttls @1;
      on @2;
    }

    union {
      invalid @0 :Void;
      # Invalid default value to reduce confusion if an External wasn't initialized properly.
      # This should never appear in a real JsValue.

      rpcTarget :group {
        # An object that can be called over RPC. Deserialized as RpcStub.

        cap @1 :JsRpcTarget;
        # Live capability to the target.

        union {
          channelToken @14 :Data;
          # Optional: A channel token which can be restored to get this same RpcStub again. Most
          # stubs don't have this, but if the stub was created by `ctx.restore()` then it will have
          # an attached token. This makes it possible to store the stub in long-term storage, e.g.
          # in Durable Object KV storage.

          delayedChannelToken @15 :ExternalPusher.DelayedChannelToken;
          # Like `delayedSubrequestChannelToken` below, but the token is for an RpcChannel.
        }
      }

      writableStream :group {
        # A WritableStream. This is much easier to represent that ReadableStream because the bytes
        # flow from the receiver to the sender, and therefore a round trip is obviously necessary
        # before the bytes can begin flowing.

        byteStream @2 :ByteStream;
        encoding @3 :StreamEncoding;
      }

      readableStream :group {
        # A ReadableStream.

        stream @10 :ExternalPusher.InputStream;
        # A stream pushed using the destination isolate's ExternalPusher.

        encoding @4 :StreamEncoding;
        # Bytes read from the stream have this encoding.

        expectedLength :union {
          # NOTE: This is obsolete when `stream` is set. Instead, the length is passed to
          #   ExternalPusher.pushByteStream().

          unknown @5 :Void;
          known @6 :UInt64;
        }

        canceler @21 :StreamCanceler;
        # Hosted by the stream's origin. The receiver calls it when its copy of the stream is
        # canceled or released before reaching EOF. Null when the sender does not support it.

        identityLength :union {
          # Remaining decoded bytes at serialization, independently of `encoding`. Available
          # before the pushed stream resolves. Old senders leave this unknown.
          unknown @23 :Void;
          known @24 :UInt64;
        }
      }

      obsolete7 @7 :Void;

      abortSignal @11 :ExternalPusher.AbortSignal;
      # Indicates that an `AbortSignal` is being passed.

      subrequestChannelToken @8 :Data;
      actorClassChannelToken @9 :Data;
      # Encoded ChannelTokens. See channel-token.capnp.

      delayedSubrequestChannelToken @12 :ExternalPusher.DelayedChannelToken;
      delayedActorClassChannelToken @13 :ExternalPusher.DelayedChannelToken;
      # Channel tokens which will be delivered asynchronously. This is sometimes needed in cases
      # where the calling worker needs to invoke an asynchronous task to construct the channel
      # token. We do not want to delay sending the RPC (especially as this could violate ordering
      # guarantees), so instead we send it with a placeholder representing the token to be provided
      # later.

      socket :group {
        # A Socket. Like ReadableStream, this requires bi-directional stream communication.
        remoteAddress @16 :Text;
        # The remote address this socket is connected to.

        secureTransport @17 :SecureTransport;
        # Security transport mode.

        isDefaultFetchPort @18 :Bool;
        # Indicates whether the socket is connected to port 443 or 80.

        localAddress @19 :Text;
        # The local address of the socket, if known (e.g. the CONNECT authority for inbound
        # sockets). Empty for outbound sockets where no useful local address exists.

        allowHalfOpen @20 :Bool;
        # Whether the socket allows the read and write sides to close independently. When false, the
        # runtime auto-closes the write side once the read side reaches EOF, so this must be carried
        # across transfer to preserve the origin socket's half-open semantics.

        tls @26 :SocketTlsInfo;
        # TLS metadata associated with the logical socket. Presence is independent of SNI.
      }

      durableObjectSnapshot @22 :DurableObjectSnapshot;
      # Opaque capability for a Durable Object storage snapshot.

      emailFwdr @25 :EmailFwdr;
      # The capability an inbound email event carries for forward() and reply(). Defined by the
      # embedder, so the capability is opaque here.

      # TODO(soon): WebSocket, Request, Response
    }
  }

  interface ExternalPusher {
    # This object allows "pushing" external objects to a target isolate, so that they can
    # sublequently be referenced by a `JsValue.External`. This allows implementing externals where
    # the sender might need to send subsequent information to the receiver *before* the receiver
    # has had a chance to call back to request it. For example, when a ReadableStream is sent over
    # RPC, the sender will immediately start sending body bytes without waiting for a round trip.
    #
    # The key to ExternalPusher is that it constructs and returns capabilities pointing at objects
    # living directly in the target isolate's runtime. These capabilities have empty interfaces,
    # but can be passed back to the target in the `External` table of a `JsValue`. Since the
    # capabilities point to objects directly in the recipient's memory space, they can then be
    # unwrapped to obtain the underlying local object, which the recipient then uses to back the
    # external value delivered to the application.
    #
    # Typically, externals are pushed before the JsValue that uses them is sent. However, this
    # is not strictly required, as all pushable externals deserialize into an object that can wait
    # for the push as a first step. For example, if a ReadableStream is received in a JsValue
    # before pushByteStream() has been called, the resulting stream will simply wait for the push
    # as part of its first read() call. This is important as Cap'n Proto doesn't strictly guarantee
    # call ordering between calls on different capabilities, or a call vs. a return, so it's
    # difficult for the sender to guarantee that a push arrives before the JsValue that refers
    # to it.

    pushByteStream @0 (lengthPlusOne :UInt64 = 0) -> (source :InputStream, sink :ByteStream);
    # Creates a readable stream within the remote's memory space. `source` should be placed in a
    # sublequent `External` of type `readableStream`. The caller should write bytes to `sink`.
    #
    # `lengthPlusOne` is the expected length of the stream, plus 1, with zero indicating no
    # expectation. This is used e.g. when the `ReadableStream` was created with `FixedLengthStream`.
    # (The weird "plus one" encoding is used because Cap'n Proto doesn't have a Maybe. Perhaps we
    # can fix this eventually.)

    interface InputStream {
      # No methods. This will be unwrapped by the recipient to obtain the underlying local value.
    }

    pushAbortSignal @1 () -> (signal :AbortSignal, trigger :AbortTrigger);

    interface AbortSignal {
      # No methods. This can be unwrapped by the recipient to obtain a Promise<void> which
      # rejects when the signal is aborted.
    }

    pushDelayedChannelToken @2 (token :Data) -> (cap :DelayedChannelToken);
    # Use with `delayed*ChannelToken` members of `External`.
    #
    # Generally, this `push` method is actually called some time *after* the initial RPC is sent.
    # In the initial RPC, the caller fills in the `DelayedChannelToken` with a promise capability.
    # Later, when it has the final channel token, it calls `pushDelayedChannelToken()`, then
    # resolves the earlier promise to the result.

    interface DelayedChannelToken {
      # The recipient normally unwraps this to obtain the channel token passed to
      # `pushDelayedChannelToken()`.

      getToken @0 () -> (token :Data);
      # Returns the token. The recipient calls this when the capability does not unwrap to an
      # object of its own, which happens when the capability reaches it by a path that does not
      # lead back to the object it pushed. The token is no more trusted than one sent inline in
      # `subrequestChannelToken`, since the recipient validates it the same way.
    }

    # TODO(soon):
    # - Promises
  }
}

interface AbortTrigger $Cxx.allowCancellation {
  # When an `AbortSignal` is sent over RPC, the sender initiates a "stream" with this RPC interface
  # type which is later used to signal the abort. This is not really a "stream", since only one
  # message is sent. But it makes sense to model this way because the message is sent in the same
  # direction as the `JsValue` that originally transmitted the `AbortSignal` object.
  # When an `AbortSignal` is serialized, the original signal is the client, and the deserialized
  # clone is the server.

  abort @0 (reason :JsValue) -> ();
  # Allows a cloned abort signal to be triggered over RPC when the original signal is triggered.
  # `reason` is an arbitrary JavaScript value which will appear in the resulting `AbortError`s.
}

interface StreamCanceler $Cxx.allowCancellation {
  # Accompanies a `readableStream` external (see `JsValue.External.readableStream.canceler`). The
  # bytes of a transferred ReadableStream flow from the origin to the receiver over a `ByteStream`,
  # which gives the receiver no way to tell the origin that it stopped reading: the origin only
  # finds out when its next write fails, and a source that is waiting for more data never writes.
  # This interface is the return channel. The origin hosts it; the receiver calls it when its copy
  # of the stream is canceled or released before reaching EOF, and the origin then cancels its
  # underlying source. Dropping the capability without calling cancel() carries no meaning.

  cancel @0 (reason :JsValue, reasonUsesEnhancedErrorSerialization :Bool);
  # `reason` is the value the receiver's copy of the stream was canceled with, serialized, when the
  # receiver can supply one. An empty `reason` means the stream was released without one.
  #
  # `reasonUsesEnhancedErrorSerialization` is set when `reason` was serialized with enhanced error
  # serialization, which lets the origin read it without the stacks of any errors it contains.
  # V8's native error encoding restores each error's stack when read, so the origin ignores a
  # `reason` without this flag, as if the stream had been released without one.
}

interface JsRpcTarget extends(JsValue.ExternalPusher) $Cxx.allowCancellation {
  # Target on which RPC methods may be invoked.
  #
  # This is the backing capnp type for a JsRpcStub, as well as used to represent top-level RPC
  # events.
  #
  # JsRpcTarget must implement `JsValue.ExternalPusher` to allow externals to be pushed to the
  # target in advance of a call that uses them.

  struct CallParams {
    union {
      methodName @0 :Text;
      # Equivalent to `methodPath` where the list has only one element equal to this.

      methodPath @2 :List(Text);
      # Path of properties to follow from the JsRpcTarget itself to find the method being called.
      # E.g. if the application does:
      #
      #     myRpcTarget.foo.bar.baz()
      #
      # Then the path is ["foo", "bar", "baz"].
      #
      # The path can also be empty, which means that the JsRpcTarget itself is being invoked as a
      # function.
    }

    operation :union {
      callWithArgs @1 :JsValue;
      # Call the property as a function. This is a JsValue that always encodes a JavaScript Array
      # containing the arguments to the call.
      #
      # If `callWithArgs` is null (but is still the active member of the union), this indicates
      # that the argument list is empty.

      getProperty @3 :Void;
      # This indicates that we are not actually calling a method at all, but rather retrieving the
      # value of a property. RPC classes are allowed to define properties that can be fetched
      # asynchronously, although more commonly properties will be RPC targets themselves and their
      # methods will be invoked by sending a `methodPath` with more than one element. That is,
      # imagine you have:
      #
      #     myRpcTarget.foo.bar();
      #
      # This code makes a single RPC call with a path of ["foo", "bar"]. However, you could also
      # write:
      #
      #     let foo = await myRpcTarget.foo;
      #     foo.bar();
      #
      # This will make two separate calls. The first call is to "foo" and `getProperty` is used.
      # This returns a new JsRpcTarget. The second call is on that target, invoking the method
      # "bar".
    }

    resultsStreamHandler :union {
      # This union is now always of type `externalPusher`.

      obsolete4 @4 :Capability;
      # From old StreamSink approach, replaced by ExternalPusher.

      externalPusher @5 :JsValue.ExternalPusher;
      # ExternalPusher object which will push into the caller's isolate. Use this to push externals
      # that will be included in the results.
    }

    callerSpanContext @6 :SpanContext;
    # Identity of the caller's per-call `jsRpcCall` span. The callee records this as a link on its
    # own per-call span. This is needed because a single session carries many calls (e.g. calls
    # pipelined on a returned stub or promise), while the context propagated when the session was
    # opened identifies only the first call.
    #
    # Absent when the caller is not being traced.
  }

  struct CallResults {
    result @0 :JsValue;
    # The returned value.

    callPipeline @1 :JsRpcTarget;
    # Enables promise pipelining on the eventual call result. This is a JsRpcTarget wrapping the
    # result of the call, even if the result itself is a serializable object that would not
    # normally be treated as an RPC target. The caller may use this to initiate speculative calls
    # on this result without waiting for the initial call to complete (using promise pipelining).

    hasDisposer @2 :Bool;
    # If `hasDisposer` is true, the server side returned a serializable object (not a stub) with a
    # disposer (Symbol.dispose). The disposer itself is not included in the object's serialization,
    # but dropping the `callPipeline` will invoke it.
    #
    # On the client side, when an RPC returns a plain object, a disposer is added to it. In order
    # to avoid confusion, we want the server-side disposer to be invoked only after the client-side
    # disposer is invoked. To that end, when `hasDisposer` is true, the client should hold on to
    # `callPipeline` until the disposer is invoked. If `hasDisposer` is false, `callPipeline` can
    # safely be dropped immediately.

    obsolete3 @3 :Capability;
    # From old StreamSink approach, replaced by ExternalPusher.
  }

  call @0 CallParams -> CallResults;
  # Runs a Worker/DO's RPC method.
}

interface JsRpcSession {
  # Represents an ongoing JSRPC session. To cancel the session (revoking all capabilities), drop
  # this object. The `JsRpcSession` object will resolve itself to a null capability when the
  # session is complete (all stubs have been droppped); the caller can await `whenResolved()` to
  # find out when this happens.

  # Currently there are no methods. This handle exists solely to be dropped.
}

interface TailStreamTarget $Cxx.allowCancellation {
  # Interface used to deliver streaming tail events to a tail worker.
  struct TailStreamParams {
    events @0 :List(Trace.TailEvent);
  }

  struct TailStreamResults {
    stop @0 :Bool;
    # For an initial tailStream call, the stop flag indicates that the tail worker does
    # not wish to continue receiving events. If the stop field is not set, or the value
    # is false, then events will be delivered to the tail worker until stop is indicated.
  }

  report @0 TailStreamParams -> TailStreamResults;
  # Report one or more streaming tail events to a tail worker.
}

interface DatagramStream $Cxx.allowCancellation {
  send @0 (datagram :Data) -> stream;
  # Sends one datagram. Each call preserves a message boundary.

  end @1 ();
  # Signals that no more datagrams will be sent and reports errors from previous send() calls.

  abort @2 ();
  # The receive path of an outbound session failed; pending reads must reject.
}

interface TraceCompletion {
  # Has no methods. A trace sender passes one to EventDispatcher.sendTraces() or
  # tailStreamSession() and learns that the receiver no longer holds the handler's work when the
  # capability is released: the work has finished, been canceled, or been abandoned.
  #
  # The receiver holds it with the handler's request, until that request drains. For a stateless
  # receiver, that covers its waitUntil() tasks. An actor's waitUntil() tasks belong to the actor
  # rather than to one request, and a later request takes them over, so for an actor receiver the
  # capability can be released while the handler's work continues.
}

interface EventDispatcher @0xf20697475ec1752d {
  # Interface used to deliver events to a Worker's global event handlers.

  getHttpService @0 () -> (http :HttpService) $Cxx.allowCancellation;
  # Gets the HTTP interface to this worker (to trigger FetchEvents).

  sendTraces @1 (traces :List(Trace), completion :TraceCompletion)
      -> (result :SendTracesRun) $Cxx.allowCancellation;
  # Deliver a trace event to a trace worker. This always completes immediately; the trace handler
  # runs as a "waitUntil" task.
  #
  # If `completion` is set, the callee holds it until the trace handler's request has drained, so
  # the caller can tell when the handler's work is done. See TraceCompletion.

  prewarm @2 (url :Text) $Cxx.allowCancellation;

  runScheduled @3 (scheduledTime :Int64, cron :Text) -> (result :ScheduledRun)
      $Cxx.allowCancellation;
  # Runs a scheduled worker. Returns a ScheduledRun, detailing information about the run such as
  # the outcome and whether the run should be retried. This does not complete immediately.


  runAlarm @4 (scheduledTime :Int64, retryCount :UInt32) -> (result :AlarmRun);
  # Runs a worker's alarm.
  # scheduledTime is a unix timestamp in milliseconds for when the alarm should be run
  # retryCount indicates the retry count, if it's a retry. Else it'll be 0.
  # Returns an AlarmRun, detailing information about the run such as
  # the outcome and whether the run should be retried. This does not complete immediately.
  #
  # TODO(cleanup): runAlarm()'s implementation currently relies on *not* allowing cancellation.
  #   It would be cleaner to handle that inside the implementation so we could mark the entire
  #   interface (and file) with allowCancellation.

  queue @8 (messages :List(QueueMessage), queueName :Text, metadata :MessageBatchMetadata)
      -> (result :QueueResponse)
      $Cxx.allowCancellation;
  # Delivers a batch of queue messages to a worker's queue event handler. Returns information about
  # the success of the batch, including which messages should be considered acknowledged and which
  # should be retried. The optional metadata field carries queue metrics at the time the batch was
  # dispatched; it is safe for the sender to omit this field (the consumer sees it as absent).

  jsRpcSession @9 () -> (topLevel :JsRpcTarget, session :JsRpcSession) $Cxx.allowCancellation;
  # Opens a JS rpc "session". The call does not return until the session is complete.
  #
  # `topLevel` is the top-level RPC target, on which exactly one method call can be made. This
  # call should be made using pipelining to avoid a round trip at startup.
  #
  # `jsRpcSession()` returns immediately. The returned `session` capability keeps the session
  # alive. Dropping `session` cancels the session. `session` resolves itself to a null capability
  # when `topLevel` and all stubs introduced through it have been dropped; the caller may await
  # `whenResolved()` to find out when this happens.
  #
  # In C++, we use `WorkerInterface::customEvent()` to dispatch this event.

  tailStreamSession @10 (completion :TraceCompletion)
      -> (topLevel :TailStreamTarget, result :EventOutcome) $Cxx.allowCancellation;
  # Opens a streaming tail session. The call does not return until the session is complete.
  #
  # If `completion` is set, the callee holds it until the session's work, including work it
  # continues in the background after the session completes, is done. See TraceCompletion.
  #
  # `topLevel` is the top-level tail session target, on which exactly one method call can
  # be made. This call must be made using pipelining since `tailStreamSession()` won't return
  # until after the call completes. result is accessed after the session is complete.

  obsolete5 @5();
  obsolete6 @6();
  obsolete7 @7();
  # Deleted methods, do not reuse these numbers.

  abandonAlarm @11 (scheduledTimeMs :Int64) -> (storedAlarmTimeMs :Int64) $Cxx.allowCancellation;
  # Called by AlarmManager when it has given up retrying an alarm after too many counted failures.
  # The actor should clear its alarm state (ActorCache / SQLite) so that getAlarm() correctly
  # reflects that no alarm will ever fire for this scheduled time again.
  #
  # Returns the actor's current alarm time (in ms since epoch) if it differs from scheduledTimeMs,
  # indicating the user set a new alarm that should still fire. Returns 0 if the alarm was cleared
  # or no alarm was stored.

  restoreService @12 (params :Frankenvalue) -> (service :WorkerdBootstrap);
  restoreRpcStub @13 (params :Frankenvalue) -> (target :JsRpcTarget, session :JsRpcSession);
  # Call the `[restore]()` method with the given params, expecting it to return either a Fetcher
  # or an RpcStub/RpcTarget (depending on which method is used), then return a stub representing
  # that.
  #
  # These methods are only intended to be callable by a "supervisor" of whatever the
  # EventDispatcher points at. That is:
  # * A facet's "supervisor" is the parent facet.
  # * A dynamically-loaded WorkerEntrypoint's "supervisor" is the worker that loaded it.
  #
  # (At present, it is not possible to restore an actor class. Actor classes are tricky because
  # to be used to instantiate a facet, the class must be local on the parent DO's machine. But an
  # actor class created via a restore chain may end up being created somewhere entirely different,
  # particularly if the restore chain is rooted in another actor. To solve this we probably need
  # a way for dynamic workers to actually send their code back to the requesting machine, to be
  # instantiated there -- or maybe some mechanism for running "remote facets". For now, though,
  # we punt and simply don't support it.)

  udpConnect @14 (host :Text, down :DatagramStream)
      -> (up :DatagramStream, result :EventOutcome) $Cxx.allowCancellation;
  # Opens a UDP flow. `up` carries datagrams received from the peer toward the Worker, while `down`
  # carries datagrams sent by the Worker back toward the peer. The call remains pending until the
  # Worker's connect() handler completes.

  onHibernate @15 (reason :Trace.OnHibernateEventInfo.Reason) -> (result :EventOutcome)
      $Cxx.allowCancellation;
  # Runs a Durable Object's onHibernate handler, and returns its outcome. Only the actor's own
  # runtime sends this, for an instance that is retiring. In C++, we use
  # `WorkerInterface::customEvent()` with an OnHibernateCustomEvent to dispatch this event.

  openUdp @16 (host :Text, received :DatagramStream)
      -> (send :DatagramStream, maxDatagramSize :UInt32 = 65507)
      $Cxx.allowCancellation;
  # Opens an outbound UDP session. Success means the egress session is ready, not
  # that the peer has acknowledged anything. `send` owns the session; dropping it cancels
  # incoming delivery and releases the socket. Each send() is one packet, including empty Data.
  # The callee retains `received` until EOF, abort, or session teardown. Releasing it without
  # end() or abort() fails the caller's pending receives.

  # Other methods might be added to handle other kinds of events, e.g. TCP connections, or maybe
  # even native Cap'n Proto RPC eventually.
}

interface WorkerdBootstrap {
  # Bootstrap interface exposed by workerd when serving Cap'n Proto RPC.

  startEvent @0 (cfBlobJson :Text, fromPersistentStub :Bool, fromHandoff :Bool,
                 forwardedBy :Text, causedBy :List(Text), userSpanContext :SpanContext,
                 actorRetryWithinNs :UInt64)
      -> (dispatcher :EventDispatcher);
  # Start a new event. Exactly one event should be delivered to the returned EventDispatcher.
  #
  # If the event is an HTTP request, `cfBlobJson` optionally carries the JSON-encoded `request.cf`
  # object. The dispatcher will pass it through to the worker via SubrequestMetadata.
  #
  # `fromPersistentStub` is true if this event was started on a channel reconstructed from a stored
  # ("persistent") stub. The target worker re-verifies it still has the
  # `allow_irrevocable_stub_storage` compat flag enabled; if not, it rejects the event. The
  # dispatcher passes it through to the worker via SubrequestMetadata.
  #
  # `fromHandoff` and `causedBy` say which Durable Objects' work made the request, as
  # `SubrequestMetadata::fromHandoff` and `SubrequestMetadata::causedBy`.
  #
  # `forwardedBy` names the cluster node that sent the request on, as
  # `SubrequestMetadata::forwardedBy`.
  #
  # `userSpanContext`, if set, is the caller's user span and sampling decision, as
  # `SubrequestMetadata::userSpanParent`: the target's spans continue its trace. Only accepted
  # from trusted internal peers (cluster peers and intra-process multithreaded loop sessions);
  # other bootstraps ignore it.
  #
  # `actorRetryWithinNs`, if not zero, is the time in nanoseconds from when the request is sent
  # within which its caller sends it again if it fails before it reaches the actor, as
  # `SubrequestMetadata::actorRetryBy`. It is a duration rather than a point in time because the
  # two ends' clocks differ. Zero means the caller does not send it again.
}

interface WorkerdDebugPort {
  # Bootstrap interface exposed on the debug RPC port, if one is configured. This exposes access
  # to all services in the process, with the ability for the client to specify arbitrary props, so
  # this interface should be considered privileged, and should probably only be used for testing
  # purposes.
  #
  # This interface is subject to change. It is intended for use by miniflare.

  getEntrypoint @0 (service :Text, entrypoint :Text, props :Frankenvalue)
              -> (entrypoint :WorkerdBootstrap);
  # Get direct access to a stateless entrypoint.

  getActor @1 (service :Text, entrypoint :Text, actorId :Text, actorName :Text)
           -> (actor :WorkerdBootstrap);
  # Get an actor (Durable Object) stub.
  # The actorId should be a hex string for Durable Objects or a plain string for ephemeral actors.
  # A cluster peer also sends the name `idFromName()` was given, if any, as `ctx.id.name`. The
  # receiver keeps it only if it gives `actorId`, and takes an empty name as none.
}
