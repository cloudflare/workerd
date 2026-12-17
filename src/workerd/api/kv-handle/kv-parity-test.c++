// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests KvHandle (lib.rs) in requests of a real worker against the C++ KV binding: each script
// runs with both, and what it resolves to, the bytes its requests put on the wire, the limits they
// count against, their waits for output locks and their spans must be the same. Each subrequest
// goes through a kj::HttpClient over a pipe to a kj::HttpServer, which records what it reads.
// What scripts resolve to, reject with and throw is also compared with the TypeScript KvNamespace
// (src/per_isolate/kv) over a KvHandle.

#include <workerd/api/js-readable-stream.h>
#include <workerd/api/kv-handle/kv-handle.h>
#include <workerd/api/kv.h>
#include <workerd/api/system-streams.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/autogate.h>
#include <workerd/util/strong-bool.h>

#include <capnp/message.h>
#include <kj/compat/http.h>
#include <kj/test.h>
#include <kj/timer.h>

namespace workerd::api::kv_handle {

// Outside the anonymous namespace, which would leave the operators they define unused.
WD_STRONG_BOOL(FastJsgStruct);
WD_STRONG_BOOL(CaptureThrows);

namespace {

struct ReplyHeader {
  kj::StringPtr name;
  kj::StringPtr value;
};

// What the backend answers every request with.
struct Reply {
  uint status = 200;
  kj::StringPtr statusText = "OK"_kj;
  kj::Array<ReplyHeader> headers = kj::arr(ReplyHeader{"CF-Cache-Status"_kj, "HIT"_kj});
  kj::StringPtr body = "value"_kj;
  // Sent after `body`, once the backend's `restGate` resolves.
  kj::StringPtr rest = nullptr;
  // If set, the subrequest fails with an exception of this type and description instead of
  // reaching the backend.
  struct Failure {
    kj::Exception::Type type;
    kj::StringPtr description;
  };
  kj::Maybe<Failure> failure;

  Reply clone() const {
    return {
      .status = status,
      .statusText = statusText,
      .headers = kj::heapArray(headers.asPtr()),
      .body = body,
      .rest = rest,
      .failure = failure,
    };
  }
};

// The backend behind every channel, and what it saw.
struct Backend {
  Reply reply;
  // The bytes of each request, as the client sent them: request line, headers and body.
  kj::Vector<kj::String> requests;
  // The channel number of each numbered subrequest, and how many requests a held channel started.
  kj::Vector<uint> channels;
  uint heldChannelRequests = 0;
  // What the reply's `rest` waits for, if anything.
  kj::Maybe<kj::ForkedPromise<void>> restGate;
  // If set, called before the reply's `rest` is sent, once nothing else is left to run.
  kj::Maybe<kj::Function<void()>> beforeRest;

  kj::HttpHeaderTable table;
  kj::TimerImpl timer = kj::TimerImpl(kj::origin<kj::TimePoint>());

  // Forgets what it saw and answers with `newReply` from now on, for the next case of a test whose
  // cases share a fixture.
  void reset(Reply newReply = {}) {
    reply = kj::mv(newReply);
    requests.clear();
    channels.clear();
    heldChannelRequests = 0;
    restGate = kj::none;
    beforeRest = kj::none;
  }
};

// The server's side of the connection, which records each byte it reads.
class RecordingStream final: public kj::AsyncIoStream {
 public:
  RecordingStream(kj::Own<kj::AsyncIoStream> inner, kj::Vector<kj::byte>& wire)
      : inner(kj::mv(inner)),
        wire(wire) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = co_await inner->tryRead(buffer, minBytes, maxBytes);
    wire.addAll(kj::arrayPtr(static_cast<const kj::byte*>(buffer), amount));
    co_return amount;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return inner->write(buffer);
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return inner->write(pieces);
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return inner->whenWriteDisconnected();
  }
  void shutdownWrite() override {
    inner->shutdownWrite();
  }
  void abortRead() override {
    inner->abortRead();
  }

 private:
  kj::Own<kj::AsyncIoStream> inner;
  kj::Vector<kj::byte>& wire;
};

// Reads each request to its end, records the bytes read so far, and sends the backend's reply.
class CannedService final: public kj::HttpService {
 public:
  CannedService(Backend& backend, kj::Vector<kj::byte>& wire): backend(backend), wire(wire) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    co_await requestBody.readAllBytes();
    backend.requests.add(kj::heapString(wire.asPtr().asChars()));
    kj::HttpHeaders replyHeaders(backend.table);
    for (auto& header: backend.reply.headers) {
      replyHeaders.addPtrPtr(header.name, header.value);
    }
    auto body = backend.reply.body.asBytes();
    auto rest = backend.reply.rest.asBytes();
    auto stream = response.send(backend.reply.status, backend.reply.statusText, replyHeaders,
        static_cast<uint64_t>(body.size() + rest.size()));
    co_await stream->write(body);
    KJ_IF_SOME(gate, backend.restGate) {
      co_await gate.addBranch();
    }
    KJ_IF_SOME(hook, backend.beforeRest) {
      co_await kj::evalLast([] {});
      hook();
    }
    if (rest.size() > 0) {
      co_await stream->write(rest);
    }
  }

 private:
  Backend& backend;
  kj::Vector<kj::byte>& wire;
};

// Sends each subrequest over a connection of its own to the backend, and passes its response
// back with the response's headers in the table of the request's, which the IoContext reads with
// the ids of its own.
class WireService final: public WorkerInterface {
 public:
  explicit WireService(Backend& backend): backend(backend) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    KJ_IF_SOME(failure, backend.reply.failure) {
      kj::throwFatalException(
          kj::Exception(failure.type, __FILE__, __LINE__, kj::str(failure.description)));
    }
    auto pipe = kj::newTwoWayPipe();
    kj::Vector<kj::byte> wire;
    CannedService canned(backend, wire);
    kj::HttpServer server(backend.timer, backend.table, canned);
    auto listen = server.listenHttp(kj::heap<RecordingStream>(kj::mv(pipe.ends[1]), wire))
                      .eagerlyEvaluate(nullptr);
    auto client = kj::newHttpClient(backend.table, *pipe.ends[0]);

    auto request = client->request(method, url, headers, requestBody.tryGetLength());
    co_await requestBody.pumpTo(*request.body);
    request.body = nullptr;
    auto upstream = co_await request.response;

    auto replyHeaders = headers.cloneShallow();
    replyHeaders.clear();
    upstream.headers->forEach([&](kj::StringPtr name, kj::StringPtr value) {
      if (name != "Content-Length" && name != "Transfer-Encoding") {
        replyHeaders.addPtrPtr(name, value);
      }
    });
    auto body = response.send(
        upstream.statusCode, upstream.statusText, replyHeaders, upstream.body->tryGetLength());
    // A binding drops the body of a response it doesn't read.
    co_await upstream.body->pumpTo(*body).ignoreResult().catch_([](kj::Exception&&) {});
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_UNIMPLEMENTED("not used by these tests");
  }
  kj::Promise<void> prewarm(kj::StringPtr url) override {
    KJ_UNIMPLEMENTED("not used by these tests");
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    KJ_UNIMPLEMENTED("not used by these tests");
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    KJ_UNIMPLEMENTED("not used by these tests");
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    return event->notSupported();
  }

 private:
  Backend& backend;
};

