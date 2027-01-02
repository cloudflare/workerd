// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/tracing.h>
#include <workerd/io/otlp-span-submitter.h>
#include <workerd/io/timer-test-fixture.h>
#include <workerd/io/trace-stream.h>
#include <workerd/io/tracer.h>
#include <workerd/tests/test-fixture.h>

#include <opentelemetry/proto/collector/logs/v1/logs_service.pb.h>
#include <opentelemetry/proto/collector/trace/v1/trace_service.pb.h>

#include <kj/test.h>

namespace workerd {
namespace {

class RecordingSpanSubmitter final: public SpanSubmitter {
 public:
  kj::Vector<kj::Date> starts;
  kj::Vector<tracing::SpanId> spanIds;
  kj::Vector<tracing::SpanId> parentSpanIds;
  kj::Vector<kj::Date> exceptions;

  bool submitSpanOpen(tracing::SpanId spanId,
      tracing::SpanId parentSpanId,
      kj::ConstString operationName,
      kj::Date startTime) override {
    starts.add(startTime);
    spanIds.add(spanId);
    parentSpanIds.add(parentSpanId);
    return true;
  }

  void submitSpanClose(
      tracing::SpanId spanId, kj::Date startTime, kj::Date endTime, Span::TagMap&& tags) override {}
  void submitSpanUpdate(tracing::SpanId spanId, tracing::SpanUpdate&& update) override {}
  void submitSpanException(tracing::SpanId spanId,
      kj::Date timestamp,
      kj::Maybe<tracing::Exception::Code> code,
      kj::String name,
      kj::String message,
      kj::Maybe<kj::String> stack) override {
    exceptions.add(timestamp);
  }
  tracing::SpanId makeSpanId() override {
    return tracing::SpanId(nextId++);
  }

 private:
  uint64_t nextId = 1;
};

class TestEntropySource final: public kj::EntropySource {
 public:
  void generate(kj::ArrayPtr<kj::byte> buffer) override {
    for (auto& byte: buffer) byte = next++;
  }

 private:
  kj::byte next = 1;
};

namespace otlp = ::opentelemetry::proto;

class RecordingExporter final: public OtlpSpanExporter {
 public:
  uint spanCount = 0;
  uint logCount = 0;
  kj::Vector<otlp::collector::logs::v1::ExportLogsServiceRequest> logRequests;
  kj::Vector<otlp::collector::trace::v1::ExportTraceServiceRequest> spanRequests;

