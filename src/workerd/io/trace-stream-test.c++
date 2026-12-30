// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "trace-stream.h"

#include <workerd/io/worker-interface.capnp.h>
#include <workerd/jsg/ser.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/compat/byte-stream.h>
#include <capnp/compat/http-over-capnp.h>
#include <capnp/schema.h>
#include <kj/test.h>

namespace workerd::tracing {
namespace {

// Counts the bytes that sessions hold, refusing to hold more than `limit`.
class FakeBudget final: public TailStreamBudget {
 public:
  explicit FakeBudget(size_t limit): limit(limit) {}

  size_t held = 0;
  size_t limit;

  bool tryReserve(size_t bytes) override {
    if (held + bytes > limit) return false;
    held += bytes;
    return true;
  }
  void reserve(size_t bytes) override {
    held += bytes;
  }
  void release(size_t bytes) override {
    KJ_ASSERT(bytes <= held);
    held -= bytes;
  }
};

// A tail worker that records the events it receives. It acknowledges each batch only when the test
// calls ack(), so that the test can observe the writer while a batch is in flight.
class FakeTailStreamTarget final: public rpc::TailStreamTarget::Server {
 public:
  struct Batch {
    kj::Vector<rpc::Trace::TailEvent::Event::Which> events;
    kj::Maybe<uint32_t> droppedCount;
  };

  kj::Vector<Batch> batches;
  bool stopOnOnset = false;

  kj::Promise<void> report(ReportContext context) override {
    Batch batch;
    for (auto event: context.getParams().getEvents()) {
      auto e = event.getEvent();
      batch.events.add(e.which());
      if (e.isStreamDiagnostics()) {
        batch.droppedCount = e.getStreamDiagnostics().getDiagnostic().getDroppedEvents().getCount();
      }
    }
    bool isOnset =
        batch.events.size() == 1 && batch.events[0] == rpc::Trace::TailEvent::Event::ONSET;
    batches.add(kj::mv(batch));
    context.getResults().setStop(isOnset && stopOnOnset);

    auto paf = kj::newPromiseAndFulfiller<void>();
    acks.add(kj::mv(paf.fulfiller));
    return kj::mv(paf.promise);
  }

  // Acknowledges the oldest batch that hasn't been acknowledged.
  void ack() {
    KJ_ASSERT(nextAck < acks.size());
    acks[nextAck++]->fulfill();
  }

 private:
  kj::Vector<kj::Own<kj::PromiseFulfiller<void>>> acks;
  size_t nextAck = 0;
};

class FakeDispatcher final: public rpc::EventDispatcher::Server {
 public:
  explicit FakeDispatcher(rpc::TailStreamTarget::Client target): target(kj::mv(target)) {}

  kj::Promise<void> tailStreamSession(TailStreamSessionContext context) override {
    context.getResults().setTopLevel(target);
    return kj::READY_NOW;
  }

 private:
  rpc::TailStreamTarget::Client target;
};

// Delivers a tail stream session to `dispatcher` over (local) RPC.
class FakeTailWorker final: public WorkerInterface {
 public:
  FakeTailWorker(rpc::EventDispatcher::Client dispatcher): dispatcher(kj::mv(dispatcher)) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Promise<void> prewarm(kj::StringPtr url) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    return event
        ->sendRpc(httpOverCapnpFactory, byteStreamFactory, getUnsupportedFrankenvalueHandler(),
            dispatcher)
        .attach(kj::mv(event));
  }

 private:
  rpc::EventDispatcher::Client dispatcher;
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory{byteStreamFactory,
    capnp::HttpOverCapnpFactory::HeaderIdBundle(headerTableBuilder),
    capnp::HttpOverCapnpFactory::LEVEL_2};
  kj::Own<kj::HttpHeaderTable> headerTable = headerTableBuilder.build();
};

struct ErrorHandler final: public kj::TaskSet::ErrorHandler {
  void taskFailed(kj::Exception&& exception) override {
    KJ_FAIL_EXPECT(exception);
  }
};

void reportOnset(TailStreamWriter& writer, const InvocationSpanContext& context) {
  writer.report(context,
      kj::heap<Onset>(SpanId(1),
          Onset::Info(FetchEventInfo(
              kj::HttpMethod::GET, kj::str("https://example.com"), kj::str("{}"), nullptr)),
          Onset::WorkerInfo{}, nullptr),
      kj::UNIX_EPOCH, 0);
}

void reportOutcome(TailStreamWriter& writer, const InvocationSpanContext& context) {
  writer.report(
      context, Outcome(EventOutcome::OK, 0 * kj::SECONDS, 0 * kj::SECONDS), kj::UNIX_EPOCH, 0);
}

struct WriterTest {
  kj::EventLoop loop;
  kj::WaitScope waitScope{loop};
  ErrorHandler errorHandler;
  kj::TaskSet waitUntilTasks{errorHandler};
  FakeTailStreamTarget* target;
  // Keeps `target` alive after the session ends.
  kj::Maybe<rpc::TailStreamTarget::Client> targetClient;
  kj::Own<TailStreamWriter> writer;
  InvocationSpanContext context = InvocationSpanContext::newForInvocation();

  explicit WriterTest(kj::Maybe<kj::Rc<TailStreamBudget>> budget = kj::none) {
    auto ownTarget = kj::heap<FakeTailStreamTarget>();
    target = ownTarget.get();
    rpc::TailStreamTarget::Client client = kj::mv(ownTarget);
    targetClient = client;
    rpc::EventDispatcher::Client dispatcher = kj::heap<FakeDispatcher>(kj::mv(client));
    auto workers = kj::heapArray<kj::Own<WorkerInterface>>(1);
    workers[0] = kj::heap<FakeTailWorker>(kj::mv(dispatcher));
    writer = KJ_ASSERT_NONNULL(
        initializeTailStreamWriter(kj::mv(workers), waitUntilTasks, kj::mv(budget)));
  }

  void reportOnset() {
    tracing::reportOnset(*writer, context);
  }

  // Reports a log whose message is reported to own `size` bytes.
  void reportLog(size_t size) {
    writer->report(
        context, Log(kj::UNIX_EPOCH, LogLevel::INFO, kj::str("x")), kj::UNIX_EPOCH, size);
  }

  void reportOutcome() {
    tracing::reportOutcome(*writer, context);
  }