struct ServiceChannelFactory final: public TestFixture::DummyIoChannelFactory {
  ServiceChannelFactory(TimerChannel& timer, Backend& backend)
      : DummyIoChannelFactory(timer),
        backend(backend) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    backend.channels.add(channel);
    return kj::heap<WireService>(backend);
  }

  Backend& backend;
};

// A channel that a binding holds, as one that ctx.props carries.
class HeldChannel final: public IoChannelFactory::SubrequestChannel {
 public:
  explicit HeldChannel(Backend& backend): backend(backend) {}

  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata metadata) override {
    ++backend.heldChannelRequests;
    return kj::heap<WireService>(backend);
  }
  void requireAllowsTransfer() override {}
  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage usage) override {
    KJ_UNIMPLEMENTED("not used by these tests");
  }

 private:
  Backend& backend;
};

struct Counts {
  uint checkedSubrequests = 0;
  kj::Vector<LimitEnforcer::KvOpType> kvOps;

  void reset() {
    checkedSubrequests = 0;
    kvOps.clear();
  }
};

struct FixtureOptions {
  bool typescriptStreams = false;
  kj::Maybe<Worker::Actor::Id> actorId;
  kj::Maybe<TestFixture::KvRequestCheck> kvRequestCheck;
  kj::Maybe<kj::Function<kj::Own<RequestObserver>()>> requestObserverFactory;
};

TestFixture makeFixture(
    Backend& backend, Counts& counts, CompatibilityFlags::Reader flags, FixtureOptions options) {
  return TestFixture({
    .featureFlags = flags,
    // TS_KV_NAMESPACE, under which newKvNamespaceBinding() makes the TypeScript KvNamespace.
    .autogateKeys = options.typescriptStreams
        ? kj::arr(util::AutogateKey::TS_KV_NAMESPACE, util::AutogateKey::TS_WEB_STREAMS)
        : kj::arr(util::AutogateKey::TS_KV_NAMESPACE),
    .ignoreAllAutogatesEnv = true,
    .actorId = kj::mv(options.actorId),
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&backend](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ServiceChannelFactory>(timer, backend);
  }),
    .requestObserverFactory = kj::mv(options.requestObserverFactory),
    .checkedSubrequestCount = counts.checkedSubrequests,
    .kvRequestCheck = kj::mv(options.kvRequestCheck)
                          .orDefault(TestFixture::KvRequestCheck(
                              [&counts](LimitEnforcer::KvOpType op) { counts.kvOps.add(op); })),
  });
}

struct FlagOptions {
  // fast_jsg_struct: C++ JSG makes a JSG_STRUCT from a template.
  FastJsgStruct fastJsgStruct = FastJsgStruct::NO;
  // capture_async_api_throws: what a method that returns a promise throws rejects it instead.
  CaptureThrows captureThrows = CaptureThrows::NO;
};

// Compatibility flags under which JavaScript can make a ReadableStream, with `options`.
struct Flags {
  explicit Flags(FlagOptions options = {}) {
    auto flags = message.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setFastJsgStruct(options.fastJsgStruct.toBool());
    flags.setCaptureThrowsAsRejections(options.captureThrows.toBool());
  }
  CompatibilityFlags::Reader get() {
    return message.getRoot<CompatibilityFlags>().asReader();
  }
  capnp::MallocMessageBuilder message;
};

constexpr uint CHANNEL = 7;

using MakeBinding = kj::Function<jsg::JsValue(jsg::Lock&, IoContext&)>;

kj::Array<KvAdditionalHeader> additionalHeaders() {
  return kj::arr(KvAdditionalHeader{kj::str("X-Second"), kj::str("2")},
      KvAdditionalHeader{kj::str("X-First"), kj::str("1")});
}

// A KvHandle on channel CHANNEL, configured as the C++ KV binding below is.
jsg::JsValue rustKv(jsg::Lock& js, IoContext&) {
  return newKvHandle(js, "MY_KV"_kj, additionalHeaders(), BindingChannel(CHANNEL));
}

// A KvHandle on a channel it holds, configured as a KV binding from ctx.props is: no name and no
// additional headers.
MakeBinding rustHeldKv(Backend& backend) {
  return [&backend](jsg::Lock& js, IoContext& context) {
    return newKvHandle(js, ""_kj, nullptr,
        BindingChannel(context.addObject(
            kj::Rc<IoChannelFactory::SubrequestChannel>(kj::rc<HeldChannel>(backend)))));
  };
}

jsg::JsValue wrapKv(jsg::Lock& js, jsg::Ref<KvNamespace> kv) {
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<KvNamespace>>());
  return jsg::JsValue(handler.wrap(js, kj::mv(kv)));
}

// The C++ KV binding on channel CHANNEL.
jsg::JsValue cppKv(jsg::Lock& js, IoContext&) {
  return wrapKv(js, js.alloc<KvNamespace>(kj::str("MY_KV"), additionalHeaders(), CHANNEL));
}

// The TypeScript KvNamespace over a KvHandle on channel CHANNEL, configured as the C++ KV binding
// above is, as newKvNamespaceBinding() makes it under TS_KV_NAMESPACE.
jsg::JsValue tsKv(jsg::Lock& js, IoContext&) {
  return jsg::JsValue(newKvNamespaceBinding(js, kj::str("MY_KV"), additionalHeaders(), CHANNEL));
}

MakeBinding cppHeldKv(Backend& backend) {
  return [&backend](jsg::Lock& js, IoContext& context) {
    return wrapKv(js,
        js.alloc<KvNamespace>(BindingChannel(context.addObject(
            kj::Rc<IoChannelFactory::SubrequestChannel>(kj::rc<HeldChannel>(backend))))));
  };
}

// Runs `script`, a function, with the binding `makeBinding` makes, in a request, and returns what
// its result resolves to, as a string.
kj::String runScript(TestFixture& fixture, kj::StringPtr script, MakeBinding makeBinding) {
  return fixture.runInIoContext(
      [&](const TestFixture::Environment& env) -> kj::Promise<kj::String> {
    auto& js = env.js;
    auto function = KJ_ASSERT_NONNULL(
        jsg::NonModuleScript::compile(js, script).runAndReturn(js).tryCast<jsg::JsFunction>());
    auto result = function.callNoReceiver(js, makeBinding(js, env.context));
    return env.context.awaitJs(
        js, js.toPromise(result).then(js, [](jsg::Lock& js, jsg::Value value) {
      return jsg::JsValue(value.getHandle(js)).toString(js);
    }));
  });
}

// `operation`, a function of a binding, as a script whose result describes what the operation
// threw, or what its promise resolved or rejected with, as a string: an ArrayBuffer and a
// ReadableStream as their text, and a Map or an array of entries as its entries.
kj::String described(kj::StringPtr operation) {
  return kj::str(R"js(
    (async (kv) => {
      const describe = async (value) => {
        if (value instanceof ArrayBuffer) {
          return "ArrayBuffer:" + new TextDecoder().decode(value);
        }
        if (value instanceof ReadableStream) {
          return "ReadableStream:" + await new Response(value).text();
        }
        if (value instanceof Map) {
          return "Map:" + JSON.stringify([...value]);
        }
        if (Array.isArray(value)) {
          return "Array:" + JSON.stringify(value);
        }
        return JSON.stringify(value);
      };
      // An internal error's reference is random, so it is left out.
      const error = (e) => `${String(e).replace(/reference = \w+/, "reference")}` +
          (e.retryable === undefined ? "" : `; retryable: ${e.retryable}`);
      let promise;
      try {
        promise = ()js",
      operation, R"js()(kv);
      } catch (e) {
        return "threw " + error(e);
      }
      if (!(promise instanceof Promise)) {
        return "returned " + await describe(promise);
      }
      try {
        return "resolved " + await describe(await promise);
      } catch (e) {
        return "rejected " + error(e);
      }
    })
  )js");
}