  void exportSpans(kj::Array<const kj::byte> request, uint count) override {
    spanCount += count;
    KJ_ASSERT(spanRequests.add().ParseFromArray(request.begin(), request.size()));
  }
  void exportLogs(kj::Array<const kj::byte> request, uint count) override {
    logCount += count;
    KJ_ASSERT(logRequests.add().ParseFromArray(request.begin(), request.size()));
  }
};

// The records of a request that holds one resource's logs.
const google::protobuf::RepeatedPtrField<otlp::logs::v1::LogRecord>& records(
    const otlp::collector::logs::v1::ExportLogsServiceRequest& request) {
  KJ_ASSERT(request.resource_logs_size() == 1);
  KJ_ASSERT(request.resource_logs(0).scope_logs_size() == 1);
  return request.resource_logs(0).scope_logs(0).log_records();
}

const otlp::common::v1::AnyValue& attribute(
    const google::protobuf::RepeatedPtrField<otlp::common::v1::KeyValue>& attributes,
    kj::StringPtr key) {
  for (auto& kv: attributes) {
    if (kv.key() == key.cStr()) return kv.value();
  }
  KJ_FAIL_ASSERT("missing attribute", key);
}

const otlp::common::v1::AnyValue& attribute(
    const otlp::logs::v1::LogRecord& record, kj::StringPtr key) {
  return attribute(record.attributes(), key);
}

struct TaskErrors final: public kj::TaskSet::ErrorHandler {
  void taskFailed(kj::Exception&& exception) override {
    KJ_FAIL_ASSERT(exception);
  }
};

void expectPreciseTime(SpanObserver& observer) {
  auto before = kj::systemPreciseCalendarClock().now();
  auto time = observer.getTime();
  auto after = kj::systemPreciseCalendarClock().now();
  KJ_EXPECT(time >= before && time <= after);
}

void expectNativeClocks() {
  TestEntropySource entropy;
  auto exporter = kj::rc<RecordingExporter>();
  {
    auto root = startExportedUserSpan(entropy, exporter.addRef(),
        tracing::SpanContext(tracing::TraceId(1, 2), tracing::SpanId(3)),
        {.serviceName = "clock-test"}, "root"_kjc);
    expectPreciseTime(KJ_ASSERT_NONNULL(root.getObserver()));
    auto child = root.newChild("runtime"_kjc);
    expectPreciseTime(KJ_ASSERT_NONNULL(child.getObserver()));
    auto user =
        SpanBuilder(KJ_ASSERT_NONNULL(child.getObserver()).newChildFromUserCode(), "user"_kjc);
    expectPreciseTime(KJ_ASSERT_NONNULL(user.getObserver()));
    auto nested = user.newChild("nested"_kjc);
    expectPreciseTime(KJ_ASSERT_NONNULL(nested.getObserver()));
    user.recordException(kj::none, kj::str("Error"), kj::str("test"), kj::none);
  }
  KJ_EXPECT(exporter->spanCount == 4);
}

KJ_TEST("streaming spans use I/O time while native spans use precise time") {
  test::TestTimerChannel timer(test::TimerClock::CLAMPED);
  timer.advanceTo(123);
  TestFixture fixture({.ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
                           [&](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  })});
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    KJ_ASSERT(!env.features.getPreciseTimers());
    auto time = kj::UNIX_EPOCH + 123 * kj::MILLISECONDS;
    KJ_ASSERT(env.context.now() == time);
    auto submitter = kj::refcounted<RecordingSpanSubmitter>();
    auto observer = kj::rc<UserSpanObserver>(
        kj::addRef(*submitter), tracing::TraceId(nullptr), tracing::SpanId(1));
    KJ_EXPECT(observer->getTime() == time);
    auto runtime = SpanBuilder(observer->newChild(), "runtime"_kjc);
    auto user =
        SpanBuilder(KJ_ASSERT_NONNULL(runtime.getObserver()).newChildFromUserCode(), "user"_kjc);
    auto nested = user.newChild("nested"_kjc);
    user.recordException(kj::none, kj::str("Error"), kj::str("test"), kj::none);
    KJ_ASSERT(submitter->starts.size() == 3);
    for (auto start: submitter->starts) KJ_EXPECT(start == time);
    KJ_ASSERT(submitter->exceptions.size() == 1);
    KJ_EXPECT(submitter->exceptions[0] == time);

    expectNativeClocks();
  });
}

KJ_TEST("native span clocks work without an IoContext") {
  expectNativeClocks();
}