  void poll() {
    waitScope.poll();
  }
};

constexpr size_t MIB = 1024 * 1024;

KJ_TEST("TailStreamWriter drops events past a session's memory limit") {
  WriterTest test;
  test.reportOnset();
  // Each of these holds a little over 1 MiB, so three fit in the session's 4 MiB along with the
  // onset, and the fourth doesn't.
  for (auto i KJ_UNUSED: kj::zeroTo(4)) {
    test.reportLog(MIB);
  }
  test.reportOutcome();

  test.poll();
  KJ_ASSERT(test.target->batches.size() == 1);
  test.target->ack();
  test.poll();

  KJ_ASSERT(test.target->batches.size() == 2);
  auto& batch = test.target->batches[1];
  using Event = rpc::Trace::TailEvent::Event;
  auto expected = kj::heapArray<Event::Which>(
      {Event::LOG, Event::LOG, Event::LOG, Event::STREAM_DIAGNOSTICS, Event::OUTCOME});
  KJ_EXPECT(batch.events.asPtr() == expected.asPtr());
  KJ_EXPECT(KJ_ASSERT_NONNULL(batch.droppedCount) == 1);
  test.target->ack();
  test.poll();
}

KJ_TEST("TailStreamWriter holds sent events against its budget until they are acknowledged") {
  auto budget = kj::rc<FakeBudget>(kj::maxValue);
  WriterTest test(budget.addRef());

  test.reportOnset();
  test.reportLog(1000);
  auto queued = budget->held;
  KJ_EXPECT(
      queued == TailStreamWriter::queuedEventSize(0) + TailStreamWriter::queuedEventSize(1000));

  // The onset is sent on its own. Until it is acknowledged, it still counts.
  test.poll();
  KJ_ASSERT(test.target->batches.size() == 1);
  KJ_EXPECT(budget->held == queued);
  test.target->ack();
  test.poll();
  KJ_EXPECT(budget->held == TailStreamWriter::queuedEventSize(1000));

  // Then the log is sent, and counts until it is acknowledged too.
  KJ_ASSERT(test.target->batches.size() == 2);
  test.target->ack();
  test.poll();
  KJ_EXPECT(budget->held == 0);

  test.reportOutcome();
  test.poll();
  test.target->ack();
  test.poll();
  KJ_EXPECT(budget->held == 0);
}

KJ_TEST("TailStreamWriter drops events that its budget refuses, but never the outcome") {
  // Room for the onset and two logs.
  auto budget = kj::rc<FakeBudget>(
      TailStreamWriter::queuedEventSize(0) + 2 * TailStreamWriter::queuedEventSize(1000));
  WriterTest test(budget.addRef());

  test.reportOnset();
  for (auto i KJ_UNUSED: kj::zeroTo(5)) {
    test.reportLog(1000);
  }
  // The outcome and the diagnostics event are held regardless of the budget.
  test.reportOutcome();
  KJ_EXPECT(budget->held > budget->limit);

  test.poll();
  test.target->ack();
  test.poll();

  KJ_ASSERT(test.target->batches.size() == 2);
  auto& batch = test.target->batches[1];
  using Event = rpc::Trace::TailEvent::Event;
  auto expected = kj::heapArray<Event::Which>(
      {Event::LOG, Event::LOG, Event::STREAM_DIAGNOSTICS, Event::OUTCOME});
  KJ_EXPECT(batch.events.asPtr() == expected.asPtr());
  KJ_EXPECT(KJ_ASSERT_NONNULL(batch.droppedCount) == 3);
  test.target->ack();
  test.poll();
  KJ_EXPECT(budget->held == 0);
}

KJ_TEST("TailStreamWriter gives back its budget when the tail worker stops the session") {
  auto budget = kj::rc<FakeBudget>(kj::maxValue);
  WriterTest test(budget.addRef());
  test.target->stopOnOnset = true;

  test.reportOnset();
  test.reportLog(1000);
  test.reportLog(1000);
  test.poll();
  KJ_ASSERT(test.target->batches.size() == 1);
  test.target->ack();
  test.poll();

  KJ_EXPECT(budget->held == 0);
  KJ_EXPECT(test.target->batches.size() == 1);
}

kj::Own<TailStreamWriter> reportOnsetAndOutcome(TestFixture& fixture, kj::TaskSet& tasks) {
  auto workers = kj::heapArray<kj::Own<WorkerInterface>>(1);
  workers[0] = fixture.makeWorkerEntrypoint();
  auto writer = KJ_ASSERT_NONNULL(initializeTailStreamWriter(kj::mv(workers), tasks));

  auto context = InvocationSpanContext::newForInvocation();
  reportOnset(*writer, context);
  reportOutcome(*writer, context);
  return writer;
}

KJ_TEST("a tail session ends in its own request when another request settles its promise") {
  // With handle_cross_request_promise_resolution off, a promise's reactions run in whichever
  // request settles it, which may be on another thread. Ending the tail stream session from that
  // request cancels the still-waiting outcome report() and would run teardown on the wrong thread;
  // it must finish in its own IoContext instead.
  TestFixture fixture({.mainModuleSource = R"SCRIPT(
    let release;
    const gate = new Promise(resolve => release = resolve);
    export default {
      tailStream() {
        return { outcome() { return gate; } };
      },
      fetch() {
        release();
        return new Response("released");
      },
    };
  )SCRIPT"_kj});

  ErrorHandler errorHandler;
  kj::TaskSet waitUntilTasks(errorHandler);
  auto writer = reportOnsetAndOutcome(fixture, waitUntilTasks);
  fixture.pollEventLoop();
  KJ_ASSERT(!waitUntilTasks.isEmpty(), "the outcome handler should be waiting");

  auto response = fixture.runRequest(kj::HttpMethod::GET, "http://worker/"_kj, ""_kj);
  KJ_EXPECT(response.body == "released", response.body);
  fixture.pollEventLoop();
  KJ_EXPECT(waitUntilTasks.isEmpty(), "the tail session did not end");
}

KJ_TEST("a pending outcome handler leaves nothing of the session for the garbage collector") {
  // V8 destroys a never-settling promise's continuations during garbage collection, on whichever
  // thread holds the isolate lock. TailStreamTarget has a non-atomic refcount and holds KJ I/O
  // objects, so its IoContext must release it rather than the garbage collector.
  TestFixture fixture({.mainModuleSource = R"SCRIPT(
    export default {
      tailStream(onset) {
        return {
          outcome() {
            globalThis.outcomeHandled = true;
            return new Promise(() => {});
          },
        };
      },
    };
  )SCRIPT"_kj});

  ErrorHandler errorHandler;
  kj::TaskSet waitUntilTasks(errorHandler);
  auto writer = reportOnsetAndOutcome(fixture, waitUntilTasks);
  fixture.pollEventLoop();

  bool outcomeHandled = false;
  fixture.enterWorkerLockSynchronously([&](Worker::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(),
        [&](jsg::Lock& js) { outcomeHandled = js.global().get(js, "outcomeHandled"_kj).isTrue(); });
  });
  KJ_ASSERT(outcomeHandled, "the tail worker's outcome handler did not run");

  writer = nullptr;
  waitUntilTasks.clear();
  fixture.pollEventLoop();

  fixture.enterWorkerLockSynchronously([](Worker::Lock& lock) {
    DISALLOW_KJ_IO_DESTRUCTORS_SCOPE;
    lock.getIsolate()->LowMemoryNotification();
  });
}

// The tests below check the JavaScript values a streaming tail worker receives for each tail
// event. Each runs a real tail worker, sends it batches of events through
// TailStreamTarget::report(), as a source worker's TailStreamWriter does, and compares what the
// worker received, written out by `dump()` below, with the values it expects.

// Records what tailStream() and its handler receive, in `globalThis.received`, one entry each.
//
// `dump()` writes a value out with its key order, the type of each primitive, the prototype of
// each object, and the attributes of each property that aren't those of an assignment, marking an
// accessor `get`. An object or array that doesn't fit on its line is written with each property
// or element on a line of its own. `dumpEvent()` writes an event whose fields are those that
// setCommon() sets, in order, as `common #<sequence> <event>`, and one whose fields are those of
// runBareOnsetSession() as `bare #<sequence> <event>`. It writes any other event in full.
//
// tailStream() returns a handler chosen by the onset's entrypoint: a function, or a Proxy that
// records each handler name looked up on it and the type of each event it is called with. It
// returns undefined, ending the session, if there is no entrypoint.
constexpr kj::StringPtr TAIL_WORKER = R"SCRIPT(
  const WIDTH = 80;
  let width = WIDTH;

  // `offset` is the number of columns before the value on its first line.
  function dump(value, indent = "", offset = 0) {
    if (value === null) return "null";
    switch (typeof value) {
      case "undefined": return "undefined";
      case "string": return JSON.stringify(value);
      case "number": return Object.is(value, -0) ? "-0" : String(value);
      case "bigint": return `${value}n`;
      case "boolean": return String(value);
    }
    if (value instanceof Date) return `Date(${value.getTime()})`;
    if (value instanceof RegExp) return `RegExp(${value})`;
    const inner = `${indent}  `;
    if (Array.isArray(value)) return group("[", value.map((v) => dump(v, inner)), "]", indent);
    if (value instanceof Map) {
      const entries = [...value].map(([k, v]) => `${dump(k, inner)} => ${dump(v, inner)}`);
      return group("Map{", entries, "}", indent);
    }
    if (value instanceof Set) {
      return group("Set{", [...value].map((v) => dump(v, inner)), "}", indent);
    }
    const proto = Object.getPrototypeOf(value);
    const tag = proto === Object.prototype ? "" : `${proto.constructor.name} `;
    return group(`${tag}{`, properties(value, inner), "}", indent, offset);
  }

  function properties(value, indent) {
    return Reflect.ownKeys(value).map((key) => {
      const descriptor = Object.getOwnPropertyDescriptor(value, key);
      const flags = (Object.hasOwn(descriptor, "value") ? "" : "get") +
          (descriptor.writable === false ? "!w" : "") +
          (descriptor.enumerable ? "" : "!e") + (descriptor.configurable ? "" : "!c");
      return `${String(key)}${flags ? `(${flags})` : ""}: ${dump(value[key], indent)}`;
    });
  }

  function group(open, parts, close, indent, offset = 0) {
    const line = `${open}${parts.join(", ")}${close}`;
    const fits = offset + indent.length + line.length <= width;
    if (parts.length === 0 || (!line.includes("\n") && fits)) {
      return line;
    }
    return `${open}\n${parts.map((part) => `${indent}  ${part}`).join(",\n")}\n${indent}${close}`;
  }

  // The first fields of the events that setCommon() and runBareOnsetSession() send, by name.
  const ENVELOPES = {
    common: [
      'spanContext: {traceId: "0123456789abcdeffedcba9876543210", spanId: "00000000000000ab", ' +
          'traceFlags: 1}',
      'invocationId: "11111111111111112222222222222222"',
      "timestamp: Date(1700000000123)",
    ],
    bare: [
      'spanContext: {traceId: "000000000000002a"}',
      'invocationId: "000000000000002b"',
      "timestamp: Date(-1)",
    ],
  };
  function dumpEvent(label, event) {
    width = Infinity;
    const flat = properties(event, "");
    width = WIDTH;
    const sequence = /^sequence: (\d+)$/.exec(flat[3] ?? "");
    const plain = Object.getPrototypeOf(event) === Object.prototype;
    if (plain && flat.length === 5 && sequence && flat[4].startsWith("event: ")) {
      for (const [name, envelope] of Object.entries(ENVELOPES)) {
        if (!envelope.every((part, i) => flat[i] === part)) continue;
        const prefix = `${name} #${sequence[1]} `;
        return prefix + dump(event.event, "", label.length + 1 + prefix.length);
      }
    }
    return dump(event);
  }

  // Wraps `words` into lines of at most WIDTH columns, the first starting with `label`.
  function wrap(label, words) {
    const lines = [label];
    for (const word of words) {
      if (lines[lines.length - 1].length + word.length + 1 > WIDTH) lines.push("   ");
      lines[lines.length - 1] += ` ${word}`;
    }
    return lines.join("\n");
  }

  globalThis.received = [];
  // With setters defined on Object.prototype (see SETTERS), a line lists only the properties set
  // through them since the previous line, instead of the value received.
  const record = (label, value) => globalThis.received.push(globalThis.sets
      ? wrap(`${label} sets:`, globalThis.sets.splice(0)) : `${label} ${value()}`);

  // With `globalThis.pick` defined, only the part of each event it picks is written.
  const show = (label, event) =>
      globalThis.pick ? dump(globalThis.pick(event)) : dumpEvent(label, event);

  export default {
    tailStream(onset) {
      record("onset", () => show("onset", onset));
      switch (onset.event.entrypoint) {
        case "function":
          return (event) => record("function", () => show("function", event));
        case "object":
          return new Proxy({}, {
            get(target, name) {
              globalThis.received.push(`get ${String(name)}`);
              // Resolving the promise of tailStream()'s result reads `then`.
              if (name === "then") return undefined;
              return (event) => globalThis.received.push(`${String(name)} ${event.event.type}`);
            },
          });
      }
      return undefined;
    }
  };
)SCRIPT"_kj;

// Defines a setter on Object.prototype for each property name a tail event has, which records the
// name in `globalThis.sets` and defines the property on the object. Each property of an event is
// set as by an assignment, so a script sees the order in which they are set.
constexpr kj::StringPtr SETTERS = R"SCRIPT(
  globalThis.sets = [];
  for (const key of [
    "attributes", "batchSize", "cfJson", "channel", "code", "context", "count", "cpuTime", "cron",
    "diagnostic", "diagnosticsType", "dispatchNamespace", "droppedAttributesCount",
    "durableObjectId", "entrypoint", "errorInfo", "event", "executionModel", "headers", "id",
    "info", "invocationId", "level", "links", "mailFrom", "message", "method", "name", "outcome",
    "preview", "queueName", "rawSize", "rcptTo", "reason", "scheduledTime", "scriptName",
    "scriptTags", "scriptVersion", "sequence", "slug", "spanContext", "spanId", "stack", "status",
    "statusCode", "tag", "timestamp", "traceFlags", "traceId", "traces", "truncated", "type",
    "url", "value", "wallTime", "wasClean",
  ]) {
    // The descriptors have no prototype, which would give them the accessor named "value".
    Object.defineProperty(Object.prototype, key, {
      __proto__: null,
      set(value) {
        globalThis.sets.push(key);
        Object.defineProperty(this, key, {
          __proto__: null, value, writable: true, enumerable: true, configurable: true,
        });
      },
      configurable: true,
    });
  }
)SCRIPT"_kj;

using EventsBuilder = capnp::List<rpc::Trace::TailEvent>::Builder;

// One tail session with the tail worker of `fixture`.
class TailSession {
 public:
  KJ_DISALLOW_COPY_AND_MOVE(TailSession);

  explicit TailSession(TestFixture& fixture): fixture(fixture), waitUntilTasks(errorHandler) {
    auto event = kj::refcounted<TailStreamCustomEvent>();
    cap = event->getCap();
    auto context = fixture.newIoContext();
    done = event
               ->run(fixture.newUndeliveredIncomingRequest(*context), kj::none, kj::none,
                   Frankenvalue(), waitUntilTasks, false)
               .attach(kj::mv(event));
  }

  // Sends a batch of `count` events, which `build` fills in, and returns whether the tail worker
  // asked for no more.
  bool report(uint count, kj::FunctionParam<void(EventsBuilder)> build) {
    auto request = cap.reportRequest();
    build(request.initEvents(count));
    return request.send().wait(fixture.getWaitScope()).getStop();
  }

  // Sends a batch without a list of events, and returns whether the tail worker asked for no more.
  bool reportWithoutEvents() {
    return cap.reportRequest().send().wait(fixture.getWaitScope()).getStop();
  }

  // Waits for the session to end, and returns its outcome.
  EventOutcome finish() {
    auto outcome = done.wait(fixture.getWaitScope()).outcome;
    waitUntilTasks.onEmpty().wait(fixture.getWaitScope());
    return outcome;
  }

 private:
  TestFixture& fixture;
  ErrorHandler errorHandler;
  kj::TaskSet waitUntilTasks;
  rpc::TailStreamTarget::Client cap = nullptr;
  kj::Promise<WorkerInterface::CustomEvent::Result> done = nullptr;
};

TestFixture::SetupParams tailWorker() {
  return {.mainModuleSource = TAIL_WORKER};
}

// What the tail worker has received since this was last called, one entry each.
kj::Array<kj::String> takeReceivedLines(TestFixture& fixture) {
  kj::Vector<kj::String> lines;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto global = jsg::JsObject(js.v8Context()->Global());
    auto received = KJ_ASSERT_NONNULL(global.get(js, "received"_kj).tryCast<jsg::JsArray>());
    for (auto i: kj::zeroTo(received.size())) {
      lines.add(received.get(js, i).toString(js));
    }
    global.set(js, "received"_kj, js.arr());
  });
  return lines.releaseAsArray();
}

// What the tail worker has received since this was last called, one line each.
kj::String takeReceived(TestFixture& fixture) {
  return kj::strArray(takeReceivedLines(fixture), "\n");
}