// The request a script sends, as the backend recorded it, and what the script resolved to.
struct Sent {
  kj::String wire;
  kj::String result;
};

Sent send(TestFixture& fixture, Backend& backend, kj::StringPtr script, MakeBinding makeBinding) {
  auto before = backend.requests.size();
  auto result = runScript(fixture, script, kj::mv(makeBinding));
  KJ_ASSERT(backend.requests.size() == before + 1, result);
  return {kj::mv(backend.requests.back()), kj::mv(result)};
}

// An operation of a KV binding, and the reply it is given.
struct Operation {
  kj::StringPtr name;
  kj::StringPtr script;
  kj::StringPtr reply;
  LimitEnforcer::KvOpType op;
};

kj::Array<Operation> operations() {
  return kj::arr(
      Operation{
        .name = "get"_kj,
        // A key with a space, a slash, a question mark and a lone surrogate.
        .script = R"js((kv) => kv.get("a b/c?\uD800", { cacheTtl: 60 }))js"_kj,
        .reply = "value"_kj,
        .op = LimitEnforcer::KvOpType::GET,
      },
      Operation{
        .name = "put of a string"_kj,
        .script = R"js((kv) => kv.put("key", "héllo",
            { expirationTtl: 120, metadata: { m: 1 } }))js"_kj,
        .reply = ""_kj,
        .op = LimitEnforcer::KvOpType::PUT,
      },
      Operation{
        .name = "put of bytes"_kj,
        .script = R"js((kv) => kv.put("key", new Uint8Array([0, 1, 2, 255]).subarray(1),
            { expiration: 1.9e9 }))js"_kj,
        .reply = ""_kj,
        .op = LimitEnforcer::KvOpType::PUT,
      },
      Operation{
        .name = "put of an ArrayBuffer"_kj,
        .script = R"js((kv) => kv.put("key", new Uint8Array([3, 4]).buffer))js"_kj,
        .reply = ""_kj,
        .op = LimitEnforcer::KvOpType::PUT,
      },
      Operation{
        .name = "delete"_kj,
        .script = R"js((kv) => kv.delete("a b/c\uD800()"))js"_kj,
        .reply = ""_kj,
        .op = LimitEnforcer::KvOpType::DELETE,
      },
      Operation{
        .name = "list"_kj,
        .script = R"js((kv) => kv.list({ limit: 10, prefix: "a b&c=d/€", cursor: "x/y" }))js"_kj,
        .reply = R"({"keys":[{"name":"a","metadata":"{\"m\":1}"},{"name":"b"}],)"
                 R"("list_complete":false,"cursor":"next","expiration":17})"_kj,
        .op = LimitEnforcer::KvOpType::LIST,
      },
      Operation{
        .name = "bulk get"_kj,
        // C++ ignores the third argument, the function that makes a KvHandle's Map.
        .script = R"js((kv) => kv.get(["a", "b"], { type: "json", cacheTtl: 30 },
            (entries) => new Map(entries)))js"_kj,
        .reply = R"({"a":"1","b":"2","0":"index"})"_kj,
        .op = LimitEnforcer::KvOpType::GET_BULK,
      },
      Operation{
        .name = "bulk getWithMetadata"_kj,
        .script = R"js((kv) => kv.getWithMetadata(["a"], "text",
            (entries) => new Map(entries)))js"_kj,
        .reply = R"({"a":{"value":"1","metadata":null}})"_kj,
        .op = LimitEnforcer::KvOpType::GET_BULK,
      },
      Operation{
        .name = "getWithMetadata"_kj,
        .script = R"js((kv) => kv.getWithMetadata("key", { type: "json" }))js"_kj,
        .reply = R"({"v":[1,2]})"_kj,
        .op = LimitEnforcer::KvOpType::GET_WITH,
      },
      Operation{
        .name = "list with lone surrogates"_kj,
        .script = R"js((kv) => kv.list({ prefix: "p\uD800", cursor: "\uDC00c" }))js"_kj,
        .reply = R"({"keys":[],"list_complete":true})"_kj,
        .op = LimitEnforcer::KvOpType::LIST,
      },
      Operation{
        .name = "bulk get of a type with a lone surrogate"_kj,
        .script = R"js((kv) => kv.get(["a"], { type: "t\uD800" },
            (entries) => new Map(entries)))js"_kj,
        .reply = R"({"a":"1"})"_kj,
        .op = LimitEnforcer::KvOpType::GET_BULK,
      },
      Operation{
        .name = "list of a key whose metadata holds a lone surrogate"_kj,
        .script = R"js((kv) => kv.list())js"_kj,
        // The listing's JSON escapes the lone surrogate, so the metadata's own JSON, a string of
        // the listing, holds it as itself.
        .reply = R"({"keys":[{"name":"a","metadata":"{\"m\":\"\ud800\"}"}],)"
                 R"("list_complete":true})"_kj,
        .op = LimitEnforcer::KvOpType::LIST,
      });
}

KJ_TEST("a KvHandle sends the bytes the C++ KV binding sends and resolves to what it resolves to") {
  Flags flags;
  Backend backend;
  Counts counts;
  auto fixture = makeFixture(backend, counts, flags.get(), {});
  for (auto& operation: operations()) {
    KJ_CONTEXT(operation.name);
    backend.reply.body = operation.reply;
    auto script = described(operation.script);
    auto cpp = send(fixture, backend, script, cppKv);
    auto checked = counts.checkedSubrequests;
    auto rust = send(fixture, backend, script, rustKv);
    KJ_EXPECT(rust.wire == cpp.wire, rust.wire, cpp.wire);
    KJ_EXPECT(rust.result == cpp.result, rust.result, cpp.result);
    KJ_EXPECT(cpp.result.startsWith("resolved "), cpp.result);
    // Counted against the subrequest limit, and the KV operation's, once each, as C++ counts them.
    KJ_EXPECT(counts.checkedSubrequests == checked + 1);
    KJ_ASSERT(counts.kvOps.size() >= 2);
    KJ_EXPECT(counts.kvOps.back() == operation.op);
    KJ_EXPECT(counts.kvOps[counts.kvOps.size() - 2] == operation.op);
  }
  for (auto channel: backend.channels) {
    KJ_EXPECT(channel == CHANNEL);
  }
}