KJ_TEST("native invocation exceptions reach streaming tails with I/O timestamps") {
  test::TestTimerChannel timer(test::TimerClock::CLAMPED);
  timer.advanceTo(123);
  TestFixture fixture({.ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
                           [&](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  })});
  TestFixture tail({
    .waitScope = fixture.getWaitScope(),
    .mainModuleSource = R"JS(
      const timestamps = [];
      export default {
        tailStream() {
          return event => {
            if (event.event.type === 'exception') timestamps.push(event.timestamp.getTime());
          };
        },
        fetch() { return Response.json(timestamps); }
      };
    )JS"_kj,
  });
  TaskErrors errors;
  kj::TaskSet tasks(errors);
  TestEntropySource entropy;
  auto exporter = kj::rc<RecordingExporter>();
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
  auto tracer = kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none,
      kj::heap<tracing::TailStreamWriter>(kj::arr(tail.makeWorkerEntrypoint()), tasks));
  tracer->setStartInvocationSpanFunc(
      [&](tracing::InvocationSpanContext& context, const tracing::EventInfo&) {
    auto root = startExportedUserSpan(entropy, exporter.addRef(),
        tracing::SpanContext(context.getTraceId(), context.getSpanId(), context.getTraceFlags()),
        {.serviceName = "clock-test"}, "root"_kjc);
    expectPreciseTime(KJ_ASSERT_NONNULL(root.getObserver()));
    return root;
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newUndeliveredIncomingRequest(*context, tracer.addRef());
  tracer->setEventInfo(*request, tracing::CustomEventInfo());
  request->delivered();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    KJ_ASSERT(env.context.now() == kj::UNIX_EPOCH + 123 * kj::MILLISECONDS);
    auto scope = env.context.makeRequestTraceScope(env.lock);
    auto tracing = env.js.alloc<api::Tracing>();
    auto& handler =
        KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<api::user_tracing::Span>>());
    auto span = KJ_ASSERT_NONNULL(tracing->getActiveSpan(env.js, handler));
    KJ_ASSERT(span->getIsTraced());
    auto object = jsg::JsObject(handler.wrap(env.js, kj::mv(span)).As<v8::Object>());
    auto record =
        KJ_ASSERT_NONNULL(object.get(env.js, "recordException"_kj).tryCast<jsg::JsFunction>());
    record.call(env.js, object, env.js.str("test exception"_kj));
  });
  tracer->setOutcome(EventOutcome::OK, 0 * kj::MILLISECONDS, 0 * kj::MILLISECONDS);
  tracer->recordTimestamp(kj::UNIX_EPOCH + 123 * kj::MILLISECONDS);
  fixture.drainAndDestroy(kj::mv(request));
  tracer = nullptr;
  tasks.onEmpty().wait(fixture.getWaitScope());
  auto response = tail.runRequest(kj::HttpMethod::GET, "https://tail/", "");
  KJ_EXPECT(response.statusCode == 200);
  KJ_EXPECT(response.body == "[123]");
  KJ_EXPECT(exporter->spanCount == 1);
}

// Runs an invocation that logs and throws while its span is open, and logs again after it closed.
kj::Rc<RecordingExporter> exportInvocation(ExportLogs exportLogs,
    ExportSpans exportSpans = ExportSpans::YES,
    ExportInvocationLog exportInvocationLog = ExportInvocationLog::NO) {
  TestFixture fixture;
  TestEntropySource entropy;
  auto exporter = kj::rc<RecordingExporter>();
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
  auto tracer =
      kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none, kj::none);
  tracer->setStartInvocationSpanFunc(
      [&](tracing::InvocationSpanContext& context, const tracing::EventInfo&) {
    return startExportedInvocationSpan(entropy, exporter.addRef(),
        tracing::SpanContext(context.getTraceId(), kj::none, context.getTraceFlags()),
        {
          .serviceName = "log-test",
          .exportLogs = exportLogs,
          .exportSpans = exportSpans,
          .exportInvocationLog = exportInvocationLog,
        },
        context.getSpanId());
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newUndeliveredIncomingRequest(*context, tracer.addRef());
  tracer->setEventInfo(*request, tracing::CustomEventInfo());
  request->delivered();
  // Other spans go under the invocation's only when its spans are exported.
  KJ_EXPECT(tracer->recordsUserSpans() == bool(exportSpans));
  KJ_EXPECT(tracer->makeUserRequestSpan(request->getInvocationSpanContext()).isObserved() ==
      bool(exportSpans));
  kj::Maybe<tracing::InvocationSpanContext> spanContext;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& c = spanContext.emplace(env.context.getInvocationSpanContext());
    // The second argument was an Error, which the JSON message does not describe.
    auto errorInfo = kj::heapArrayBuilder<kj::Maybe<tracing::ErrorInfo>>(2);
    errorInfo.add(kj::none);
    errorInfo.add(tracing::ErrorInfo(kj::str("TypeError"), kj::str("bad"), kj::str("at f")));
    tracer->addLog(
        c, env.context.now(), LogLevel::LOG, kj::str("[\"in-invocation\",{}]"), errorInfo.finish());
    tracer->addException(c, env.context.now(), kj::str("Error"), kj::str("boom"), kj::none);
  });
  // The invocation's logs wait for its span.
  KJ_EXPECT(exporter->logCount == 0);
  tracer->setOutcome(EventOutcome::OK, 0 * kj::MILLISECONDS, 0 * kj::MILLISECONDS);
  // Like the streaming tail, the export takes logs until the tracer goes away.
  tracer->addLog(KJ_ASSERT_NONNULL(spanContext), kj::UNIX_EPOCH, LogLevel::WARN,
      kj::str("[\"after-outcome\"]"));
  fixture.drainAndDestroy(kj::mv(request));
  tracer = nullptr;
  KJ_EXPECT(exporter->spanCount == (exportSpans ? 1 : 0));
  return exporter;
}