// What tailStream() receives for the onset that startFullSession() sends with the entrypoint
// "function".
constexpr kj::StringPtr FULL_ONSET =
    R"VALUES(onset common #0 {
  type: "onset",
  executionModel: "durableObject",
  spanId: "00000000000000cd",
  dispatchNamespace: "my-namespace",
  entrypoint: "function",
  durableObjectId: "do-id",
  scriptName: "my-script",
  scriptTags: ["a", "b"],
  scriptVersion: {id: "01234567-89ab-cdef-0fed-cba987654321", tag: "v1", message: "first"},
  preview: {id: "preview-id", slug: "preview-slug", name: "preview-name"},
  info: {
    type: "fetch",
    method: "POST",
    url: "https://example.com/path?q=1",
    cfJson: {colo: "LHR", asn: 13335},
    headers: [
      {name: "content-type", value: "text/plain"},
      {name: "x-custom", value: "vé"}
    ]
  },
  attributes: [
    {name: "str", value: "text"},
    {name: "bool", value: true},
    {name: "int", value: -9007199254740993n},
    {name: "float", value: -0},
    {name: "many", value: ["a", 2n]},
    {name: "none", value: []},
    {name: "strs", value: ["x", null]},
    {name: "bools", value: [false, null]},
    {name: "floats", value: [1.5, null]}
  ]
})VALUES"_kj;

// What the tail worker has received after the onset that startFullSession() sends with the
// entrypoint "function", which it expects to be FULL_ONSET.
kj::String takeReceivedAfterFullOnset(TestFixture& fixture) {
  auto lines = takeReceivedLines(fixture);
  KJ_ASSERT(lines.size() > 0);
  KJ_EXPECT(lines[0] == FULL_ONSET, lines[0]);
  return kj::strArray(lines.slice(1), "\n");
}

// What the tail worker has received after the onset, which other tests check.
kj::String takeReceivedAfterOnset(TestFixture& fixture) {
  auto lines = takeReceivedLines(fixture);
  KJ_ASSERT(lines.size() > 0);
  KJ_EXPECT(lines[0].startsWith("onset "), lines[0]);
  return kj::strArray(lines.slice(1), "\n");
}

// Serializes the value of the JavaScript expression `source` as a diagnostics channel message.
kj::Array<kj::byte> serialize(TestFixture& fixture, kj::StringPtr source) {
  kj::Array<kj::byte> message;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto script =
        jsg::check(v8::Script::Compile(js.v8Context(), v8::Local<v8::String>(js.str(source))));
    auto value = jsg::JsValue(jsg::check(script->Run(js.v8Context())));
    jsg::Serializer serializer(js);
    serializer.write(js, value);
    message = serializer.release().data;
  });
  return message;
}

// Fills in the fields every event has: a span context with a span ID and trace flags, an
// invocation ID whose high half is set, and a timestamp with sub-millisecond nanoseconds.
void setCommon(rpc::Trace::TailEvent::Builder event, uint32_t sequence) {
  auto context = event.initSpanContext();
  auto traceId = context.initTraceId();
  traceId.setHigh(0x0123456789abcdef);
  traceId.setLow(0xfedcba9876543210);
  context.getInfo().setSpanId(0x00000000000000ab);
  context.initTraceFlags().getValue().setSet(1);
  auto invocationId = event.initInvocationId();
  invocationId.setHigh(0x1111111111111111);
  invocationId.setLow(0x2222222222222222);
  event.setTimestampNs(1'700'000'000'123'456'789);
  event.setSequence(sequence);
}

void setAttribute(rpc::Trace::Attribute::Builder attribute,
    kj::StringPtr name,
    kj::FunctionParam<void(capnp::List<rpc::TagValue>::Builder)> values,
    uint count) {
  attribute.setName(name);
  values(attribute.initValue(count));
}

// Attributes with one value of each type, two values, no values, and one value of each array
// type, whose second element is empty.
void setAttributes(capnp::List<rpc::Trace::Attribute>::Builder attributes) {
  setAttribute(attributes[0], "str", [](auto v) { v[0].setString("text"); }, 1);
  setAttribute(attributes[1], "bool", [](auto v) { v[0].setBool(true); }, 1);
  setAttribute(attributes[2], "int", [](auto v) { v[0].setInt64(-9'007'199'254'740'993); }, 1);
  setAttribute(attributes[3], "float", [](auto v) { v[0].setFloat64(-0.0); }, 1);
  setAttribute(attributes[4], "many", [](auto v) {
    v[0].setString("a");
    v[1].setInt64(2);
  }, 2);
  setAttribute(attributes[5], "none", [](auto) {}, 0);
  setAttribute(attributes[6], "strs", [](auto v) {
    auto list = v[0].initStringArray(2);
    list[0].setValue("x");
    list[1].setNone();
  }, 1);
  setAttribute(attributes[7], "bools", [](auto v) {
    auto list = v[0].initBoolArray(2);
    list[0].setValue(false);
    list[1].setNone();
  }, 1);
  setAttribute(attributes[8], "floats", [](auto v) {
    auto list = v[0].initFloat64Array(2);
    list[0].setValue(1.5);
    list[1].setNone();
  }, 1);
}

// An attribute with one value.
void setOneAttribute(capnp::List<rpc::Trace::Attribute>::Builder attributes) {
  setAttribute(attributes[0], "k", [](auto v) { v[0].setString("v"); }, 1);
}

void setFetchInfo(rpc::Trace::FetchEventInfo::Builder fetch, kj::StringPtr cfJson) {
  fetch.setMethod(capnp::HttpMethod::POST);
  fetch.setUrl("https://example.com/path?q=1");
  fetch.setCfJson(cfJson);
  auto headers = fetch.initHeaders(2);
  headers[0].setName("content-type");
  headers[0].setValue("text/plain");
  headers[1].setName("x-custom");
  headers[1].setValue("vé");
}

// Starts a session whose onset has the given entrypoint, every optional worker field and a fetch
// event.
kj::Own<TailSession> startFullSession(TestFixture& fixture, kj::StringPtr entrypoint) {
  auto session = kj::heap<TailSession>(fixture);
  KJ_EXPECT(!session->report(1, [&](EventsBuilder events) {
    auto event = events[0];
    setCommon(event, 0);
    auto onset = event.getEvent().initOnset();
    onset.setExecutionModel(rpc::Trace::ExecutionModel::DURABLE_OBJECT);
    onset.setScriptName("my-script");
    auto version = onset.initScriptVersion();
    version.getId().setUpper(0x0123456789abcdef);
    version.getId().setLower(0x0fedcba987654321);
    version.setTag("v1");
    version.setMessage("first");
    onset.setDispatchNamespace("my-namespace");
    onset.setScriptId("my-script-id");
    auto tags = onset.initScriptTags(2);
    tags.set(0, "a");
    tags.set(1, "b");
    onset.setEntryPoint(entrypoint);
    auto preview = onset.initPreview();
    preview.setId("preview-id");
    preview.setSlug("preview-slug");
    preview.setName("preview-name");
    onset.setDurableObjectId("do-id");
    setFetchInfo(onset.initInfo().initFetch(), R"({"colo":"LHR","asn":13335})");
    onset.setSpanId(0x00000000000000cd);
    setAttributes(onset.initAttributes(9));
  }));
  return session;
}

// Sends the last event of a session: an outcome with sequence number `sequence`.
void reportOutcome(TailSession& session, uint32_t sequence) {
  KJ_EXPECT(session.report(1, [&](EventsBuilder events) {
    setCommon(events[0], sequence);
    events[0].getEvent().initOutcome().setOutcome(EventOutcome::OK);
  }));
}

// What the tail worker records for the outcome that reportOutcome() sends with sequence number
// `sequence`.
kj::String okOutcome(uint32_t sequence) {
  return kj::str("function common #", sequence,
      " {type: \"outcome\", outcome: \"ok\", cpuTime: 0, wallTime: 0}");
}

// Ends a session that startFullSession() started with the entrypoint "function" with an outcome
// with sequence number `sequence`. Returns what the tail worker received between FULL_ONSET and
// that outcome, having checked both.
kj::String finishFullSession(TestFixture& fixture, TailSession& session, uint32_t sequence) {
  reportOutcome(session, sequence);
  KJ_EXPECT(session.finish() == EventOutcome::OK);
  auto lines = takeReceivedLines(fixture);
  KJ_ASSERT(lines.size() >= 2);
  KJ_EXPECT(lines[0] == FULL_ONSET, lines[0]);
  KJ_EXPECT(lines.back() == okOutcome(sequence), lines.back());
  return kj::strArray(lines.slice(1, lines.size() - 1), "\n");
}

// Checks that a session fails on the batch for which report() returned `stop`. If it didn't, the
// session is ended with an outcome with sequence number `sequence`, so that the check of its
// outcome reports that instead of waiting forever.
void expectSessionFails(TailSession& session, bool stop, uint32_t sequence) {
  if (!stop) reportOutcome(session, sequence);
  KJ_EXPECT(session.finish() == EventOutcome::EXCEPTION);
}

// Runs a session whose onset has no optional fields, and whose info `setInfo` fills in. Without
// an entrypoint, tailStream() returns undefined, which ends the session.
void runBareOnsetSession(
    TestFixture& fixture, kj::FunctionParam<void(rpc::Trace::Onset::Builder)> setInfo) {
  TailSession session(fixture);
  auto stop = session.report(1, [&](EventsBuilder events) {
    auto event = events[0];
    // A span context with no span ID or trace flags, and IDs whose high half is zero.
    auto context = event.initSpanContext();
    context.initTraceId().setLow(0x2a);
    context.getInfo().setEmpty();
    event.initInvocationId().setLow(0x2b);
    event.setTimestampNs(-1'500'000);
    event.setSequence(0);
    auto onset = event.getEvent().initOnset();
    setInfo(onset);
  });
  KJ_ASSERT(stop);
  KJ_EXPECT(session.finish() == EventOutcome::OK);
}

// Fills `events` with one event of each kind after the onset, ending with the outcome. The
// diagnostics channel event carries `message`.
constexpr uint EVENTS_AFTER_ONSET = 14;
void setEventsAfterOnset(EventsBuilder events, kj::ArrayPtr<const kj::byte> message) {
  uint i = 0;
  auto next = [&]() {
    auto event = events[i];
    setCommon(event, i + 1);
    ++i;
    return event.getEvent();
  };

  {
    auto open = next().initSpanOpen();
    open.setOperationName("fetch-span");
    open.setSpanId(0xffffffffffffffff);
    setFetchInfo(open.getInfo().initFetch(), "");
  }
  {
    auto update = next().initSpanUpdate();
    auto status = update.getInfo().initStatus();
    status.setCode(rpc::SpanStatusCode::ERROR);
    status.getMessage().setText("it failed");
  }
  {
    auto links = next().initSpanLinks().initLinks(2);
    auto context = links[0].initContext();
    context.initTraceId().setLow(0x1);
    context.getInfo().setSpanId(0x2);
    context.initTraceFlags().getValue().setSet(3);
    setOneAttribute(links[0].initAttributes(1));
    links[0].setDroppedAttributesCount(4);
    links[1].initContext().initTraceId().setHigh(0x5);
  }
  setOneAttribute(next().initAttribute(1));
  {
    auto log = next().initLog();
    log.setTimestampNs(1);
    log.setLogLevel(rpc::Trace::Log::Level::WARN);
    log.setMessage(R"(["hello",{"a":1}])");
    auto slots = log.initErrorInfo(3);
    auto withStack = slots[0].initInfo();
    withStack.setName("TypeError");
    withStack.setMessage("bad");
    withStack.setStack("    at f (a.js:1:1)");
    auto noStack = slots[1].initInfo();
    noStack.setName("Error");
    noStack.setMessage("no stack");
    slots[2].setNone();
  }
  {
    auto log = next().initLog();
    log.setLogLevel(rpc::Trace::Log::Level::DEBUG_);
    log.setMessage(R"(["cut off)");
    log.setTruncated(true);
  }
  {
    auto exception = next().initException();
    exception.setName("RangeError");
    exception.setMessage("out of range");
    exception.setStack("RangeError: out of range\n    at g (b.js:2:2)");
    exception.getCode().setText("ERR_OUT_OF_RANGE");
  }
  {
    auto exception = next().initException();
    exception.setName("Error");
    exception.setMessage("numbered");
    exception.getCode().setNumber(42.5);
  }
  {
    auto channelEvent = next().initDiagnosticChannelEvent();
    channelEvent.setChannel("my-channel");
    channelEvent.setMessage(message);
  }
  {
    auto diagnostics = next().initStreamDiagnostics();
    diagnostics.getDiagnostic().initDroppedEvents().setCount(7);
  }
  next().initReturn().getInfo().initFetch().setStatusCode(204);
  next().initReturn().getInfo().setEmpty();
  next().initSpanClose().setOutcome(EventOutcome::EXCEEDED_CPU);
  {
    auto outcome = next().initOutcome();
    outcome.setOutcome(EventOutcome::OK);
    outcome.setCpuTime(12);
    outcome.setWallTime(345);
  }
  KJ_ASSERT(i == EVENTS_AFTER_ONSET);
}

// Runs a session whose onset startFullSession() sends with `entrypoint`, followed by a batch of
// every kind of event that setEventsAfterOnset() fills in.
void runEveryKindOfEvent(TestFixture& fixture, kj::StringPtr entrypoint) {
  auto message = serialize(fixture, "1"_kj);
  auto session = startFullSession(fixture, entrypoint);
  KJ_EXPECT(session->report(
      EVENTS_AFTER_ONSET, [&](EventsBuilder events) { setEventsAfterOnset(events, message); }));
  KJ_EXPECT(session->finish() == EventOutcome::OK);
}

KJ_TEST("a function handler receives every kind of event") {
  TestFixture fixture(tailWorker());
  runEveryKindOfEvent(fixture, "function");
  auto received = takeReceivedAfterFullOnset(fixture);
  KJ_EXPECT(received ==
          R"VALUES(function common #1 {
  type: "spanOpen",
  name: "fetch-span",
  spanId: "ffffffffffffffff",
  info: {
    type: "fetch",
    method: "POST",
    url: "https://example.com/path?q=1",
    headers: [
      {name: "content-type", value: "text/plain"},
      {name: "x-custom", value: "vé"}
    ]
  }
}
function common #2 {
  type: "spanUpdate",
  info: {type: "status", status: {code: "error", message: "it failed"}}
}
function common #3 {
  type: "spanLinks",
  links: [
    {
      context: {
        traceId: "00000000000000000000000000000001",
        spanId: "0000000000000002",
        traceFlags: 3
      },
      attributes: [{name: "k", value: "v"}],
      droppedAttributesCount: 4
    },
    {
      context: {traceId: "00000000000000050000000000000000"},
      attributes: [],
      droppedAttributesCount: 0
    }
  ]
}
function common #4 {type: "attributes", info: [{name: "k", value: "v"}]}
function common #5 {
  type: "log",
  level: "warn",
  message: ["hello", {a: 1}],
  errorInfo: [
    {name: "TypeError", message: "bad", stack: "    at f (a.js:1:1)"},
    {name: "Error", message: "no stack"},
    null
  ]
}
function common #6 {
  type: "log",
  level: "debug",
  message: "[\"cut off",
  truncated: true
}
function common #7 {
  type: "exception",
  code: "ERR_OUT_OF_RANGE",
  name: "RangeError",
  message: "out of range",
  stack: "RangeError: out of range\n    at g (b.js:2:2)"
}
function common #8 {
  type: "exception",
  code: 42.5,
  name: "Error",
  message: "numbered"
}
function common #9 {
  type: "diagnosticChannel",
  channel: "my-channel",
  message: 1
}
function common #10 {
  type: "streamDiagnostic",
  diagnostic: {diagnosticsType: "droppedEvents", count: 7}
}
function common #11 {type: "return", info: {type: "fetch", statusCode: 204}}
function common #12 {type: "return"}
function common #13 {type: "spanClose", outcome: "exceededCpu"}
function common #14 {type: "outcome", outcome: "ok", cpuTime: 12, wallTime: 345})VALUES"_kj,
      received);
}