KJ_TEST("a KvHandle's requests are as these bytes") {
  Flags flags;
  Backend backend;
  Counts counts;
  auto fixture = makeFixture(backend, counts, flags.get(), {});
  auto ops = operations();

  // The indexed headers first, in the table's order, then the others, in the order they were
  // added: the URL echo header, then the binding's additional headers.
  backend.reply.body = ops[0].reply;
  auto get = send(fixture, backend, described(ops[0].script), rustKv);
  KJ_EXPECT(get.wire ==
          "GET https://fake-host/a%20b%2Fc%3F%ED%A0%80?urlencoded=true&cache_ttl=60 HTTP/1.1\r\n"
          "CF-KV-FLPROD-405: https://fake-host/a%20b%2Fc%3F%ED%A0%80?urlencoded=true&cache_ttl=60\r\n"
          "X-Second: 2\r\n"
          "X-First: 1\r\n"
          "\r\n",
      get.wire);
  KJ_EXPECT(get.result == "resolved \"value\"", get.result);

  backend.reply.body = ops[1].reply;
  auto put = send(fixture, backend, described(ops[1].script), rustKv);
  KJ_EXPECT(put.wire ==
          "PUT https://fake-host/key?urlencoded=true&expiration_ttl=120 HTTP/1.1\r\n"
          "Content-Length: 6\r\n"
          "Content-Type: text/plain;charset=UTF-8\r\n"
          "CF-KV-Metadata: {\"m\":1}\r\n"
          "CF-KV-FLPROD-405: https://fake-host/key?urlencoded=true&expiration_ttl=120\r\n"
          "X-Second: 2\r\n"
          "X-First: 1\r\n"
          "\r\n"
          "h\xc3\xa9llo",
      put.wire);

  auto del = send(fixture, backend, described(ops[4].script), rustKv);
  KJ_EXPECT(del.wire ==
          "DELETE https://fake-host/a%20b%2Fc%ED%A0%80()?urlencoded=true HTTP/1.1\r\n"
          "Content-Length: 0\r\n"
          "CF-KV-FLPROD-405: https://fake-host/a%20b%2Fc%ED%A0%80()?urlencoded=true\r\n"
          "X-Second: 2\r\n"
          "X-First: 1\r\n"
          "\r\n",
      del.wire);
}

KJ_TEST("a KvHandle sends a ReadableStream body as the C++ KV binding does") {
  for (bool typescript: {false, true}) {
    KJ_CONTEXT(typescript);
    Flags flags;
    Backend backend;
    Counts counts;
    auto fixture = makeFixture(backend, counts, flags.get(), {.typescriptStreams = typescript});
    backend.reply.body = ""_kj;
    auto script = described(R"js((kv) => kv.put("key", new ReadableStream({
      start(controller) {
        controller.enqueue(new TextEncoder().encode("made in "));
        controller.enqueue(new TextEncoder().encode("JavaScript"));
        controller.close();
      },
    })))js"_kj);
    auto cpp = send(fixture, backend, script, cppKv);
    auto rust = send(fixture, backend, script, rustKv);
    KJ_EXPECT(rust.wire == cpp.wire, rust.wire, cpp.wire);
    KJ_EXPECT(rust.result == cpp.result, rust.result, cpp.result);
    // A stream of unknown length is sent chunked.
    KJ_EXPECT(rust.wire.startsWith("PUT https://fake-host/key?urlencoded=true HTTP/1.1\r\n"
                                   "Transfer-Encoding: chunked\r\n"),
        rust.wire);
    KJ_EXPECT(rust.wire.endsWith("\r\n0\r\n\r\n"), rust.wire);
  }
}

KJ_TEST("a KvHandle on a channel it holds sends the bytes the C++ KV binding sends") {
  Flags flags;
  Backend backend;
  Counts counts;
  auto fixture = makeFixture(backend, counts, flags.get(), {});
  auto ops = operations();
  for (auto i: {0, 1}) {
    backend.reply.body = ops[i].reply;
    auto script = described(ops[i].script);
    auto cpp = send(fixture, backend, script, cppHeldKv(backend));
    auto rust = send(fixture, backend, script, rustHeldKv(backend));
    KJ_EXPECT(rust.wire == cpp.wire, rust.wire, cpp.wire);
    KJ_EXPECT(rust.result == cpp.result, rust.result, cpp.result);
  }
  KJ_EXPECT(backend.channels.size() == 0);
  KJ_EXPECT(backend.heldChannelRequests == 4);
}

JsReadableStream unwrapStream(jsg::Lock& js, jsg::JsValue value) {
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStream>>());
  KJ_IF_SOME(legacy, handler.tryUnwrap(js, value)) {
    return JsReadableStream(kj::mv(legacy));
  }
  return KJ_ASSERT_NONNULL(JsReadableStream::tryUnwrapTs(js, value));
}

KJ_TEST("a KvHandle's value stream is proxied past its IoContext whole") {
  for (bool typescript: {false, true}) {
    KJ_CONTEXT(typescript);
    Flags flags;
    Backend backend;
    Counts counts;
    auto fixture = makeFixture(backend, counts, flags.get(), {.typescriptStreams = typescript});
    auto& ws = fixture.getWaitScope();
    auto gate = kj::newPromiseAndFulfiller<void>();
    backend.reply.body = "first half, "_kj;
    backend.reply.rest = "second half"_kj;
    backend.restGate = gate.promise.fork();
    auto pipe = kj::newOneWayPipe();
    auto received = pipe.in->readAllText().eagerlyEvaluate(nullptr);

    // As a handler that returns the stream as its response's body: C++ pumps it to the client,
    // and the IoContext goes once the pump becomes a deferred proxy.
    auto deferred = fixture.runInIoContext(
        [out = kj::mv(pipe.out)](
            const TestFixture::Environment& env) mutable -> kj::Promise<DeferredProxy<void>> {
      auto& js = env.js;
      auto& context = env.context;
      auto function = KJ_ASSERT_NONNULL(
          jsg::NonModuleScript::compile(js, R"js((kv) => kv.get("key", "stream"))js")
              .runAndReturn(js)
              .tryCast<jsg::JsFunction>());
      auto result = function.callNoReceiver(js, rustKv(js, context));
      auto value = context.awaitJs(js,
          js.toPromise(result).then(
              js, [](jsg::Lock&, jsg::Value value) { return kj::mv(value); }));
      return value.then([&context, out = kj::mv(out)](jsg::Value value) mutable {
        return context.run([value = kj::mv(value), out = kj::mv(out)](
                               Worker::Lock& lock, IoContext& context) mutable {
          jsg::Lock& js = lock;
          auto stream = unwrapStream(js, jsg::JsValue(value.getHandle(js)));
          return stream.pumpTo(
              js, newSystemStream(kj::mv(out), StreamEncoding::IDENTITY, context), EndStream::YES);
        });
      });
    });

    KJ_EXPECT(!IoContext::hasCurrent());
    gate.fulfiller->fulfill();
    deferred.proxyTask.wait(ws);
    auto text = received.wait(ws);
    KJ_EXPECT(text == "first half, second half", text);
  }
}

// A script, and the reply its request is given, if it sends one.
struct Case {
  kj::StringPtr script;
  Reply reply = {};
};

Reply reply(kj::StringPtr body,
    kj::Array<ReplyHeader> headers = kj::arr(ReplyHeader{"CF-Cache-Status"_kj, "HIT"_kj},
        ReplyHeader{"CF-KV-Metadata"_kj, R"({"m":1})"_kj})) {
  return {.headers = kj::mv(headers), .body = body};
}

Reply status(uint code, kj::StringPtr text) {
  return {.status = code,
    .statusText = text,
    .headers = kj::arr(ReplyHeader{"CF-Cache-Status"_kj, "MISS"_kj}),
    .body = "not this"_kj};
}