KJ_TEST("an exported invocation exports its logs and exceptions") {
  auto exporter = exportInvocation(ExportLogs::YES);
  KJ_ASSERT(exporter->logRequests.size() == 2);
  KJ_EXPECT(exporter->logCount == 3);
  auto& resource = exporter->logRequests[0].resource_logs(0).resource();
  KJ_EXPECT(resource.attributes(0).key() == "service.name");
  KJ_EXPECT(resource.attributes(0).value().string_value() == "log-test");

  auto& first = records(exporter->logRequests[0]);
  KJ_ASSERT(first.size() == 2);
  auto& log = first[0];
  KJ_EXPECT(log.severity_text() == "log");
  KJ_EXPECT(log.body().array_value().values(0).string_value() == "in-invocation");
  auto& arguments = attribute(log, "cloudflare.log.error_info").array_value();
  KJ_ASSERT(arguments.values_size() == 2);
  KJ_EXPECT(arguments.values(0).value_case() == otlp::common::v1::AnyValue::VALUE_NOT_SET);
  auto& error = arguments.values(1).kvlist_value();
  KJ_ASSERT(error.values_size() == 3);
  KJ_EXPECT(error.values(0).key() == "name");
  KJ_EXPECT(error.values(0).value().string_value() == "TypeError");
  KJ_EXPECT(error.values(1).key() == "message");
  KJ_EXPECT(error.values(1).value().string_value() == "bad");
  KJ_EXPECT(error.values(2).key() == "stack");
  KJ_EXPECT(error.values(2).value().string_value() == "at f");

  auto& exception = first[1];
  KJ_EXPECT(exception.event_name() == "exception");
  KJ_EXPECT(exception.body().string_value() == "boom");
  KJ_EXPECT(attribute(exception, "exception.type").string_value() == "Error");

  auto& late = records(exporter->logRequests[1]);
  KJ_ASSERT(late.size() == 1);
  KJ_EXPECT(late[0].severity_text() == "warn");
  KJ_EXPECT(late[0].body().array_value().values(0).string_value() == "after-outcome");
  // Every record says what triggered the invocation, the late one included.
  for (auto record: {&log, &exception, &late[0]}) {
    KJ_EXPECT(attribute(*record, "cloudflare.handler_type").string_value() == "custom");
  }
  // Without Error arguments a record has no error info.
  for (auto& kv: late[0].attributes()) KJ_EXPECT(kv.key() != "cloudflare.log.error_info");
}

KJ_TEST("an invocation whose spans are not exported still exports its logs and its record") {
  auto exporter = exportInvocation(ExportLogs::YES, ExportSpans::NO, ExportInvocationLog::YES);
  KJ_ASSERT(exporter->logRequests.size() == 2);
  KJ_EXPECT(exporter->logCount == 4);
  auto& first = records(exporter->logRequests[0]);
  KJ_ASSERT(first.size() == 3);
  KJ_EXPECT(first[0].body().array_value().values(0).string_value() == "in-invocation");
  KJ_EXPECT(first[1].event_name() == "exception");
  // The invocation's record comes when its span closes, made from the span.
  auto& invocation = first[2];
  KJ_EXPECT(invocation.event_name() == "cloudflare.invocation");
  KJ_EXPECT(invocation.severity_number() == otlp::logs::v1::SEVERITY_NUMBER_UNSPECIFIED);
  KJ_EXPECT(invocation.span_id() == first[0].span_id());
  KJ_EXPECT(invocation.body().string_value() == "custom");
  KJ_EXPECT(attribute(invocation, "cloudflare.outcome").string_value() == "ok");
  KJ_EXPECT(attribute(invocation, "faas.trigger").string_value() == "other");
  KJ_EXPECT(attribute(invocation, "cpu_time_ms").int_value() == 0);
  // The root span's attributes, the ones it gets at close included.
  KJ_EXPECT(attribute(invocation, "cloudflare.invocation.sequence.number").int_value() == 1);
  KJ_EXPECT(records(exporter->logRequests[1])[0].body().array_value().values(0).string_value() ==
      "after-outcome");
}