KJ_TEST("an object handler is asked for the handler of each kind of event") {
  // This records only the handler names looked up and the event types. The values are those
  // that the function handler test checks.
  TestFixture fixture(tailWorker());
  runEveryKindOfEvent(fixture, "object");
  auto received = takeReceivedAfterOnset(fixture);
  KJ_EXPECT(received ==
          R"VALUES(get then
get spanOpen
spanOpen spanOpen
get spanUpdate
spanUpdate spanUpdate
get spanLinks
spanLinks spanLinks
get attributes
attributes attributes
get log
log log
get log
log log
get exception
exception exception
get exception
exception exception
get diagnosticChannel
diagnosticChannel diagnosticChannel
get streamDiagEvent
streamDiagEvent streamDiagnostic
get return
return return
get return
return return
get spanClose
spanClose spanClose
get outcome
outcome outcome)VALUES"_kj,
      received);
}

KJ_TEST("setters on Object.prototype see the properties of each event set in order") {
  auto source = kj::str(SETTERS, TAIL_WORKER);
  TestFixture fixture({.mainModuleSource = source.asPtr()});
  runEveryKindOfEvent(fixture, "function");
  auto received = takeReceived(fixture);
  KJ_EXPECT(received ==
          R"VALUES(onset sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type executionModel spanId dispatchNamespace entrypoint
    durableObjectId scriptName scriptTags id tag message scriptVersion id slug
    name preview type method url cfJson name value name value headers info name
    value name value name value name value name value name value name value name
    value name value attributes event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type name spanId type method url name value name value headers info
    event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type type code message status info event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type traceId spanId traceFlags context name value attributes
    droppedAttributesCount traceId context attributes droppedAttributesCount
    links event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type name value info event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type level message name message stack name message errorInfo event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type level message truncated event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type code name message stack event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type code name message event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type channel message event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type diagnosticsType count diagnostic event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type type statusCode info event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type outcome event
function sets: traceId spanId traceFlags spanContext invocationId timestamp
    sequence type outcome cpuTime wallTime event)VALUES"_kj,
      received);
}

KJ_TEST("spans are opened with each kind of info, renamed, and given each status") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(9, [](EventsBuilder events) {
    for (auto i: kj::indices(events)) setCommon(events[i], i + 1);
    events[0].getEvent().initSpanOpen().getInfo().setEmpty();
    {
      auto open = events[1].getEvent().initSpanOpen();
      open.setOperationName("rpc");
      open.getInfo().initJsRpc().setMethodName("myMethod");
    }
    {
      auto open = events[2].getEvent().initSpanOpen();
      open.setOperationName("custom");
      setOneAttribute(open.getInfo().initCustom(1));
    }
    events[3].getEvent().initSpanUpdate().getInfo().setName("renamed");
    {
      auto status = events[4].getEvent().initSpanUpdate().getInfo().initStatus();
      status.setCode(rpc::SpanStatusCode::UNSET);
    }
    {
      // A message is kept only for an error.
      auto status = events[5].getEvent().initSpanUpdate().getInfo().initStatus();
      status.setCode(rpc::SpanStatusCode::OK);
      status.getMessage().setText("dropped");
    }
    {
      auto status = events[6].getEvent().initSpanUpdate().getInfo().initStatus();
      status.setCode(rpc::SpanStatusCode::ERROR);
      status.getMessage().setNone();
    }
    events[7].getEvent().initSpanClose().setOutcome(EventOutcome::ABORTED);
    events[8].getEvent().initAttribute(0);
  }));
  auto received = finishFullSession(fixture, *session, 10);
  KJ_EXPECT(received ==
          R"VALUES(function common #1 {type: "spanOpen", name: "", spanId: "0000000000000000"}
function common #2 {
  type: "spanOpen",
  name: "rpc",
  spanId: "0000000000000000",
  info: {type: "jsrpc"}
}
function common #3 {
  type: "spanOpen",
  name: "custom",
  spanId: "0000000000000000",
  info: {type: "attributes", info: [{name: "k", value: "v"}]}
}
function common #4 {type: "spanUpdate", info: {type: "name", name: "renamed"}}
function common #5 {
  type: "spanUpdate",
  info: {type: "status", status: {code: "unset"}}
}
function common #6 {
  type: "spanUpdate",
  info: {type: "status", status: {code: "ok"}}
}
function common #7 {
  type: "spanUpdate",
  info: {type: "status", status: {code: "error"}}
}
function common #8 {type: "spanClose", outcome: "aborted"}
function common #9 {type: "attributes", info: []})VALUES"_kj,
      received);
}

KJ_TEST("each outcome and log level has its name") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  constexpr EventOutcome OUTCOMES[] = {
    EventOutcome::UNKNOWN,
    EventOutcome::OK,
    EventOutcome::EXCEPTION,
    EventOutcome::EXCEEDED_CPU,
    EventOutcome::KILL_SWITCH,
    EventOutcome::DAEMON_DOWN,
    EventOutcome::SCRIPT_NOT_FOUND,
    EventOutcome::CANCELED,
    EventOutcome::EXCEEDED_MEMORY,
    EventOutcome::LOAD_SHED,
    EventOutcome::RESPONSE_STREAM_DISCONNECTED,
    EventOutcome::INTERNAL_ERROR,
    EventOutcome::EXCEEDED_WALL_TIME,
    EventOutcome::ABORTED,
  };
  constexpr rpc::Trace::Log::Level LEVELS[] = {
    rpc::Trace::Log::Level::DEBUG_,
    rpc::Trace::Log::Level::INFO,
    rpc::Trace::Log::Level::LOG,
    rpc::Trace::Log::Level::WARN,
    rpc::Trace::Log::Level::ERROR,
  };
  KJ_EXPECT(!session->report(kj::size(OUTCOMES) + kj::size(LEVELS), [&](EventsBuilder events) {
    uint i = 0;
    for (auto outcome: OUTCOMES) {
      setCommon(events[i], i + 1);
      events[i++].getEvent().initSpanClose().setOutcome(outcome);
    }
    for (auto level: LEVELS) {
      setCommon(events[i], i + 1);
      auto log = events[i++].getEvent().initLog();
      log.setLogLevel(level);
      log.setMessage("null");
    }
  }));
  KJ_EXPECT(session->report(1, [&](EventsBuilder events) {
    setCommon(events[0], kj::size(OUTCOMES) + kj::size(LEVELS) + 1);
    events[0].getEvent().initOutcome().setOutcome(EventOutcome::CANCELED);
  }));
  KJ_EXPECT(session->finish() == EventOutcome::OK);
  auto received = takeReceivedAfterFullOnset(fixture);
  KJ_EXPECT(received ==
          R"VALUES(function common #1 {type: "spanClose", outcome: "unknown"}
function common #2 {type: "spanClose", outcome: "ok"}
function common #3 {type: "spanClose", outcome: "exception"}
function common #4 {type: "spanClose", outcome: "exceededCpu"}
function common #5 {type: "spanClose", outcome: "killSwitch"}
function common #6 {type: "spanClose", outcome: "daemonDown"}
function common #7 {type: "spanClose", outcome: "scriptNotFound"}
function common #8 {type: "spanClose", outcome: "canceled"}
function common #9 {type: "spanClose", outcome: "exceededMemory"}
function common #10 {type: "spanClose", outcome: "loadShed"}
function common #11 {type: "spanClose", outcome: "responseStreamDisconnected"}
function common #12 {type: "spanClose", outcome: "internalError"}
function common #13 {type: "spanClose", outcome: "exceededWallTime"}
function common #14 {type: "spanClose", outcome: "aborted"}
function common #15 {type: "log", level: "debug", message: null}
function common #16 {type: "log", level: "info", message: null}
function common #17 {type: "log", level: "log", message: null}
function common #18 {type: "log", level: "warn", message: null}
function common #19 {type: "log", level: "error", message: null}
function common #20 {
  type: "outcome",
  outcome: "canceled",
  cpuTime: 0,
  wallTime: 0
})VALUES"_kj,
      received);
}

