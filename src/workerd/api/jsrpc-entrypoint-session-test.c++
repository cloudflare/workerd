// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests of what a JS RPC session keeps across its top-level calls (EntrypointRpcSession): which
// request's tracer its calls report to, and how it applies a wrapper module.

#include "worker-rpc.h"

#include <workerd/io/tracer.h>
#include <workerd/jsg/modules-new.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

struct StartedSession {
  rpc::JsRpcTarget::Client cap;
  kj::Promise<WorkerInterface::CustomEvent::Result> session;
};

StartedSession startSession(
    WorkerInterface& entrypoint, kj::Maybe<kj::String> wrapperModule = kj::none) {
  auto event = kj::refcounted<JsRpcSessionCustomEvent>(
      JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE, kj::mv(wrapperModule));
  auto session = entrypoint.customEvent(kj::addRef(*event)).eagerlyEvaluate(nullptr);
  return {event->getCap(), kj::mv(session)};
}

void call(rpc::JsRpcTarget::Client& cap, kj::StringPtr name, kj::WaitScope& waitScope) {
  auto request = cap.callRequest();
  request.setMethodName(name);
  request.send().wait(waitScope);
}

kj::String getJsEvents(TestFixture& fixture) {
  kj::String events;
  fixture.enterWorkerLock([&](Worker::Lock& lock) {
    jsg::Lock& js = lock;
    js.withinHandleScope([&]() {
      v8::Context::Scope contextScope(lock.getContext());
      events = js.global().get(js, "events"_kj).toString(js);
    });
  });
  return events;
}

// Records, in order, the onset, jsRpc info and Return events reported to it. A jsRpc info event
// for another invocation than the one whose onset it saw is marked "(foreign)".
class RecordingTracer final: public BaseTracer {
 public:
  kj::String events;

  void setEventInfo(IoContext::IncomingRequest& request, tracing::EventInfo&&) override {
    invocationId = request.getInvocationSpanContext().getInvocationId();
    events = kj::str(events, "onset;");
  }
  void setJsRpcInfo(const tracing::InvocationSpanContext& context,
      kj::Date,
      const kj::ConstString& methodName) override {
    auto foreign = invocationId != context.getInvocationId() ? "(foreign)"_kj : ""_kj;
    events = kj::str(events, "jsRpc:", methodName, foreign, ";");
  }
  void setReturn(kj::Maybe<kj::Date>, kj::Maybe<tracing::FetchResponseInfo>) override {
    events = kj::str(events, "return;");
  }

  void addLog(const tracing::InvocationSpanContext&,
      kj::Date,
      LogLevel,
      kj::String,
      tracing::LogErrorInfo) override {}
  void addSpanOpen(tracing::SpanId, tracing::SpanId, kj::ConstString, kj::Date) override {}
  void addSpanClose(tracing::SpanEndData&&, kj::Maybe<kj::Date>) override {}
  void addSpanUpdate(tracing::SpanId, tracing::SpanUpdate&&) override {}
  void addSpanAttribute(
      const tracing::InvocationSpanContext&, kj::ConstString, tracing::Attribute::Value) override {}
  void addException(const tracing::InvocationSpanContext&,
      kj::Date,
      kj::String,
      kj::String,
      kj::Maybe<kj::String>) override {}
  void addSpanException(tracing::SpanId,
      kj::Date,
      kj::Maybe<tracing::Exception::Code>,
      kj::String,
      kj::String,
      kj::Maybe<kj::String>) override {}
  void addDiagnosticChannelEvent(
      const tracing::InvocationSpanContext&, kj::Date, kj::String, kj::Array<kj::byte>) override {}
  void setOutcome(EventOutcome, kj::Duration, kj::Duration) override {}
  void recordTimestamp(kj::Date) override {}
  void markUnused() override {}

 private:
  tracing::TraceId invocationId = tracing::TraceId::nullId;
};

KJ_TEST("a JS RPC session reports its calls to its own request's tracer") {
  TestFixture fixture({
    .mainModuleSource = R"JS(
      import { DurableObject } from "cloudflare:workers";
      export default class extends DurableObject {
        first() {}
        second() {}
        other() {}
      }
    )JS"_kj,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-session-tracer-test")),
    .actorClassName = "default"_kj,
  });
  auto& ws = fixture.getWaitScope();

  auto tracerA = kj::rc<RecordingTracer>();
  auto entrypointA = fixture.makeWorkerEntrypoint(kj::Rc<BaseTracer>(tracerA.addRef()));
  auto [capA, sessionA] = startSession(*entrypointA);
  call(capA, "first", ws);

  // Session B's request is delivered after A's, so it is the actor's IoContext's current request
  // from here on.
  auto tracerB = kj::rc<RecordingTracer>();
  auto entrypointB = fixture.makeWorkerEntrypoint(kj::Rc<BaseTracer>(tracerB.addRef()));
  auto [capB, sessionB] = startSession(*entrypointB);
  call(capB, "other", ws);

  // The protocol allows one top-level call per session, but the session does not enforce it.
  call(capA, "second", ws);

  KJ_EXPECT(tracerA->events == "onset;jsRpc:first;return;jsRpc:second;return;", tracerA->events);
  KJ_EXPECT(tracerB->events == "onset;jsRpc:other;return;", tracerB->events);

  capA = nullptr;
  sessionA.wait(ws);
  capB = nullptr;
  sessionB.wait(ws);
}

// Internal modules the wrapper module tests name, as the module registry has them.
constexpr kj::StringPtr WRAPPER_MODULE = "test-internal:wrapper"_kj;
constexpr kj::StringPtr NOT_A_FUNCTION_MODULE = "test-internal:not-a-function"_kj;
constexpr kj::StringPtr MISSING_MODULE = "test-internal:missing"_kj;