KJ_TEST("an invocation that exports neither spans nor logs does not take its other spans") {
  // exportInvocation() checks that the invocation's other spans don't go under its span, and
  // that nothing is exported.
  auto exporter = exportInvocation(ExportLogs::NO, ExportSpans::NO);
  KJ_EXPECT(exporter->logRequests.size() == 0);
}

KJ_TEST("an exported invocation has no record of its own unless asked to") {
  auto exporter = exportInvocation(ExportLogs::YES);
  for (auto& request: exporter->logRequests) {
    for (auto& record: records(request)) KJ_EXPECT(record.event_name() != "cloudflare.invocation");
  }
}

KJ_TEST("an exported invocation exports no logs unless asked to") {
  auto exporter = exportInvocation(ExportLogs::NO);
  KJ_EXPECT(exporter->logCount == 0);
}

KJ_TEST("a JS RPC invocation's logs carry its method once it is known") {
  TestFixture fixture;
  TestEntropySource entropy;
  auto exporter = kj::rc<RecordingExporter>();
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
  auto tracer =
      kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none, kj::none);
  tracer->setStartInvocationSpanFunc(
      [&](tracing::InvocationSpanContext& context, const tracing::EventInfo&) {
    return startExportedInvocationSpan(entropy, exporter.addRef(),
        tracing::SpanContext(context.getTraceId(), kj::none, context.getTraceFlags()),
        {.serviceName = "rpc-test", .exportLogs = ExportLogs::YES}, context.getSpanId());
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newUndeliveredIncomingRequest(*context, tracer.addRef());
  tracer->setEventInfo(*request, tracing::JsRpcEventInfo(kj::str("placeholder")));
  request->delivered();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto c = env.context.getInvocationSpanContext();
    tracer->addLog(c, env.context.now(), LogLevel::LOG, kj::str("[\"constructor\"]"));
    tracer->setJsRpcInfo(c, env.context.now(), "myMethod"_kjc);
    tracer->addLog(c, env.context.now(), LogLevel::LOG, kj::str("[\"method\"]"));
  });
  tracer->setOutcome(EventOutcome::OK, 0 * kj::MILLISECONDS, 0 * kj::MILLISECONDS);
  fixture.drainAndDestroy(kj::mv(request));
  tracer = nullptr;
  KJ_ASSERT(exporter->logRequests.size() == 1);
  auto& out = records(exporter->logRequests[0]);
  KJ_ASSERT(out.size() == 2);
  for (auto& record: out) {
    KJ_EXPECT(attribute(record, "cloudflare.handler_type").string_value() == "jsrpc");
  }
  for (auto& kv: out[0].attributes()) KJ_EXPECT(kv.key() != "jsrpc.method");
  KJ_EXPECT(attribute(out[1], "jsrpc.method").string_value() == "myMethod");
}