KJ_TEST("a diagnostics channel message is deserialized") {
  TestFixture fixture(tailWorker());
  // Values that JSON can't carry, so they show the message was deserialized.
  auto message = serialize(fixture, R"(({
    n: 1, s: "x", a: [true, null, undefined], big: 123n, date: new Date(5), re: /a+/gi,
    nested: { deep: [{ x: -0 }] },
    map: new Map([[1, "one"], ["k", { v: 2 }]]), set: new Set([2, "b"]),
    bytes: new Uint8Array([1, 2, 255]),
  }))"_kj);

  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(1, [&](EventsBuilder events) {
    setCommon(events[0], 1);
    auto event = events[0].getEvent().initDiagnosticChannelEvent();
    event.setChannel("my-channel");
    event.setMessage(message);
  }));
  auto received = finishFullSession(fixture, *session, 2);
  KJ_EXPECT(received ==
          R"VALUES(function common #1 {
  type: "diagnosticChannel",
  channel: "my-channel",
  message: {
    n: 1,
    s: "x",
    a: [true, null, undefined],
    big: 123n,
    date: Date(5),
    re: RegExp(/a+/gi),
    nested: {deep: [{x: -0}]},
    map: Map{1 => "one", "k" => {v: 2}},
    set: Set{2, "b"},
    bytes: Uint8Array {0: 1, 1: 2, 2: 255}
  }
})VALUES"_kj,
      received);
}

KJ_TEST("an onset has each kind of event info") {
  // The tail worker records only the info of each onset. The rest is that of every bare onset.
  auto source = kj::str("globalThis.pick = (event) => event.event.info;", TAIL_WORKER);
  TestFixture fixture({.mainModuleSource = source.asPtr()});
  runBareOnsetSession(fixture, [](auto onset) { onset.initInfo().initJsRpc().setMethodName("m"); });
  runBareOnsetSession(fixture, [](auto onset) {
    auto scheduled = onset.initInfo().initScheduled();
    scheduled.setScheduledTime(1234.5);
    scheduled.setCron("*/5 * * * *");
  });
  runBareOnsetSession(fixture,
      [](auto onset) { onset.initInfo().initAlarm().setScheduledTimeMs(1'700'000'000'000); });
  runBareOnsetSession(fixture, [](auto onset) {
    auto queue = onset.initInfo().initQueue();
    queue.setQueueName("q");
    queue.setBatchSize(10);
  });
  runBareOnsetSession(fixture, [](auto onset) {
    auto email = onset.initInfo().initEmail();
    email.setMailFrom("a@example.com");
    email.setRcptTo("b@example.com");
    email.setRawSize(99);
  });
  runBareOnsetSession(fixture, [](auto onset) {
    // A trace item without a script name.
    auto traces = onset.initInfo().initTrace().initTraces(2);
    traces[0].setScriptName("traced");
  });
  runBareOnsetSession(fixture,
      [](auto onset) { onset.initInfo().initHibernatableWebSocket().getType().setMessage(); });
  runBareOnsetSession(fixture, [](auto onset) {
    auto close = onset.initInfo().initHibernatableWebSocket().getType().initClose();
    close.setCode(1006);
    close.setWasClean(false);
  });
  runBareOnsetSession(fixture,
      [](auto onset) { onset.initInfo().initHibernatableWebSocket().getType().setError(); });
  runBareOnsetSession(fixture, [](auto onset) { onset.initInfo().initConnect(); });
  runBareOnsetSession(fixture, [](auto onset) {
    onset.initInfo().initOnHibernate().setReason(
        rpc::Trace::OnHibernateEventInfo::Reason::INACTIVE);
  });
  runBareOnsetSession(fixture, [](auto onset) {
    onset.initInfo().initOnHibernate().setReason(
        rpc::Trace::OnHibernateEventInfo::Reason::CODE_UPDATED);
  });
  runBareOnsetSession(fixture, [](auto onset) {
    onset.initInfo().initOnHibernate().setReason(rpc::Trace::OnHibernateEventInfo::Reason::SYSTEM);
  });
  runBareOnsetSession(fixture, [](auto onset) { onset.initInfo().initCustom(); });
  // Then values at the limits of their types.
  runBareOnsetSession(fixture, [](auto onset) {
    auto scheduled = onset.initInfo().initScheduled();
    scheduled.setScheduledTime(kj::nan());
    scheduled.setCron("");
  });
  runBareOnsetSession(
      fixture, [](auto onset) { onset.initInfo().initAlarm().setScheduledTimeMs(-1); });
  runBareOnsetSession(fixture, [](auto onset) {
    auto queue = onset.initInfo().initQueue();
    queue.setQueueName("");
    queue.setBatchSize(kj::maxValue);
  });
  runBareOnsetSession(fixture, [](auto onset) {
    auto email = onset.initInfo().initEmail();
    email.setMailFrom("");
    email.setRcptTo("");
    email.setRawSize(kj::maxValue);
  });
  runBareOnsetSession(fixture, [](auto onset) {
    auto close = onset.initInfo().initHibernatableWebSocket().getType().initClose();
    close.setCode(kj::maxValue);
    close.setWasClean(true);
  });
  auto received = takeReceived(fixture);
  KJ_EXPECT(received == R"VALUES(onset {type: "jsrpc"}
onset {type: "scheduled", scheduledTime: Date(1234), cron: "*/5 * * * *"}
onset {type: "alarm", scheduledTime: Date(1700000000000)}
onset {type: "queue", queueName: "q", batchSize: 10}
onset {type: "email", mailFrom: "a@example.com", rcptTo: "b@example.com", rawSize: 99}
onset {type: "trace", traces: ["traced", ""]}
onset {type: "hibernatableWebSocket", info: {type: "message"}}
onset {
  type: "hibernatableWebSocket",
  info: {type: "close", code: 1006, wasClean: false}
}
onset {type: "hibernatableWebSocket", info: {type: "error"}}
onset {type: "connect"}
onset {type: "onHibernate", reason: "inactive"}
onset {type: "onHibernate", reason: "codeUpdated"}
onset {type: "onHibernate", reason: "system"}
onset {type: "custom"}
onset {type: "scheduled", scheduledTime: Date(NaN), cron: ""}
onset {type: "alarm", scheduledTime: Date(-1)}
onset {type: "queue", queueName: "", batchSize: 4294967295}
onset {type: "email", mailFrom: "", rcptTo: "", rawSize: 4294967295}
onset {
  type: "hibernatableWebSocket",
  info: {type: "close", code: 65535, wasClean: true}
})VALUES"_kj,
      received);
}

KJ_TEST("an enumerant unknown to the schema is named by its number") {
  TestFixture fixture(tailWorker());
  runBareOnsetSession(fixture, [](auto onset) {
    onset.setExecutionModel(static_cast<rpc::Trace::ExecutionModel>(7));
    onset.initInfo().initOnHibernate().setReason(
        static_cast<rpc::Trace::OnHibernateEventInfo::Reason>(9));
  });
  auto received = takeReceived(fixture);
  KJ_EXPECT(received ==
          R"VALUES(onset bare #0 {
  type: "onset",
  executionModel: "7",
  spanId: "0000000000000000",
  info: {type: "onHibernate", reason: "9"}
})VALUES"_kj,
      received);
}

// Sets the discriminant of the union in `Union`, a struct or a group, to `value`, which the schema
// may not know. `parent` is the struct that holds the discriminant: `Union` itself, or the struct
// that the group is part of.
template <typename Union, typename Builder>
void setDiscriminant(Builder parent, uint16_t value) {
  auto offset = capnp::Schema::from<Union>().getProto().getStruct().getDiscriminantOffset();
  // The offset counts 16-bit words, which are little-endian.
  auto data = capnp::AnyStruct::Builder(kj::mv(parent)).getDataSection();
  data[offset * 2] = value & 0xff;
  data[offset * 2 + 1] = value >> 8;
}

KJ_TEST("a union member unknown to the schema is read as absent where it can be") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(5, [](EventsBuilder events) {
    for (auto i: kj::indices(events)) setCommon(events[i], i + 1);
    {
      auto exception = events[0].getEvent().initException();
      exception.setName("Error");
      exception.setMessage("a code of an unknown kind");
      exception.getCode().setText("dropped");
      setDiscriminant<rpc::Trace::Exception::Code>(exception, 99);
    }
    {
      auto status = events[1].getEvent().initSpanUpdate().getInfo().initStatus();
      status.setCode(rpc::SpanStatusCode::ERROR);
      status.getMessage().setText("dropped");
      setDiscriminant<rpc::SpanStatus::Message>(status, 99);
    }
    {
      // A status code unknown to the schema is read as unset, so its message is dropped.
      auto status = events[2].getEvent().initSpanUpdate().getInfo().initStatus();
      status.setCode(static_cast<rpc::SpanStatusCode>(99));
      status.getMessage().setText("dropped");
    }
    {
      auto log = events[3].getEvent().initLog();
      log.setMessage("null");
      auto slot = log.initErrorInfo(1)[0];
      slot.initInfo().setName("Error");
      setDiscriminant<rpc::Trace::ErrorInfoSlot>(slot, 99);
    }
    {
      auto attributes = events[4].getEvent().initAttribute(3);
      setAttribute(attributes[0], "strs", [](auto v) {
        auto element = v[0].initStringArray(1)[0];
        element.setValue("dropped");
        setDiscriminant<rpc::OptionalString>(element, 99);
      }, 1);
      setAttribute(attributes[1], "bools", [](auto v) {
        auto element = v[0].initBoolArray(1)[0];
        element.setValue(true);
        setDiscriminant<rpc::OptionalBool>(element, 99);
      }, 1);
      setAttribute(attributes[2], "floats", [](auto v) {
        auto element = v[0].initFloat64Array(1)[0];
        element.setValue(1.5);
        setDiscriminant<rpc::OptionalFloat64>(element, 99);
      }, 1);
    }
  }));
  auto received = finishFullSession(fixture, *session, 6);
  KJ_EXPECT(received ==
          R"VALUES(function common #1 {
  type: "exception",
  name: "Error",
  message: "a code of an unknown kind"
}
function common #2 {
  type: "spanUpdate",
  info: {type: "status", status: {code: "error"}}
}
function common #3 {
  type: "spanUpdate",
  info: {type: "status", status: {code: "unset"}}
}
function common #4 {
  type: "log",
  level: "debug",
  message: null,
  errorInfo: [null]
}
function common #5 {
  type: "attributes",
  info: [
    {name: "strs", value: [null]},
    {name: "bools", value: [null]},
    {name: "floats", value: [null]}
  ]
})VALUES"_kj,
      received);
}

KJ_TEST("a fetch has each HTTP method") {
  // The tail worker records only the method of the onset and each span opened, and the type of
  // other events.
  auto source = kj::str(R"SCRIPT(
    globalThis.pick = (event) => event.event.info?.method ?? event.event.type;
  )SCRIPT",
      TAIL_WORKER);
  TestFixture fixture({.mainModuleSource = source.asPtr()});
  auto session = startFullSession(fixture, "function");
  constexpr uint KNOWN = static_cast<uint>(capnp::HttpMethod::OTHER);
  KJ_EXPECT(!session->report(KNOWN + 3, [&](EventsBuilder events) {
    auto fetch = [&](uint i) {
      setCommon(events[i], i + 1);
      return events[i].getEvent().initSpanOpen().getInfo().initFetch();
    };
    for (auto i: kj::zeroTo(KNOWN)) fetch(i).setMethod(static_cast<capnp::HttpMethod>(i));
    // A method kj doesn't list, one it lists but sent as one it doesn't, and a name that is
    // ignored because the method isn't `other`.
    {
      auto info = fetch(KNOWN);
      info.setMethod(capnp::HttpMethod::OTHER);
      info.setMethodName("BLOCK");
    }
    {
      auto info = fetch(KNOWN + 1);
      info.setMethod(capnp::HttpMethod::OTHER);
      info.setMethodName("GET");
    }
    {
      auto info = fetch(KNOWN + 2);
      info.setMethod(capnp::HttpMethod::PUT);
      info.setMethodName("BLOCK");
    }
  }));
  reportOutcome(*session, KNOWN + 4);
  KJ_EXPECT(session->finish() == EventOutcome::OK);
  auto received = takeReceived(fixture);
  KJ_EXPECT(received ==
          R"VALUES(onset "POST"
function "GET"
function "HEAD"
function "POST"
function "PUT"
function "DELETE"
function "PATCH"
function "PURGE"
function "OPTIONS"
function "TRACE"
function "COPY"
function "LOCK"
function "MKCOL"
function "MOVE"
function "PROPFIND"
function "PROPPATCH"
function "SEARCH"
function "UNLOCK"
function "ACL"
function "REPORT"
function "MKACTIVITY"
function "CHECKOUT"
function "MERGE"
function "MSEARCH"
function "NOTIFY"
function "SUBSCRIBE"
function "UNSUBSCRIBE"
function "QUERY"
function "BAN"
function "BLOCK"
function "GET"
function "PUT"
function "outcome")VALUES"_kj,
      received);
}