KJ_TEST("a KvHandle resolves, rejects and throws as the C++ KV binding does") {
  auto cases = kj::arr(
      // Each type of value, and the metadata and cache status that come with it.
      Case{R"js((kv) => kv.get("key"))js"_kj, reply("h\xc3\xa9llo"_kj)},
      Case{R"js((kv) => kv.get("key", "text"))js"_kj, reply("text"_kj)},
      Case{R"js((kv) => kv.get("key", "arrayBuffer"))js"_kj, reply("bytes"_kj)},
      Case{R"js((kv) => kv.get("key", { type: "stream" }))js"_kj, reply("streamed"_kj)},
      Case{R"js((kv) => kv.get("key", "json"))js"_kj, reply(R"({"a":[1]})"_kj)},
      Case{R"js((kv) => kv.getWithMetadata("key"))js"_kj, reply("value"_kj)},
      Case{R"js((kv) => kv.getWithMetadata("key", "arrayBuffer"))js"_kj,
        reply("bytes"_kj, kj::Array<ReplyHeader>())},
      // Not found, and other statuses.
      Case{R"js((kv) => kv.get("key"))js"_kj, status(404, "Not Found"_kj)},
      Case{R"js((kv) => kv.getWithMetadata("key"))js"_kj, status(410, "Gone"_kj)},
      Case{R"js((kv) => kv.get("key"))js"_kj, status(500, "Internal Server Error"_kj)},
      Case{R"js((kv) => kv.get(["a"]))js"_kj, status(503, "Unavailable"_kj)},
      Case{R"js((kv) => kv.list())js"_kj, status(404, "Not Found"_kj)},
      Case{R"js((kv) => kv.put("key", "v"))js"_kj, status(413, "Too Large"_kj)},
      Case{R"js((kv) => kv.delete("key"))js"_kj, status(404, "Not Found"_kj)},
      // Bodies that don't parse.
      Case{R"js((kv) => kv.get("key", "json"))js"_kj, reply("{"_kj)},
      Case{R"js((kv) => kv.list())js"_kj, reply("[1]"_kj)},
      // A type that isn't one, which fails once the response arrives.
      Case{R"js((kv) => kv.get("key", "blob"))js"_kj, reply("value"_kj)},
      Case{R"js((kv) => kv.get("key", 7))js"_kj, reply("value"_kj)},
      Case{R"js((kv) => kv.get("key", null))js"_kj, reply("value"_kj)},
      // Bodies of each kind, and what isn't one.
      Case{R"js((kv) => kv.put("key", 12))js"_kj, reply(""_kj)},
      Case{R"js((kv) => kv.put("key", new DataView(new ArrayBuffer(2))))js"_kj, reply(""_kj)},
      Case{R"js((kv) => kv.put("key", new SharedArrayBuffer(2)))js"_kj, reply(""_kj)},
      Case{R"js((kv) => kv.put("key", {}))js"_kj},
      Case{R"js((kv) => kv.put("key", new String("s")))js"_kj},
      // Coerced to a string, as a union with a string coerces what matches nothing else.
      Case{R"js((kv) => kv.put("key", { toString() { throw new RangeError("coerced"); } }))js"_kj},
      Case{R"js((kv) => kv.put("key", "v", { metadata: null }))js"_kj, reply(""_kj)},
      Case{R"js((kv) => kv.put("key", "v", { metadata: 1n }))js"_kj},
      // Keys KV refuses, before anything is sent.
      Case{R"js((kv) => kv.get(""))js"_kj}, Case{R"js((kv) => kv.get("."))js"_kj},
      Case{R"js((kv) => kv.put("..", "v"))js"_kj},
      Case{R"js((kv) => kv.delete("k".repeat(513)))js"_kj},
      Case{R"js((kv) => kv.getWithMetadata(""))js"_kj}, Case{R"js((kv) => kv.get(Symbol()))js"_kj},
      Case{R"js((kv) => kv.put("key", "v", { expiration: Symbol() }))js"_kj},
      Case{R"js((kv) => kv.list({ limit: 2 ** 31 }))js"_kj},
      // Arguments that fail to convert.
      Case{R"js((kv) => kv.getWithMetadata(Symbol()))js"_kj},
      Case{R"js((kv) => kv.get("key", { cacheTtl: Symbol() }))js"_kj},
      Case{R"js((kv) => kv.getWithMetadata("key", { cacheTtl: Symbol() }))js"_kj},
      // Missing arguments.
      Case{R"js((kv) => kv.get())js"_kj}, Case{R"js((kv) => kv.getWithMetadata())js"_kj},
      Case{R"js((kv) => kv.put("key"))js"_kj}, Case{R"js((kv) => kv.delete())js"_kj});
  // Without and with capture_async_api_throws. The cases of each share a fixture, which takes a
  // few hundred milliseconds to make in a debug build, its backend and counts reset between them.
  for (auto captureThrows: {CaptureThrows::NO, CaptureThrows::YES}) {
    KJ_CONTEXT(captureThrows.toBool());
    Flags flags({.captureThrows = captureThrows});
    Backend backend;
    Counts counts;
    auto fixture = makeFixture(backend, counts, flags.get(), {});
    for (auto& c: cases) {
      KJ_CONTEXT(c.script);
      backend.reset(c.reply.clone());
      counts.reset();
      auto script = described(c.script);
      auto cpp = runScript(fixture, script, cppKv);
      auto cppRequests = kj::mv(backend.requests);
      auto expectSame = [&](kj::StringPtr name, MakeBinding makeBinding) {
        backend.requests.clear();
        auto result = runScript(fixture, script, kj::mv(makeBinding));
        KJ_EXPECT(result == cpp, name, result, cpp);
        KJ_EXPECT(backend.requests.size() == cppRequests.size(), name);
      };
      expectSame("KvHandle"_kj, rustKv);
      expectSame("TypeScript"_kj, tsKv);
    }
    // The flag is in effect: list() throws what its argument's conversion throws only without it,
    // and getWithMetadata() of one key throws for an invalid key with or without it.
    backend.reset();
    auto list =
        runScript(fixture, described(R"js((kv) => kv.list({ limit: 2 ** 31 }))js"_kj), cppKv);
    KJ_EXPECT(
        list.startsWith(captureThrows == CaptureThrows::YES ? "rejected "_kj : "threw "_kj), list);
    auto invalidKey = described(R"js((kv) => kv.getWithMetadata(""))js"_kj);
    for (auto makeBinding: {cppKv, tsKv}) {
      auto result = runScript(fixture, invalidKey, makeBinding);
      KJ_EXPECT(result.startsWith("threw "_kj), result);
    }
  }
}

// `operation`, a function of a binding, as a script that defines `then` on `proto` as a function
// that logs the object a promise is resolved with, removes itself and resolves with that object.
// Its result is what was logged, then what the operation resolved to.
kj::String withThenOn(kj::StringPtr proto, kj::StringPtr operation) {
  return kj::str(R"js(
    (async (kv) => {
      const proto = )js",
      proto, R"js(;
      const describe = (value) => value instanceof Map
          ? "Map:" + JSON.stringify([...value])
          : (Array.isArray(value) ? "Array:" : "") + JSON.stringify(value);
      const logged = [];
      Object.defineProperty(proto, "then", {
        configurable: true,
        writable: true,
        value(resolve) {
          logged.push(describe(this));
          delete proto.then;
          resolve(this);
        },
      });
      try {
        const value = await ()js",
      operation, R"js()(kv);
        return "logged [" + logged.join(", ") + "], resolved " + describe(value);
      } finally {
        delete proto.then;
      }
    })
  )js");
}