KJ_TEST("links the worker reports for the invocation's span reach its exported span") {
  TestFixture fixture;
  TestEntropySource entropy;
  auto exporter = kj::rc<RecordingExporter>();
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
  auto tracer =
      kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none, kj::none);
  tracer->setStartInvocationSpanFunc(
      [&](tracing::InvocationSpanContext& context, const tracing::EventInfo&) {
    return startExportedInvocationSpan(entropy, exporter.addRef(),
        tracing::SpanContext(context.getTraceId(), kj::none, context.getTraceFlags()),
        {.serviceName = "link-test"}, context.getSpanId());
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newUndeliveredIncomingRequest(*context, tracer.addRef());
  tracer->setEventInfo(*request, tracing::CustomEventInfo());
  request->delivered();
  auto invocationSpanId = request->getInvocationSpanContext().getSpanId();
  auto link = [](uint64_t spanId) {
    return tracing::SpanLinks(kj::arr(tracing::SpanLink(
        tracing::SpanContext(tracing::TraceId(1, 2), tracing::SpanId(spanId)), nullptr)));
  };
  tracer->addSpanLinks(invocationSpanId, link(7));
  // Another span's links are the streaming tail's alone.
  tracer->addSpanLinks(tracing::SpanId(invocationSpanId.getId() + 1), link(8));
  tracer->setOutcome(EventOutcome::OK, 0 * kj::MILLISECONDS, 0 * kj::MILLISECONDS);
  fixture.drainAndDestroy(kj::mv(request));
  tracer = nullptr;
  KJ_ASSERT(exporter->spanRequests.size() == 1);
  auto& spans = exporter->spanRequests[0].resource_spans(0).scope_spans(0).spans();
  KJ_ASSERT(spans.size() == 1);
  KJ_ASSERT(spans[0].links_size() == 1);
  KJ_EXPECT(spans[0].links(0).span_id() == std::string("\0\0\0\0\0\0\0\x07", 8));
}

KJ_TEST("delivered() gives the root user span the invocation's span context") {
  TestFixture fixture;
  auto submitter = kj::refcounted<RecordingSpanSubmitter>();
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
  auto tracer =
      kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none, kj::none);
  KJ_EXPECT(!tracer->recordsUserSpans());
  tracer->setUserSpanSubmitter(kj::addRef(*submitter));
  KJ_EXPECT(tracer->recordsUserSpans());

  auto context = fixture.newIoContext();
  auto request = fixture.newUndeliveredIncomingRequest(*context, tracer.addRef());
  request->getInvocationSpanContext().setDefaultTraceFlags(tracing::TraceFlags(0x01));
  request->delivered();

  auto& invocation = request->getInvocationSpanContext();
  auto root = request->getRootUserTraceSpan();
  auto rootContext = KJ_ASSERT_NONNULL(root.toSpanContext());
  KJ_EXPECT(rootContext.getTraceId() == invocation.getTraceId());
  KJ_EXPECT(KJ_ASSERT_NONNULL(rootContext.getSpanId()) == invocation.getSpanId());
  KJ_EXPECT(KJ_ASSERT_NONNULL(rootContext.getTraceFlags()) == tracing::TraceFlags(0x01));

  fixture.enterContext(*request, [&](const TestFixture::Environment&) {
    auto child = root.newChild("child"_kjc);
    auto grandchild = child.newChild("grandchild"_kjc);
  });
  KJ_ASSERT(submitter->parentSpanIds.size() == 2);
  KJ_EXPECT(submitter->parentSpanIds[0] == invocation.getSpanId());
  KJ_EXPECT(submitter->parentSpanIds[1] == submitter->spanIds[0]);

  // Without a span ID on the invocation context, user tracing is left off for that root.
  {
    KJ_EXPECT_LOG(ERROR, "makeUserRequestSpan called without a span id");
    auto withoutSpanId = tracer->makeUserRequestSpan(tracing::InvocationSpanContext(
        tracing::TraceId(1, 2), tracing::TraceId::nullId, tracing::SpanId::nullId, kj::none));
    KJ_EXPECT(!withoutSpanId.isObserved());
  }

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("what the worker reports for another span stays off the invocation's exported span") {
  TestFixture fixture;
  // Collects the span that each update, attribute and exception was reported for.
  TestFixture tail({
    .waitScope = fixture.getWaitScope(),
    .mainModuleSource = R"JS(
      const reports = [];
      export default {
        tailStream() {
          return ({ spanContext: { spanId }, event }) => {
            if (event.type === 'spanUpdate') {
              reports.push([spanId, event.info.name ?? event.info.status.code]);
            } else if (event.type === 'attributes') {
              reports.push([spanId, event.info[0].value]);
            } else if (event.type === 'exception') {
              reports.push([spanId, event.message]);
            }
          };
        },
        fetch() { return Response.json(reports); }
      };
    )JS"_kj,
  });
  TaskErrors errors;
  kj::TaskSet tasks(errors);
  TestEntropySource entropy;
  auto exporter = kj::rc<RecordingExporter>();
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
  auto tracer = kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none,
      kj::heap<tracing::TailStreamWriter>(kj::arr(tail.makeWorkerEntrypoint()), tasks));
  tracer->setStartInvocationSpanFunc(
      [&](tracing::InvocationSpanContext& context, const tracing::EventInfo&) {
    return startExportedInvocationSpan(entropy, exporter.addRef(),
        tracing::SpanContext(context.getTraceId(), kj::none, context.getTraceFlags()),
        {.serviceName = "span-test"}, context.getSpanId());
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newUndeliveredIncomingRequest(*context, tracer.addRef());
  tracer->setEventInfo(*request, tracing::CustomEventInfo());
  request->delivered();
  auto& invocation = request->getInvocationSpanContext();
  auto invocationSpanId = invocation.getSpanId();
  auto child = tracing::InvocationSpanContext(invocation.getTraceId(), invocation.getInvocationId(),
      tracing::SpanId(invocationSpanId.getId() + 1), invocation.getTraceFlags());
  auto childSpanId = child.getSpanId();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto now = env.context.now();
    tracer->addSpanUpdate(invocationSpanId, tracing::SpanUpdate(kj::ConstString("renamed"_kjc)));
    tracer->addSpanAttribute(invocation, "owner"_kjc, kj::ConstString("invocation"_kjc));
    tracer->addSpanException(
        invocationSpanId, now, kj::none, kj::str("Error"), kj::str("invocation threw"), kj::none);
    // A failure the worker caught in another span, reported after the invocation's own so that
    // any of it that reached the invocation's span would replace what that span has.
    tracer->addSpanUpdate(childSpanId, tracing::SpanUpdate(kj::ConstString("child-renamed"_kjc)));
    tracer->addSpanUpdate(childSpanId,
        tracing::SpanUpdate(
            tracing::SpanStatus(tracing::SpanStatusCode::ERROR, kj::ConstString("caught"_kjc))));
    tracer->addSpanAttribute(child, "owner"_kjc, kj::ConstString("child"_kjc));
    tracer->addSpanException(
        childSpanId, now, kj::none, kj::str("Error"), kj::str("child threw"), kj::none);
  });
  tracer->setOutcome(EventOutcome::OK, 0 * kj::MILLISECONDS, 0 * kj::MILLISECONDS);
  tracer->recordTimestamp(kj::UNIX_EPOCH);
  fixture.drainAndDestroy(kj::mv(request));
  tracer = nullptr;
  tasks.onEmpty().wait(fixture.getWaitScope());

  // The streaming tail gets each report under the span it was made for.
  auto response = tail.runRequest(kj::HttpMethod::GET, "https://tail/", "");
  KJ_EXPECT(response.statusCode == 200);
  auto invocationHex = invocationSpanId.toGoString();
  auto childHex = childSpanId.toGoString();
  KJ_EXPECT(response.body ==
          kj::str("[[\"", invocationHex, "\",\"renamed\"],[\"", invocationHex,
              "\",\"invocation\"],[\"", invocationHex, "\",\"invocation threw\"],[\"", childHex,
              "\",\"child-renamed\"],[\"", childHex, "\",\"error\"],[\"", childHex,
              "\",\"child\"],[\"", childHex, "\",\"child threw\"]]"),
      response.body);

  // The invocation's span has only what was reported for it, and the caught failure did not make
  // it an error.
  KJ_ASSERT(exporter->spanRequests.size() == 1);
  auto& spans = exporter->spanRequests[0].resource_spans(0).scope_spans(0).spans();
  KJ_ASSERT(spans.size() == 1);
  KJ_EXPECT(spans[0].name() == "renamed");
  KJ_EXPECT(spans[0].status().code() == otlp::trace::v1::Status::STATUS_CODE_UNSET);
  KJ_EXPECT(attribute(spans[0].attributes(), "owner").string_value() == "invocation");
  KJ_ASSERT(spans[0].events_size() == 1);
  KJ_EXPECT(attribute(spans[0].events(0).attributes(), "exception.message").string_value() ==
      "invocation threw");
}

}  // namespace
}  // namespace workerd