KJ_TEST("attribute values at the limits of their types") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(1, [](EventsBuilder events) {
    setCommon(events[0], 1);
    auto attributes = events[0].getEvent().initAttribute(16);
    uint i = 0;
    auto add = [&](kj::StringPtr name, auto set) { setAttribute(attributes[i++], name, set, 1); };
    add("max", [](auto v) { v[0].setInt64(kj::maxValue); });
    add("min", [](auto v) { v[0].setInt64(kj::minValue); });
    add("nan", [](auto v) { v[0].setFloat64(kj::nan()); });
    add("inf", [](auto v) { v[0].setFloat64(kj::inf()); });
    add("-inf", [](auto v) { v[0].setFloat64(-kj::inf()); });
    add("2^53+2", [](auto v) { v[0].setFloat64(9'007'199'254'740'994.0); });
    add("", [](auto v) { v[0].setString(""); });
    add("text", [](auto v) { v[0].setString("é\xf0\x9f\x98\x80"); });
    // An empty array of each type; the schema says an empty array is an empty stringArray.
    add("emptyStrs", [](auto v) { v[0].initStringArray(0); });
    add("emptyBools", [](auto v) { v[0].initBoolArray(0); });
    add("emptyFloats", [](auto v) { v[0].initFloat64Array(0); });
    // A one-element array is distinct from the scalar.
    add("oneStr", [](auto v) { v[0].initStringArray(1)[0].setValue("only"); });
    add("floatEdges", [](auto v) {
      auto list = v[0].initFloat64Array(3);
      list[0].setValue(kj::nan());
      list[1].setValue(-0.0);
      list[2].setValue(-kj::inf());
    });
    // Two attributes with the same name, and several values one of which is an array.
    add("dup", [](auto v) { v[0].setString("first"); });
    add("dup", [](auto v) { v[0].setString("second"); });
    setAttribute(attributes[i++], "nested", [](auto v) {
      v[0].initStringArray(1)[0].setValue("x");
      v[1].setBool(false);
    }, 2);
    KJ_ASSERT(i == attributes.size());
  }));
  auto received = finishFullSession(fixture, *session, 2);
  KJ_EXPECT(received ==
          R"VALUES(function common #1 {
  type: "attributes",
  info: [
    {name: "max", value: 9223372036854775807n},
    {name: "min", value: -9223372036854775808n},
    {name: "nan", value: NaN},
    {name: "inf", value: Infinity},
    {name: "-inf", value: -Infinity},
    {name: "2^53+2", value: 9007199254740994},
    {name: "", value: ""},
    {name: "text", value: "é😀"},
    {name: "emptyStrs", value: []},
    {name: "emptyBools", value: []},
    {name: "emptyFloats", value: []},
    {name: "oneStr", value: ["only"]},
    {name: "floatEdges", value: [NaN, -0, -Infinity]},
    {name: "dup", value: "first"},
    {name: "dup", value: "second"},
    {name: "nested", value: [["x"], false]}
  ]
})VALUES"_kj,
      received);
}

KJ_TEST("text that is empty, outside ASCII, or not UTF-8") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  // Text with a NUL inside it, which capnp allows.
  const kj::StringPtr WITH_NUL("a\0b", 3);
  KJ_EXPECT(!session->report(8, [&](EventsBuilder events) {
    for (auto i: kj::indices(events)) setCommon(events[i], i + 1);
    {
      auto open = events[0].getEvent().initSpanOpen();
      open.setOperationName("");
      open.setSpanId(0);
      auto fetch = open.getInfo().initFetch();
      fetch.setMethod(capnp::HttpMethod::GET);
      fetch.setUrl("https://例え.jp/ü?q=é");
      fetch.setCfJson("null");
      auto headers = fetch.initHeaders(3);
      headers[0].setName("");
      headers[0].setValue("");
      headers[1].setName("x-truncated-utf8");
      headers[1].setValue("\xc3");
      headers[2].setName("x-nul");
      headers[2].setValue(WITH_NUL);
    }
    // An exception with every field empty or absent.
    events[1].getEvent().initException();
    {
      auto exception = events[2].getEvent().initException();
      exception.setName("Ünïcode");
      exception.setMessage("not \xff\xfe UTF-8");
      exception.setStack("");
      exception.getCode().setText("");
    }
    {
      // JSON with text outside the BMP, an integer beyond 2^53, a lone surrogate, and an own
      // property named __proto__.
      auto log = events[3].getEvent().initLog();
      log.setLogLevel(rpc::Trace::Log::Level::INFO);
      log.setMessage(R"(["é😀",9007199254740993,"\ud800",{"__proto__":1}])");
      log.initErrorInfo(0);
    }
    {
      auto log = events[4].getEvent().initLog();
      log.setMessage("");
      log.setTruncated(true);
      auto info = log.initErrorInfo(1)[0].initInfo();
      info.setName("");
      info.setMessage("");
      info.setStack("");
    }
    {
      auto attributes = events[5].getEvent().initAttribute(2);
      setAttribute(attributes[0], "not-utf8", [](auto v) { v[0].setString("\xff"); }, 1);
      setAttribute(attributes[1], "nul", [&](auto v) { v[0].setString(WITH_NUL); }, 1);
    }
    events[6].getEvent().initSpanUpdate().getInfo().setName("");
    {
      auto status = events[7].getEvent().initSpanUpdate().getInfo().initStatus();
      status.setCode(rpc::SpanStatusCode::ERROR);
      status.getMessage().setText("");
    }
  }));
  auto received = finishFullSession(fixture, *session, 9);
  KJ_EXPECT(received ==
          R"VALUES(function common #1 {
  type: "spanOpen",
  name: "",
  spanId: "0000000000000000",
  info: {
    type: "fetch",
    method: "GET",
    url: "https://例え.jp/ü?q=é",
    cfJson: null,
    headers: [
      {name: "", value: ""},
      {name: "x-truncated-utf8", value: "�"},
      {name: "x-nul", value: "a\u0000b"}
    ]
  }
}
function common #2 {type: "exception", name: "", message: ""}
function common #3 {
  type: "exception",
  code: "",
  name: "Ünïcode",
  message: "not �� UTF-8",
  stack: ""
}
function common #4 {
  type: "log",
  level: "info",
  message: ["é😀", 9007199254740992, "\ud800", {__proto__: 1}],
  errorInfo: []
}
function common #5 {
  type: "log",
  level: "debug",
  message: "",
  truncated: true,
  errorInfo: [{name: "", message: "", stack: ""}]
}
function common #6 {
  type: "attributes",
  info: [{name: "not-utf8", value: "�"}, {name: "nul", value: "a\u0000b"}]
}
function common #7 {type: "spanUpdate", info: {type: "name", name: ""}}
function common #8 {
  type: "spanUpdate",
  info: {type: "status", status: {code: "error", message: ""}}
})VALUES"_kj,
      received);
}

KJ_TEST("numbers at the limits of their types") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(8, [](EventsBuilder events) {
    for (auto i: kj::zeroTo(7)) setCommon(events[i], i + 1);
    {
      // IDs with every bit set, trace flags that are set to zero, the epoch, and the highest
      // sequence number.
      auto event = events[0];
      auto context = event.initSpanContext();
      auto traceId = context.initTraceId();
      traceId.setHigh(kj::maxValue);
      traceId.setLow(kj::maxValue);
      context.getInfo().setSpanId(kj::maxValue);
      context.initTraceFlags().getValue().setSet(0);
      auto invocationId = event.initInvocationId();
      invocationId.setHigh(kj::maxValue);
      invocationId.setLow(kj::maxValue);
      event.setTimestampNs(0);
      event.setSequence(kj::maxValue);
      event.getEvent().initSpanLinks().initLinks(0);
    }
    {
      // A link with a zero trace ID, no span ID, every trace flag, and no attributes.
      auto link = events[1].getEvent().initSpanLinks().initLinks(1)[0];
      link.initContext().initTraceId();
      link.getContext().initTraceFlags().getValue().setSet(0xff);
      link.initAttributes(0);
      link.setDroppedAttributesCount(kj::maxValue);
    }
    events[2].getEvent().initReturn().getInfo().initFetch().setStatusCode(0);
    events[3].getEvent().initReturn().getInfo().initFetch().setStatusCode(kj::maxValue);
    events[4].getEvent().initStreamDiagnostics().getDiagnostic().initDroppedEvents().setCount(
        kj::maxValue);
    events[5].setTimestampNs(kj::maxValue);
    events[5].getEvent().initSpanClose();
    events[6].setTimestampNs(kj::minValue);
    events[6].getEvent().initSpanClose();
    // No span context or invocation ID at all, so both IDs are zero, and the timestamp and
    // sequence number left at zero.
    events[7].getEvent().initSpanClose();
  }));
  KJ_EXPECT(session->report(1, [](EventsBuilder events) {
    setCommon(events[0], 9);
    auto outcome = events[0].getEvent().initOutcome();
    outcome.setOutcome(EventOutcome::OK);
    outcome.setCpuTime(0);
    // The most milliseconds that fit in a kj::Duration.
    outcome.setWallTime(9'223'372'036'854);
  }));
  KJ_EXPECT(session->finish() == EventOutcome::OK);
  auto received = takeReceivedAfterFullOnset(fixture);
  KJ_EXPECT(received ==
          R"VALUES(function {
  spanContext: {
    traceId: "ffffffffffffffffffffffffffffffff",
    spanId: "ffffffffffffffff",
    traceFlags: 0
  },
  invocationId: "ffffffffffffffffffffffffffffffff",
  timestamp: Date(0),
  sequence: 4294967295,
  event: {type: "spanLinks", links: []}
}
function common #2 {
  type: "spanLinks",
  links: [
    {
      context: {traceId: "00000000000000000000000000000000", traceFlags: 255},
      attributes: [],
      droppedAttributesCount: 4294967295
    }
  ]
}
function common #3 {type: "return", info: {type: "fetch", statusCode: 0}}
function common #4 {type: "return", info: {type: "fetch", statusCode: 65535}}
function common #5 {
  type: "streamDiagnostic",
  diagnostic: {diagnosticsType: "droppedEvents", count: 4294967295}
}
function {
  spanContext: {
    traceId: "0123456789abcdeffedcba9876543210",
    spanId: "00000000000000ab",
    traceFlags: 1
  },
  invocationId: "11111111111111112222222222222222",
  timestamp: Date(9223372036854),
  sequence: 6,
  event: {type: "spanClose", outcome: "unknown"}
}
function {
  spanContext: {
    traceId: "0123456789abcdeffedcba9876543210",
    spanId: "00000000000000ab",
    traceFlags: 1
  },
  invocationId: "11111111111111112222222222222222",
  timestamp: Date(-9223372036854),
  sequence: 7,
  event: {type: "spanClose", outcome: "unknown"}
}
function {
  spanContext: {traceId: "0000000000000000"},
  invocationId: "0000000000000000",
  timestamp: Date(0),
  sequence: 0,
  event: {type: "spanClose", outcome: "unknown"}
}
function common #9 {
  type: "outcome",
  outcome: "ok",
  cpuTime: 0,
  wallTime: 9223372036854
})VALUES"_kj,
      received);
}