KJ_TEST("a KvHandle resolves a promise with an object whose `then` a script defines only where "
        "the C++ KV binding does") {
  struct ThenCase {
    kj::StringPtr script;
    kj::StringPtr reply;
  };
  auto cases = kj::arr(ThenCase{R"js((kv) => kv.get("key"))js"_kj, "value"_kj},
      ThenCase{R"js((kv) => kv.get("key", "json"))js"_kj, R"({"a":[1]})"_kj},
      ThenCase{R"js((kv) => kv.getWithMetadata("key"))js"_kj, "value"_kj},
      ThenCase{R"js((kv) => kv.list())js"_kj,
        R"({"keys":[{"name":"a","metadata":"{}"}],"list_complete":true})"_kj},
      ThenCase{R"js((kv) => kv.get(["a", "b"], undefined, (entries) => new Map(entries)))js"_kj,
        R"({"a":"1","b":null})"_kj},
      ThenCase{
        R"js((kv) => kv.getWithMetadata(["a"], undefined, (entries) => new Map(entries)))js"_kj,
        R"({"a":{"value":"1","metadata":null}})"_kj});
  Flags flags;
  Backend backend;
  Counts counts;
  auto fixture = makeFixture(backend, counts, flags.get(), {});
  for (auto proto: {"Array.prototype"_kj, "Object.prototype"_kj}) {
    for (auto& c: cases) {
      KJ_CONTEXT(proto, c.script);
      backend.reply.body = c.reply;
      auto script = withThenOn(proto, c.script);
      auto cpp = runScript(fixture, script, cppKv);
      auto rust = runScript(fixture, script, rustKv);
      KJ_EXPECT(rust == cpp, rust, cpp);
    }
  }
}

KJ_TEST("a KvHandle's failed subrequest rejects with the error the C++ KV binding's does") {
  Flags flags;
  Backend backend;
  Counts counts;
  auto fixture = makeFixture(backend, counts, flags.get(), {});
  auto script = described(R"js((kv) => kv.get("key"))js"_kj);
  auto compare = [&](kj::Exception::Type type, kj::StringPtr description) {
    backend.reply.failure = Reply::Failure{type, description};
    auto run = [&](MakeBinding makeBinding) {
      if (type != kj::Exception::Type::OVERLOADED) {
        return runScript(fixture, script, kj::mv(makeBinding));
      }
      // C++ JSG logs the exception it hides behind an internal error, as it does an overload.
      KJ_EXPECT_LOG(ERROR, description);
      return runScript(fixture, script, kj::mv(makeBinding));
    };
    auto rust = run(rustKv);
    auto cpp = run(cppKv);
    KJ_EXPECT(rust == cpp, rust, cpp);
  };
  using Type = kj::Exception::Type;
  compare(Type::DISCONNECTED, "backend went away"_kj);
  compare(Type::FAILED, "jsg.TypeError: tunneled from the backend"_kj);
  compare(Type::OVERLOADED, "backend overloaded"_kj);
  backend.reply.failure = Reply::Failure{Type::DISCONNECTED, "backend went away"_kj};
  KJ_EXPECT(runScript(fixture, script, rustKv) ==
      "rejected Error: Network connection lost.; retryable: true");
}

KJ_TEST("a KvHandle's operation over a KV limit fails as C++ fails, sending nothing") {
  Flags flags;
  Backend backend;
  Counts counts;
  auto fixture = makeFixture(backend, counts, flags.get(),
      {.kvRequestCheck = TestFixture::KvRequestCheck([](LimitEnforcer::KvOpType op) {
    JSG_FAIL_REQUIRE(Error, "KV limit exceeded for the day.");
  })});
  for (auto operation:
      {R"js((kv) => kv.get("key"))js"_kj, R"js((kv) => kv.getWithMetadata("key"))js"_kj,
        R"js((kv) => kv.get(["key"]))js"_kj, R"js((kv) => kv.put("key", "v"))js"_kj,
        R"js((kv) => kv.list())js"_kj, R"js((kv) => kv.delete("key"))js"_kj}) {
    KJ_CONTEXT(operation);
    auto script = described(operation);
    auto rust = runScript(fixture, script, rustKv);
    auto cpp = runScript(fixture, script, cppKv);
    KJ_EXPECT(rust == cpp, rust, cpp);
  }
  KJ_EXPECT(backend.requests.size() == 0);
  // The limit is checked before the client is made.
  KJ_EXPECT(counts.checkedSubrequests == 0);
}

// A Durable Object's fixture, which the cases of a test share.
struct ActorFixture {
  Flags flags;
  Backend backend;
  Counts counts;
  TestFixture fixture = makeFixture(
      backend, counts, flags.get(), {.actorId = Worker::Actor::Id(kj::str("binding-actor"))});
};

// In `actor`'s Durable Object, runs `operation` with the binding `makeBinding` makes while an
// output lock is held, and checks that its request waits for that lock and not for one taken after
// it started.
void expectWaitsForOutputLocks(ActorFixture& actor,
    const Operation& operation,
    kj::StringPtr requestLine,
    MakeBinding makeBinding) {
  auto& fixture = actor.fixture;
  auto& backend = actor.backend;
  auto& counts = actor.counts;
  backend.reset();
  counts.reset();
  auto& gate = fixture.getActor().getOutputGate();
  auto first = kj::newPromiseAndFulfiller<void>();
  auto firstLock = gate.lockWhile(kj::mv(first.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  backend.reply.body = operation.reply;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto function = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, operation.script)
                                          .runAndReturn(js)
                                          .tryCast<jsg::JsFunction>());
    function.callNoReceiver(js, makeBinding(js, env.context));
  });
  // Taken after the request started, so it doesn't delay it.
  auto second = kj::newPromiseAndFulfiller<void>();
  auto secondLock = gate.lockWhile(kj::mv(second.promise), nullptr);

  fixture.pollEventLoop();
  KJ_EXPECT(backend.requests.size() == 0);
  // The client was made, and the subrequest counted, before the wait, as C++ KV makes it.
  KJ_EXPECT(counts.checkedSubrequests == 1);

  first.fulfiller->fulfill();
  firstLock.wait(fixture.getWaitScope());
  fixture.pollEventLoop();
  KJ_ASSERT(backend.requests.size() == 1);
  KJ_EXPECT(backend.requests[0].startsWith(requestLine), backend.requests[0]);

  second.fulfiller->fulfill();
  secondLock.wait(fixture.getWaitScope());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, a KvHandle's put, delete and bulk get wait for the output locks "
        "held when they start, as the C++ KV binding's do") {
  auto ops = operations();
  ActorFixture actor;
  struct Waiting {
    const Operation& operation;
    kj::StringPtr requestLine;
  };
  for (auto& waiting: {Waiting{ops[1], "PUT https://fake-host/key?"_kj},
         Waiting{ops[4], "DELETE https://fake-host/"_kj},
         Waiting{ops[6], "POST https://fake-host/bulk"_kj}}) {
    KJ_CONTEXT(waiting.operation.name);
    expectWaitsForOutputLocks(actor, waiting.operation, waiting.requestLine, cppKv);
    expectWaitsForOutputLocks(actor, waiting.operation, waiting.requestLine, rustKv);
  }
}

// What `getWithMetadata()` resolves to while Object.prototype has a `value` accessor: its own
// properties, its `value`, and what the accessor's setter was called with.
constexpr auto WITH_PROTOTYPE_SETTER = R"js(
  (async (kv) => {
    const set = [];
    Object.defineProperty(Object.prototype, "value", {
      set(v) { set.push(v); },
      get() { return "inherited"; },
      configurable: true,
    });
    try {
      const result = await kv.getWithMetadata("key");
      return JSON.stringify({ own: Object.keys(result), value: result.value, set });
    } finally {
      delete Object.prototype.value;
    }
  })
)js"_kj;