// Owns a worker whose main module is `mainModuleSource`, with the internal modules above. The
// worker is a Durable Object if `actorClassName` is given. It uses the new module registry,
// which lets the test add internal modules of its own.
struct WrapperModuleTest {
  WrapperModuleTest(kj::StringPtr mainModuleSource, kj::Maybe<kj::StringPtr> actorClassName)
      : fixture(makeParams(mainModuleSource, actorClassName, flagsMessage)) {}

  static TestFixture::SetupParams makeParams(kj::StringPtr mainModuleSource,
      kj::Maybe<kj::StringPtr> actorClassName,
      capnp::MallocMessageBuilder& flagsMessage) {
    const auto base = "file:///"_url;
    jsg::modules::ModuleRegistry::Builder registryBuilder(base);
    jsg::modules::ModuleBundle::BundleBuilder bundleBuilder(base);
    bundleBuilder.addEsmModule("main"_kj, jsg::copyToArc(mainModuleSource.asArray()));
    jsg::modules::ModuleBundle::BuiltinBuilder internalBuilder(
        jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN_ONLY);
    // The wrapper records how it was constructed, and forwards to the object it wraps.
    internalBuilder.addEsm(
        KJ_ASSERT_NONNULL(jsg::Url::tryParse(WRAPPER_MODULE)), jsg::copyToArc(R"JS(
          export default class {
            constructor(ctx, env, inner) {
              this.inner = inner;
              globalThis.events += `construct:${typeof ctx}:${inner.name()};`;
            }
            viaWrapper() {
              globalThis.events += `viaWrapper:${this.inner.name()};`;
            }
          }
        )JS"_kj.asArray()));
    internalBuilder.addEsm(KJ_ASSERT_NONNULL(jsg::Url::tryParse(NOT_A_FUNCTION_MODULE)),
        jsg::copyToArc("export default 42;"_kj.asArray()));
    registryBuilder.add(bundleBuilder.finish()).add(internalBuilder.finish());

    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setNewModuleRegistry(true);
    return {
      .featureFlags = flags.asReader(),
      .mainModuleSource = mainModuleSource,
      .actorId = actorClassName.map(
          [](kj::StringPtr) { return Worker::Actor::Id(kj::str("jsrpc-wrapper-module-test")); }),
      .actorClassName = actorClassName,
      .newModuleRegistry = registryBuilder.finish(),
    };
  }

  // Makes one top-level call to `method` in a new session with `wrapperModule`, and returns its
  // failure, or kj::none if it succeeded.
  kj::Maybe<kj::Exception> callThrough(kj::StringPtr wrapperModule, kj::StringPtr method) {
    auto entrypoint = fixture.makeWorkerEntrypoint();
    auto [cap, session] = startSession(*entrypoint, kj::str(wrapperModule));
    auto result = kj::runCatchingExceptions([&]() { call(cap, method, fixture.getWaitScope()); });
    cap = nullptr;
    session.wait(fixture.getWaitScope());
    return result;
  }

  // Declared before `fixture`, whose flags it holds.
  capnp::MallocMessageBuilder flagsMessage;
  TestFixture fixture;
};

// A Durable Object class that doesn't extend DurableObject: a wrapper module exempts it from
// the check that would reject its RPC calls otherwise.
constexpr kj::StringPtr WRAPPED_ACTOR_SOURCE = R"JS(
  globalThis.events = "";
  export default class {
    name() { return "actor"; }
  }
)JS"_kj;

KJ_TEST("a JS RPC session invokes its methods on the wrapper module's instance") {
  WrapperModuleTest test(WRAPPED_ACTOR_SOURCE, "default"_kj);

  KJ_EXPECT(test.callThrough(WRAPPER_MODULE, "viaWrapper") == kj::none);
  auto events = getJsEvents(test.fixture);
  KJ_EXPECT(events == "construct:object:actor;viaWrapper:actor;", events);

  // The wrapped object's own methods aren't the target's.
  auto e = KJ_ASSERT_NONNULL(test.callThrough(WRAPPER_MODULE, "name"));
  KJ_EXPECT(
      e.getDescription().contains("The RPC receiver does not implement the method \"name\"."), e);
}

KJ_TEST("a JS RPC session can apply a wrapper module only to a Durable Object") {
  WrapperModuleTest test(R"JS(
    globalThis.events = "";
    export default { viaWrapper() {} };
  )JS"_kj,
      kj::none);

  auto e = KJ_ASSERT_NONNULL(test.callThrough(WRAPPER_MODULE, "viaWrapper"));
  KJ_EXPECT(
      e.getDescription().contains("Wrapper modules can only be applied to Durable Objects."), e);
  KJ_EXPECT(getJsEvents(test.fixture) == "");
}

KJ_TEST("a JS RPC session fails on a wrapper module that is unknown or doesn't export a function") {
  WrapperModuleTest test(WRAPPED_ACTOR_SOURCE, "default"_kj);

  auto missing = KJ_ASSERT_NONNULL(test.callThrough(MISSING_MODULE, "viaWrapper"));
  KJ_EXPECT(missing.getDescription().contains(kj::str("Unknown internal module: ", MISSING_MODULE)),
      missing);

  auto notAFunction = KJ_ASSERT_NONNULL(test.callThrough(NOT_A_FUNCTION_MODULE, "viaWrapper"));
  KJ_EXPECT(
      notAFunction.getDescription().contains("Internal module's default export is not a function."),
      notAFunction);

  // A wrapper is constructed with `new`, which yields an object or throws, so the check that it
  // returned an object cannot fail.
}

}  // namespace
}  // namespace workerd::api