KJ_TEST("an onset has optional fields that are present but empty") {
  TestFixture fixture(tailWorker());
  runBareOnsetSession(fixture, [](auto onset) {
    onset.setScriptName("");
    onset.initScriptVersion();
    onset.setDispatchNamespace("");
    onset.setScriptId("");
    onset.initScriptTags(0);
    onset.setEntryPoint("");
    onset.initPreview();
    onset.setDurableObjectId("");
    onset.initAttributes(0);
    // The info is left unset: a fetch with every field at its default.
  });
  runBareOnsetSession(fixture, [](auto onset) {
    // A version ID that is not all zeros, and a tag that is empty.
    onset.setExecutionModel(rpc::Trace::ExecutionModel::WORKFLOW);
    auto version = onset.initScriptVersion();
    version.getId().setLower(1);
    version.setTag("");
    onset.initScriptTags(1).set(0, "");
    onset.initInfo().initTrace().initTraces(0);
  });
  auto received = takeReceived(fixture);
  KJ_EXPECT(received ==
          R"VALUES(onset bare #0 {
  type: "onset",
  executionModel: "stateless",
  spanId: "0000000000000000",
  dispatchNamespace: "",
  entrypoint: "",
  durableObjectId: "",
  scriptName: "",
  scriptTags: [],
  scriptVersion: {},
  preview: {id: "", slug: "", name: ""},
  info: {type: "fetch", method: "GET", url: "", headers: []}
}
onset bare #0 {
  type: "onset",
  executionModel: "workflow",
  spanId: "0000000000000000",
  scriptTags: [""],
  scriptVersion: {id: "00000000-0000-0000-0000-000000000001", tag: ""},
  info: {type: "trace", traces: []}
})VALUES"_kj,
      received);
}

// Fills in the first of `events` as an onset with the entrypoint "function".
rpc::Trace::Onset::Builder initOnset(EventsBuilder events) {
  setCommon(events[0], 0);
  auto onset = events[0].getEvent().initOnset();
  onset.setEntryPoint("function");
  return onset;
}

// Starts a session with a first batch of `count` events, which `build` fills in, and checks that
// the session fails before tailStream() is called. The failure is logged as an error that
// contains `log`. `name` names the case in a failure.
void expectFirstBatchFails(TestFixture& fixture,
    kj::StringPtr name,
    kj::StringPtr log,
    uint count,
    kj::FunctionParam<void(EventsBuilder)> build) {
  KJ_CONTEXT(name);
  TailSession session(fixture);
  KJ_EXPECT_LOG(ERROR, log);
  expectSessionFails(session, session.report(count, build), count);
  auto received = takeReceived(fixture);
  KJ_EXPECT(received == "", received);
}

KJ_TEST("a first batch that isn't a single valid onset fails the session") {
  TestFixture fixture(tailWorker());
  constexpr auto UNREACHABLE = "Supposedly-unreachable branch executed"_kj;
  expectFirstBatchFails(
      fixture, "an onset with an unknown kind of info", UNREACHABLE, 1, [](EventsBuilder events) {
    auto info = initOnset(events).initInfo();
    info.initCustom();
    setDiscriminant<rpc::Trace::Onset::Info>(info, 99);
  });
  expectFirstBatchFails(fixture, "an onset with an unknown kind of hibernatable WebSocket event",
      UNREACHABLE, 1, [](EventsBuilder events) {
    auto webSocket = initOnset(events).initInfo().initHibernatableWebSocket();
    webSocket.getType().setMessage();
    setDiscriminant<rpc::Trace::HibernatableWebSocketEventInfo::Type>(webSocket, 99);
  });
  constexpr auto NOT_ONE_ONSET = "Expected only a single onset event"_kj;
  expectFirstBatchFails(fixture, "more than one event", NOT_ONE_ONSET, 2, [](EventsBuilder events) {
    initOnset(events).initInfo().initCustom();
    setCommon(events[1], 1);
    events[1].getEvent().initOutcome();
  });
  expectFirstBatchFails(
      fixture, "an event that isn't an onset", NOT_ONE_ONSET, 1, [](EventsBuilder events) {
    setCommon(events[0], 0);
    events[0].getEvent().initSpanUpdate().getInfo().setName("first");
  });
  expectFirstBatchFails(fixture, "no events", NOT_ONE_ONSET, 0, [](EventsBuilder) {});
}

// When a malformed event fails a session: when the batch that holds it is decoded, before any of
// the batch reaches the handler, or when the event is converted, after the earlier events of the
// batch have.
enum class FailsWhen { DECODED, CONVERTED };
constexpr auto DECODED = FailsWhen::DECODED;
constexpr auto CONVERTED = FailsWhen::CONVERTED;

// Sends a batch whose second event `setBad` makes invalid, and checks that the session fails when
// `when` says. If `log` is given, the failure is logged as an error that contains it. `name` names
// the case in a failure.
void expectBatchFails(TestFixture& fixture,
    kj::StringPtr name,
    FailsWhen when,
    kj::Maybe<kj::StringPtr> log,
    kj::FunctionParam<void(rpc::Trace::TailEvent::Builder)> setBad) {
  KJ_CONTEXT(name);
  auto session = startFullSession(fixture, "function");
  auto report = [&]() {
    bool stop = session->report(3, [&](EventsBuilder events) {
      for (auto i: kj::indices(events)) setCommon(events[i], i + 1);
      events[0].getEvent().initSpanUpdate().getInfo().setName("before");
      setBad(events[1]);
      events[2].getEvent().initSpanUpdate().getInfo().setName("after");
    });
    expectSessionFails(*session, stop, 4);
  };
  KJ_IF_SOME(substring, log) {
    KJ_EXPECT_LOG(ERROR, substring);
    report();
  } else {
    report();
  }
  auto received = takeReceivedAfterFullOnset(fixture);
  auto expected = when == DECODED
      ? ""_kj
      : "function common #1 {type: \"spanUpdate\", info: {type: \"name\", name: \"before\"}}"_kj;
  KJ_EXPECT(received == expected, received);
}

KJ_TEST("a malformed event fails the session when its batch is decoded or when it is converted") {
  TestFixture fixture(tailWorker());
  constexpr auto UNREACHABLE = "Supposedly-unreachable branch executed"_kj;
  expectBatchFails(fixture, "a log message that is not JSON", CONVERTED, kj::none,
      [](auto event) { event.getEvent().initLog().setMessage("{not json"); });
  expectBatchFails(fixture, "an unknown HTTP method", DECODED, "unknown method"_kj, [](auto event) {
    auto open = event.getEvent().initSpanOpen();
    open.getInfo().initFetch().setMethod(static_cast<capnp::HttpMethod>(99));
  });
  expectBatchFails(fixture, "an unknown event outcome", CONVERTED, UNREACHABLE, [](auto event) {
    event.getEvent().initSpanClose().setOutcome(static_cast<EventOutcome>(99));
  });
  expectBatchFails(fixture, "a stream diagnostics event of an unknown kind", DECODED,
      "received invalid diagnostics event"_kj, [](auto event) {
    auto diagnostics = event.getEvent().initStreamDiagnostics();
    diagnostics.getDiagnostic().initDroppedEvents().setCount(1);
    setDiscriminant<rpc::Trace::StreamDiagnosticsEvent::Diagnostic>(diagnostics, 99);
  });
  expectBatchFails(fixture, "a stream diagnostics event without a diagnostic", DECODED,
      "received invalid diagnostics event"_kj,
      [](auto event) { event.getEvent().initStreamDiagnostics(); });
  expectBatchFails(fixture, "text that is not NUL-terminated", DECODED,
      "Message contains text that is not NUL-terminated"_kj, [](auto event) {
    auto log = event.getEvent().initLog();
    log.setMessage("\"x\"");
    // A Data blob has no NUL terminator to read the text up to.
    capnp::AnyStruct::Builder(kj::mv(log)).getPointerSection()[0].setAs<capnp::Data>("\"x\""_kjb);
  });
  expectBatchFails(
      fixture, "a struct where text is expected", DECODED, "Schema mismatch"_kj, [](auto event) {
    auto log = event.getEvent().initLog();
    capnp::AnyStruct::Builder(kj::mv(log)).getPointerSection()[0].initAsAnyStruct(1, 0);
  });
  expectBatchFails(
      fixture, "diagnostics channel data without a header", CONVERTED, kj::none, [](auto event) {
    auto dce = event.getEvent().initDiagnosticChannelEvent();
    dce.setChannel("channel");
    dce.setMessage("\x22\x01\x61"_kjb);
  });
  expectBatchFails(fixture, "an event of an unknown kind", DECODED, UNREACHABLE, [](auto event) {
    event.getEvent().initLog();
    setDiscriminant<rpc::Trace::TailEvent::Event>(event, 99);
  });
  expectBatchFails(
      fixture, "an attribute value of an unknown type", DECODED, UNREACHABLE, [](auto event) {
    setAttribute(event.getEvent().initAttribute(1)[0], "k", [](auto v) {
      v[0].setBool(true);
      setDiscriminant<rpc::TagValue>(v[0], 99);
    }, 1);
  });
  expectBatchFails(fixture, "an attribute without a value list", DECODED, "reader.hasValue()"_kj,
      [](auto event) { event.getEvent().initAttribute(1)[0].setName("k"); });
  expectBatchFails(
      fixture, "a return with an unknown kind of info", DECODED, UNREACHABLE, [](auto event) {
    auto ret = event.getEvent().initReturn();
    ret.getInfo().initFetch();
    setDiscriminant<rpc::Trace::Return::Info>(ret, 99);
  });
  expectBatchFails(
      fixture, "a span opened with an unknown kind of info", DECODED, UNREACHABLE, [](auto event) {
    auto open = event.getEvent().initSpanOpen();
    open.getInfo().setEmpty();
    setDiscriminant<rpc::Trace::SpanOpen::Info>(open, 99);
  });
  expectBatchFails(
      fixture, "a span update of an unknown kind", DECODED, UNREACHABLE, [](auto event) {
    auto update = event.getEvent().initSpanUpdate();
    update.getInfo().setName("x");
    setDiscriminant<rpc::Trace::SpanUpdate::Info>(update, 99);
  });
  expectBatchFails(fixture, "an unknown log level", CONVERTED, UNREACHABLE, [](auto event) {
    auto log = event.getEvent().initLog();
    log.setLogLevel(static_cast<rpc::Trace::Log::Level>(99));
    log.setMessage("null");
  });
  // An empty message is not JSON. A log whose message is unset has an empty one too.
  expectBatchFails(fixture, "a log message that is empty", CONVERTED, kj::none,
      [](auto event) { event.getEvent().initLog().setMessage(""); });
  expectBatchFails(fixture, "a cf object that is not JSON", CONVERTED, kj::none, [](auto event) {
    event.getEvent().initSpanOpen().getInfo().initFetch().setCfJson("{not json");
  });
  expectBatchFails(fixture, "an HTTP method of kind other without a valid name", DECODED,
      "invalid HTTP method"_kj, [](auto event) {
    event.getEvent().initSpanOpen().getInfo().initFetch().setMethod(capnp::HttpMethod::OTHER);
  });
  expectBatchFails(fixture, "CONNECT named as an HTTP method of kind other", DECODED,
      "use connect() for CONNECT requests"_kj, [](auto event) {
    auto fetch = event.getEvent().initSpanOpen().getInfo().initFetch();
    fetch.setMethod(capnp::HttpMethod::OTHER);
    fetch.setMethodName("CONNECT");
  });
  expectBatchFails(fixture, "a diagnostics channel event without data", CONVERTED, kj::none,
      [](auto event) { event.getEvent().initDiagnosticChannelEvent().setChannel("channel"); });
}

KJ_TEST("a batch without a list of events fails the session") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  {
    KJ_EXPECT_LOG(ERROR, "Events are required.");
    expectSessionFails(*session, session->reportWithoutEvents(), 1);
  }
  auto received = takeReceivedAfterFullOnset(fixture);
  KJ_EXPECT(received == "", received);
}

KJ_TEST("an empty batch reaches no handler") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(0, [](EventsBuilder) {}));
  auto received = finishFullSession(fixture, *session, 1);
  KJ_EXPECT(received == "", received);
}