KJ_TEST("a KvHandle's getWithMetadata() result is made as the C++ KV binding's JSG_STRUCT is") {
  kj::Vector<kj::String> results;
  for (auto fast: {FastJsgStruct::NO, FastJsgStruct::YES}) {
    KJ_CONTEXT(fast.toBool());
    Flags flags({.fastJsgStruct = fast});
    Backend backend;
    Counts counts;
    auto fixture = makeFixture(backend, counts, flags.get(), {});
    backend.reply.body = "stored"_kj;
    auto cpp = runScript(fixture, WITH_PROTOTYPE_SETTER, cppKv);
    auto rust = runScript(fixture, WITH_PROTOTYPE_SETTER, rustKv);
    KJ_EXPECT(rust == cpp, rust, cpp);
    results.add(kj::mv(cpp));
  }
  // Without fast_jsg_struct, `value` is set through the setter; with it, it is an own property.
  KJ_EXPECT(results[0] != results[1], results[0]);
  KJ_EXPECT(results[1].contains(R"("value":"stored")"), results[1]);
}

// A fixture that records the spans of its requests, which the cases of a test share.
struct SpanFixture {
  Flags flags;
  Backend backend;
  Counts counts;
  kj::Rc<RecordedSpans> recorded = kj::rc<RecordedSpans>();
  TestFixture fixture = makeFixture(
      backend, counts, flags.get(), {.requestObserverFactory = recorded->requestObserverFactory()});
};

// The spans that `script` makes in `spans`' fixture with the binding `makeBinding` makes, one per
// line, as "name <parent> tags"; then those that ended once the response arrived, before its
// body's last byte; then the order they all ended in.
kj::String spansOf(SpanFixture& spans,
    kj::StringPtr reply,
    kj::StringPtr script,
    MakeBinding makeBinding,
    uint status = 200) {
  auto& backend = spans.backend;
  auto& recorded = *spans.recorded;
  auto split = reply.size() / 2;
  auto head = kj::heapString(reply.first(split));
  backend.reset({.status = status,
    .statusText = status == 200 ? "OK"_kj : "Failed"_kj,
    .headers = kj::arr(ReplyHeader{"CF-Cache-Status"_kj, "HIT"_kj}),
    .body = head,
    .rest = reply.slice(split)});
  spans.counts.reset();
  // Every span of the previous script has ended, so none records into these again.
  recorded.spans.clear();
  recorded.endOrder.clear();
  auto endedNames = [&recorded]() {
    auto names = KJ_MAP(index, recorded.endOrder) { return recorded.spans[index].name.asPtr(); };
    return kj::strArray(names, ", ");
  };
  kj::String endedBeforeBodyEnd;
  backend.beforeRest = [&]() { endedBeforeBodyEnd = endedNames(); };
  runScript(spans.fixture, described(script), kj::mv(makeBinding));
  // The reply and the hook refer to this call's locals.
  backend.reset();
  auto lines = KJ_MAP(span, recorded.spans) {
    KJ_EXPECT(span.ended, span.name);
    return kj::str(span.name, " <", recorded.parentName(span), "> ", span.tags);
  };
  return kj::str(kj::strArray(lines, "\n"), "\nended before the body's end: ", endedBeforeBodyEnd,
      "\nended: ", endedNames());
}

KJ_TEST("a KvHandle's spans are as the C++ KV binding's, their tags and their types") {
  // Keys whose list is longer than 512 bytes, cut within the three-byte character at byte 509.
  constexpr auto KEYS = R"js(["k".repeat(508) + "€" + "k".repeat(10), "\uD800"])js"_kj;
  struct SpanCase {
    kj::StringPtr reply;
    kj::String script;
    uint status = 200;
  };
  auto cases = kj::arr(
      // A key with a lone surrogate, which both tag as WTF-8.
      SpanCase{"value"_kj, kj::str(R"js((kv) => kv.get("a b/c?\uD800", { cacheTtl: 60 }))js")},
      SpanCase{"value"_kj, kj::str(R"js((kv) => kv.getWithMetadata("key", "stream"))js")},
      // A value with a byte that is not UTF-8, which C++ counts in the response's size as one
      // byte.
      SpanCase{"{\"a\":\"1\xff\",\"b\":\"2\"}"_kj, kj::str("(kv) => kv.get(", KEYS, ")")},
      SpanCase{R"({"keys":[{"name":"a"}],"list_complete":false,"cursor":"c","expiration":5})"_kj,
        kj::str(R"js((kv) => kv.list({ limit: 0, prefix: "p", cursor: "c" }))js")},
      SpanCase{""_kj, kj::str(R"js((kv) => kv.put("key", "v", { expiration: 9, metadata: 1 }))js")},
      SpanCase{""_kj, kj::str(R"js((kv) => kv.delete("key"))js")},
      // Options with lone surrogates, which both tag as WTF-8; the get fails for its type.
      SpanCase{"value"_kj, kj::str(R"js((kv) => kv.get("key", { type: "t\uD800" }))js")},
      SpanCase{"value"_kj, kj::str(R"js((kv) => kv.get("key", "t\uD800"))js")},
      SpanCase{R"({"keys":[],"list_complete":true})"_kj,
        kj::str(R"js((kv) => kv.list({ prefix: "p\uD800", cursor: "\uDC00c" }))js")},
      // A response cursor with a lone surrogate, which both tag with a replacement character.
      SpanCase{R"({"keys":[],"list_complete":false,"cursor":"c\ud800"})"_kj,
        kj::str(R"js((kv) => kv.list())js")},
      // Requests that fail with their status.
      SpanCase{"failed"_kj, kj::str(R"js((kv) => kv.get("key"))js"), 500},
      SpanCase{"failed"_kj, kj::str(R"js((kv) => kv.getWithMetadata("key"))js"), 503},
      SpanCase{"failed"_kj, kj::str(R"js((kv) => kv.get(["a"]))js"), 500},
      SpanCase{"failed"_kj, kj::str(R"js((kv) => kv.list())js"), 500},
      SpanCase{"failed"_kj, kj::str(R"js((kv) => kv.put("key", "v"))js"), 413},
      SpanCase{"failed"_kj, kj::str(R"js((kv) => kv.delete("key"))js"), 500});
  // The cases share a fixture.
  SpanFixture spans;
  for (auto& c: cases) {
    KJ_CONTEXT(c.script, c.status);
    auto cpp = spansOf(spans, c.reply, c.script, cppKv, c.status);
    auto rust = spansOf(spans, c.reply, c.script, rustKv, c.status);
    KJ_EXPECT(rust == cpp, rust, cpp);
  }
  auto get = spansOf(spans, cases[0].reply, cases[0].script, cppKv);
  KJ_EXPECT(get.contains("\nended before the body's end: kv_get\n"), get);
  KJ_EXPECT(get.contains("cloudflare.kv.query.cache_ttl=int:60"), get);
  KJ_EXPECT(get.contains("cloudflare.kv.query.keys=str:a b/c?\xed\xa0\x80"), get);
  auto bulk = spansOf(spans, cases[2].reply, cases[2].script, cppKv);
  KJ_EXPECT(bulk.contains("cloudflare.kv.response.size=int:18"), bulk);
  KJ_EXPECT(
      bulk.contains(kj::str("cloudflare.kv.query.keys=str:", kj::repeat('k', 508), "\xe2...")),
      bulk);
  auto type = spansOf(spans, cases[6].reply, cases[6].script, cppKv);
  KJ_EXPECT(type.contains("cloudflare.kv.query.type=str:t\xed\xa0\x80"), type);
  auto list = spansOf(spans, cases[8].reply, cases[8].script, cppKv);
  KJ_EXPECT(list.contains("cloudflare.kv.query.prefix=str:p\xed\xa0\x80"), list);
  KJ_EXPECT(list.contains("cloudflare.kv.query.cursor=str:\xed\xb0\x80"
                          "c"),
      list);
  auto cursor = spansOf(spans, cases[9].reply, cases[9].script, cppKv);
  KJ_EXPECT(cursor.contains("cloudflare.kv.response.cursor=str:c\xef\xbf\xbd"), cursor);
}