KJ_TEST("events after an outcome in the same batch are dropped") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(session->report(2, [](EventsBuilder events) {
    setCommon(events[0], 1);
    events[0].getEvent().initOutcome().setOutcome(EventOutcome::OK);
    setCommon(events[1], 2);
    events[1].getEvent().initSpanUpdate().getInfo().setName("dropped");
  }));
  KJ_EXPECT(session->finish() == EventOutcome::OK);
  auto received = takeReceivedAfterFullOnset(fixture);
  // The outcome is the one reportOutcome() would send.
  KJ_EXPECT(received == okOutcome(1), received);
}

KJ_TEST("a later onset is given to a function handler as any other event") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(1, [](EventsBuilder events) {
    setCommon(events[0], 1);
    events[0].getEvent().initOnset().initInfo().initCustom();
  }));
  auto received = finishFullSession(fixture, *session, 2);
  KJ_EXPECT(received == R"VALUES(function common #1 {
  type: "onset",
  executionModel: "stateless",
  spanId: "0000000000000000",
  info: {type: "custom"}
})VALUES"_kj,
      received);
}

KJ_TEST("a later onset fails the session of an object handler") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "object");
  {
    KJ_EXPECT_LOG(ERROR, "Onset event should only be provided to tailStream()");
    bool stop = session->report(1, [](EventsBuilder events) {
      setCommon(events[0], 1);
      events[0].getEvent().initOnset().initInfo().initCustom();
    });
    expectSessionFails(*session, stop, 2);
  }
  auto received = takeReceivedAfterOnset(fixture);
  KJ_EXPECT(received == R"VALUES(get then)VALUES"_kj, received);
}

KJ_TEST("a span context has a span ID or trace flags without the other") {
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(2, [](EventsBuilder events) {
    for (auto i: kj::indices(events)) {
      setCommon(events[i], i + 1);
      events[i].getEvent().initSpanUpdate().getInfo().setName("x");
    }
    events[0].getSpanContext().disownTraceFlags();
    events[1].getSpanContext().getInfo().setEmpty();
  }));
  auto received = finishFullSession(fixture, *session, 3);
  KJ_EXPECT(received == R"VALUES(function {
  spanContext: {traceId: "0123456789abcdeffedcba9876543210", spanId: "00000000000000ab"},
  invocationId: "11111111111111112222222222222222",
  timestamp: Date(1700000000123),
  sequence: 1,
  event: {type: "spanUpdate", info: {type: "name", name: "x"}}
}
function {
  spanContext: {traceId: "0123456789abcdeffedcba9876543210", traceFlags: 1},
  invocationId: "11111111111111112222222222222222",
  timestamp: Date(1700000000123),
  sequence: 2,
  event: {type: "spanUpdate", info: {type: "name", name: "x"}}
})VALUES"_kj,
      received);
}

KJ_TEST("the trace IDs of events drop a zero high half, but those of span links don't") {
  // Production consumers may depend on the difference, so it is pinned on purpose. The invocation
  // ID is written as the trace ID of an event is.
  TestFixture fixture(tailWorker());
  auto session = startFullSession(fixture, "function");
  KJ_EXPECT(!session->report(1, [](EventsBuilder events) {
    setCommon(events[0], 1);
    events[0].getSpanContext().initTraceId().setLow(1);
    events[0].initInvocationId().setLow(2);
    events[0].getEvent().initSpanLinks().initLinks(1)[0].initContext().initTraceId().setLow(1);
  }));
  auto received = finishFullSession(fixture, *session, 2);
  KJ_EXPECT(received == R"VALUES(function {
  spanContext: {traceId: "0000000000000001", spanId: "00000000000000ab", traceFlags: 1},
  invocationId: "0000000000000002",
  timestamp: Date(1700000000123),
  sequence: 1,
  event: {
    type: "spanLinks",
    links: [
      {
        context: {traceId: "00000000000000000000000000000001"},
        attributes: [],
        droppedAttributesCount: 0
      }
    ]
  }
})VALUES"_kj,
      received);
}

KJ_TEST("a streaming tail worker isn't given some fields of tail events") {
  // It isn't given the onset's script ID at all. The JS RPC method name isn't known when the onset
  // is sent, and arrives later as an attributes event named `jsrpc.method`. Logs, exceptions and
  // diagnostics channel events have the timestamp of the tail event that carries them, which its
  // own `timestamp` gives.
  TestFixture fixture(tailWorker());
  auto message = serialize(fixture, "1"_kj);
  TailSession session(fixture);
  KJ_EXPECT(!session.report(1, [](EventsBuilder events) {
    setCommon(events[0], 0);
    auto onset = events[0].getEvent().initOnset();
    onset.setEntryPoint("function");
    onset.setScriptId("hidden-script-id");
    onset.initInfo().initJsRpc().setMethodName("hiddenOnsetMethod");
  }));
  KJ_EXPECT(!session.report(4, [&](EventsBuilder events) {
    for (auto i: kj::indices(events)) setCommon(events[i], i + 1);
    events[0].getEvent().initSpanOpen().getInfo().initJsRpc().setMethodName("hiddenSpanMethod");
    {
      auto log = events[1].getEvent().initLog();
      log.setTimestampNs(111'000'000);
      log.setMessage("null");
    }
    {
      auto exception = events[2].getEvent().initException();
      exception.setTimestampNs(222'000'000);
      exception.setName("Error");
      exception.setMessage("m");
    }
    {
      auto channelEvent = events[3].getEvent().initDiagnosticChannelEvent();
      channelEvent.setTimestampNs(333'000'000);
      channelEvent.setChannel("c");
      channelEvent.setMessage(message);
    }
  }));
  reportOutcome(session, 5);
  KJ_EXPECT(session.finish() == EventOutcome::OK);
  auto received = takeReceived(fixture);
  KJ_EXPECT(received == R"VALUES(onset common #0 {
  type: "onset",
  executionModel: "stateless",
  spanId: "0000000000000000",
  entrypoint: "function",
  info: {type: "jsrpc"}
}
function common #1 {
  type: "spanOpen",
  name: "",
  spanId: "0000000000000000",
  info: {type: "jsrpc"}
}
function common #2 {type: "log", level: "debug", message: null}
function common #3 {type: "exception", name: "Error", message: "m"}
function common #4 {type: "diagnosticChannel", channel: "c", message: 1}
function common #5 {type: "outcome", outcome: "ok", cpuTime: 0, wallTime: 0})VALUES"_kj,
      received);
}

// Runs a session with a tail worker whose main module is `source` for each entrypoint in
// `entrypoints`. Each sends an onset with the entrypoint, a batch of two span updates, and an
// outcome, but each only while the tail worker hasn't stopped the session. Returns, for each
// session, which batch it was stopped after and its outcome, followed by what the tail worker
// received.
kj::String runSessions(kj::StringPtr source, std::initializer_list<kj::StringPtr> entrypoints) {
  TestFixture fixture({.mainModuleSource = source});
  kj::Vector<kj::String> lines;
  for (auto entrypoint: entrypoints) {
    TailSession session(fixture);
    auto stoppedAfter = [&]() -> kj::StringPtr {
      if (session.report(1, [&](EventsBuilder events) {
        setCommon(events[0], 0);
        auto onset = events[0].getEvent().initOnset();
        onset.setEntryPoint(entrypoint);
        onset.initInfo().initCustom();
      })) {
        return "the onset"_kj;
      }
      if (session.report(2, [](EventsBuilder events) {
        for (auto i: kj::indices(events)) {
          setCommon(events[i], i + 1);
          events[i].getEvent().initSpanUpdate().getInfo().setName("x");
        }
      })) {
        return "the span updates"_kj;
      }
      bool stop = session.report(1, [](EventsBuilder events) {
        setCommon(events[0], 3);
        events[0].getEvent().initOutcome().setOutcome(EventOutcome::OK);
      });
      return stop ? "the outcome"_kj : "nothing"_kj;
    }();
    auto outcome = session.finish();
    lines.add(kj::str(entrypoint, ": stopped after ", stoppedAfter, ", ", outcome));
    for (auto& line: takeReceivedLines(fixture)) lines.add(kj::mv(line));
  }
  return kj::strArray(lines, "\n");
}

KJ_TEST("tailStream() and its handlers are called on their objects with one event each") {
  auto received = runSessions(R"SCRIPT(
    globalThis.received = [];
    const record = (name, self, handler, args) => {
      const what = self === handler ? "its object" : typeof self;
      globalThis.received.push(`${name}: this is ${what}, ${args.length} arguments`);
    };
    const handlers = {
      tailStream(onset) {
        record("tailStream", this, handlers, arguments);
        if (onset.event.entrypoint === "function") {
          const fn = function() { record("function", this, fn, arguments); };
          return fn;
        }
        const object = {
          spanUpdate() { record("spanUpdate", this, object, arguments); },
          outcome() { record("outcome", this, object, arguments); },
        };
        return object;
      },
    };
    export default handlers;
  )SCRIPT"_kj,
      {"function"_kj, "object"_kj});
  KJ_EXPECT(received == R"VALUES(function: stopped after the outcome, ok
tailStream: this is its object, 3 arguments
function: this is its object, 1 arguments
function: this is its object, 1 arguments
function: this is its object, 1 arguments
object: stopped after the outcome, ok
tailStream: this is its object, 3 arguments
spanUpdate: this is its object, 1 arguments
spanUpdate: this is its object, 1 arguments
outcome: this is its object, 1 arguments)VALUES"_kj,
      received);
}

KJ_TEST("what tailStream() returns or throws decides whether the session goes on") {
  // A tailStream() that throws ends the session as if it had returned undefined, but one whose
  // promise rejects fails it.
  auto received = runSessions(R"SCRIPT(
    globalThis.received = [];
    const handler = (event) => globalThis.received.push(`handled ${event.event.type}`);
    export default {
      tailStream(onset) {
        switch (onset.event.entrypoint) {
          case "throws": throw new Error("thrown");
          case "rejects": return Promise.reject(new Error("rejected"));
          case "number": return 42;
          case "promise": return Promise.resolve(handler);
        }
      },
    };
  )SCRIPT"_kj,
      {"throws"_kj, "rejects"_kj, "number"_kj, "promise"_kj});
  KJ_EXPECT(received == R"VALUES(throws: stopped after the onset, ok
rejects: stopped after the onset, exception
number: stopped after the onset, ok
promise: stopped after the outcome, ok
handled spanUpdate
handled spanUpdate
handled outcome)VALUES"_kj,
      received);
}

KJ_TEST("a tail worker without a tailStream() function stops the session") {
  for (auto source: {"globalThis.received = []; export default {};"_kj,
         "globalThis.received = []; export default { tailStream: 42 };"_kj}) {
    auto received = runSessions(source, {"function"_kj});
    KJ_EXPECT(received == "function: stopped after the onset, ok", received, source);
  }
}

KJ_TEST("a handler that throws or rejects fails the session, and one that is missing is skipped") {
  // A handler that throws stops the batch at its event. One whose promise rejects is given the
  // rest of the batch first. An object handler's properties that aren't functions are skipped,
  // as is an event without a handler, even the outcome.
  auto received = runSessions(R"SCRIPT(
    globalThis.received = [];
    const record = (name, event) =>
        globalThis.received.push(`${name} ${event.event.type} ${event.sequence}`);
    export default {
      tailStream(onset) {
        switch (onset.event.entrypoint) {
          case "throws":
            return (event) => { record("throws", event); throw new Error("thrown"); };
          case "rejects":
            return async (event) => { record("rejects", event); throw new Error("rejected"); };
          case "skips":
            return { spanUpdate: 42 };
        }
      },
    };
  )SCRIPT"_kj,
      {"throws"_kj, "rejects"_kj, "skips"_kj});
  KJ_EXPECT(received == R"VALUES(throws: stopped after the span updates, exception
throws spanUpdate 1
rejects: stopped after the span updates, exception
rejects spanUpdate 1
rejects spanUpdate 2
skips: stopped after the outcome, ok)VALUES"_kj,
      received);
}

}  // namespace
}  // namespace workerd::tracing