// The promise reaction jobs run so far in the current microtask checkpoint.
uint reactionJobs = 0;

void countReactionJob(v8::PromiseHookType type, v8::Local<v8::Promise>, v8::Local<v8::Value>) {
  if (type == v8::PromiseHookType::kBefore) {
    ++reactionJobs;
  }
}

void resetReactionJobs(v8::Isolate*, void*) {
  reactionJobs = 0;
}

void currentReactionJobs(const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetReturnValue().Set(static_cast<uint32_t>(reactionJobs));
}

// How the promise of `operation`, a function of a binding, settles, and how many promise reaction
// jobs run in the microtask checkpoint it settles in, up to and including a reaction attached to
// it: "resolved <n>" or "rejected <n>".
kj::String settlingDepth(TestFixture& fixture, kj::StringPtr operation, MakeBinding makeBinding) {
  return fixture.runInIoContext(
      [&](const TestFixture::Environment& env) -> kj::Promise<kj::String> {
    auto& js = env.js;
    START_ALLOW_USE_DEPRECATED()
    js.v8Isolate->SetPromiseHook(&countReactionJob);
    END_ALLOW_USE_DEPRECATED()
    js.v8Isolate->AddMicrotasksCompletedCallback(&resetReactionJobs, nullptr);
    auto depth = jsg::check(v8::Function::New(js.v8Context(), &currentReactionJobs));
    auto script = kj::str("(kv, depth) => (", operation, R"js()(kv).then((value) => {
      const d = depth();
      if (value instanceof ReadableStream) value.cancel();
      return "resolved " + d;
    }, () => "rejected " + depth()))js");
    auto function = KJ_ASSERT_NONNULL(
        jsg::NonModuleScript::compile(js, script).runAndReturn(js).tryCast<jsg::JsFunction>());
    auto result = function.call(js, js.null(), makeBinding(js, env.context), jsg::JsValue(depth));
    return env.context.awaitJs(
        js, js.toPromise(result).then(js, [](jsg::Lock& js, jsg::Value value) {
      START_ALLOW_USE_DEPRECATED()
      js.v8Isolate->SetPromiseHook(nullptr);
      END_ALLOW_USE_DEPRECATED()
      js.v8Isolate->RemoveMicrotasksCompletedCallback(&resetReactionJobs, nullptr);
      return jsg::JsValue(value.getHandle(js)).toString(js);
    }));
  });
}

// An operation whose promise is timed, the reply it is given, and how its promise settles with
// each binding, as settlingDepth() describes it.
struct TimedOperation {
  kj::StringPtr name;
  kj::StringPtr script;
  uint status;
  kj::StringPtr body;
  // As the C++ KV binding settled it before KvIo, measured with this test against that code.
  kj::StringPtr cpp;
  // A KvHandle's get() settles a microtask earlier than the C++ binding's, which takes the value
  // of getWithMetadata()'s result in a reaction of its own, and its put() and delete() one earlier
  // too; everything else settles where the C++ binding settles it.
  kj::StringPtr rust;
};

kj::Array<TimedOperation> timedOperations() {
  return kj::arr(TimedOperation{"get"_kj, R"js((kv) => kv.get("key"))js"_kj, 200, "value"_kj,
                   "resolved 7"_kj, "resolved 6"_kj},
      TimedOperation{"get of a missing key"_kj, R"js((kv) => kv.get("key"))js"_kj, 404, ""_kj,
        "resolved 7"_kj, "resolved 6"_kj},
      TimedOperation{"get json"_kj, R"js((kv) => kv.get("key", "json"))js"_kj, 200, "[1]"_kj,
        "resolved 7"_kj, "resolved 6"_kj},
      TimedOperation{"get json of what is not JSON"_kj, R"js((kv) => kv.get("key", "json"))js"_kj,
        200, "{"_kj, "rejected 7"_kj, "rejected 6"_kj},
      TimedOperation{"get arrayBuffer"_kj, R"js((kv) => kv.get("key", "arrayBuffer"))js"_kj, 200,
        "value"_kj, "resolved 7"_kj, "resolved 6"_kj},
      TimedOperation{"get stream"_kj, R"js((kv) => kv.get("key", "stream"))js"_kj, 200, "value"_kj,
        "resolved 8"_kj, "resolved 7"_kj},
      TimedOperation{"failing get"_kj, R"js((kv) => kv.get("key"))js"_kj, 500, ""_kj,
        "rejected 5"_kj, "rejected 4"_kj},
      TimedOperation{"getWithMetadata"_kj, R"js((kv) => kv.getWithMetadata("key"))js"_kj, 200,
        "value"_kj, "resolved 6"_kj, "resolved 6"_kj},
      TimedOperation{"getWithMetadata of a missing key"_kj,
        R"js((kv) => kv.getWithMetadata("key"))js"_kj, 404, ""_kj, "resolved 6"_kj,
        "resolved 6"_kj},
      TimedOperation{"bulk get"_kj, R"js((kv) => kv.get(["a", "b"]))js"_kj, 200,
        R"({"a":"1","b":null})"_kj, "resolved 4"_kj, "resolved 4"_kj},
      TimedOperation{"bulk getWithMetadata"_kj, R"js((kv) => kv.getWithMetadata(["a"]))js"_kj, 200,
        R"({"a":{"value":"1","metadata":null}})"_kj, "resolved 4"_kj, "resolved 4"_kj},
      TimedOperation{"list"_kj, R"js((kv) => kv.list())js"_kj, 200,
        R"({"keys":[{"name":"a"}],"list_complete":true})"_kj, "resolved 4"_kj, "resolved 4"_kj},
      TimedOperation{"failing list"_kj, R"js((kv) => kv.list())js"_kj, 500, ""_kj, "rejected 3"_kj,
        "rejected 3"_kj},
      TimedOperation{"put"_kj, R"js((kv) => kv.put("key", "value"))js"_kj, 200, ""_kj,
        "resolved 4"_kj, "resolved 3"_kj},
      TimedOperation{"delete"_kj, R"js((kv) => kv.delete("key"))js"_kj, 200, ""_kj, "resolved 4"_kj,
        "resolved 3"_kj});
}

KJ_TEST("the C++ KV binding settles its promises where it did before KvIo, and a KvHandle near") {
  Flags flags;
  Backend backend;
  Counts counts;
  auto fixture = makeFixture(backend, counts, flags.get(), {});
  for (auto& op: timedOperations()) {
    KJ_CONTEXT(op.name);
    backend.reply.status = op.status;
    backend.reply.body = op.body;
    auto cpp = settlingDepth(fixture, op.script, cppKv);
    KJ_EXPECT(cpp == op.cpp, cpp, op.cpp);
    auto rust = settlingDepth(fixture, op.script, rustKv);
    KJ_EXPECT(rust == op.rust, rust, op.rust);
  }
}

}  // namespace
}  // namespace workerd::api::kv_handle
