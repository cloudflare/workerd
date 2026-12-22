// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The events bridge (js-event-target.h) on both of its arms: the C++ EventTarget, and under the
// TS_EVENT_TARGET autogate the TypeScript one, which the bridge calls through
// events/cpp_exports.ts. Each case runs the same code on both arms.

#include <workerd/api/global-scope.h>
#include <workerd/api/js-event-target.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

using Callback = jsg::Function<v8::Local<v8::Value>(const v8::FunctionCallbackInfo<v8::Value>&)>;

// Runs `func` in an IoContext on each arm, with attributes on prototypes, as the main suites have
// them.
void onBothArms(kj::Function<void(const TestFixture::Environment&, bool typeScript)> func) {
  for (bool typeScript: {false, true}) {
    // The fixture copies the flags as it is constructed.
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setJsgPropertyOnPrototypeTemplate(true);
    TestFixture::SetupParams params{.featureFlags = flags.asReader()};
    if (typeScript) {
      params.autogateKeys = kj::arr(util::AutogateKey::TS_EVENT_TARGET);
    } else {
      params.excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_EVENT_TARGET);
    }
    TestFixture fixture(kj::mv(params));
    fixture.runInIoContext([&](const TestFixture::Environment& env) {
      KJ_CONTEXT(typeScript);
      func(env, typeScript);
    });
  }
}

// Calls `code`, a function expression, with `arg`.
jsg::JsValue callScript(jsg::Lock& js, kj::StringPtr code, jsg::JsValue arg) {
  auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, code, "js-event-target-test.js"_kj)
                                  .runAndReturn(js)
                                  .tryCast<jsg::JsFunction>());
  return fn.call(js, js.undefined(), arg);
}

kj::String callScriptToString(jsg::Lock& js, kj::StringPtr code, jsg::JsValue arg) {
  return callScript(js, code, arg).toString(js);
}

// A C++ target, and the value JavaScript sees for it.
struct WrappedTarget {
  jsg::Ref<EventTarget> target;
  jsg::JsValue wrapper;
};

WrappedTarget wrapNewTarget(jsg::Lock& js) {
  auto target = EventTarget::constructor(js);
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<EventTarget>>());
  auto wrapper = jsg::JsValue(handler.wrap(js, target.addRef()));
  return {kj::mv(target), wrapper};
}

// Adds listeners for 'x' and 'y' from JavaScript, through EventTarget.prototype's method, which
// on either arm is the one the target inherits. The listener, globalThis.record, records each
// event it gets in globalThis.seen.
constexpr kj::StringPtr ADD_LISTENERS = R"js((target) => {
  globalThis.seen = [];
  const record = (e) => seen.push(e.type + ':' + e.isTrusted + ':' + (e.target === target));
  globalThis.record = record;
  const add = EventTarget.prototype.addEventListener;
  add.call(target, 'x', record);
  add.call(target, 'x', record, { capture: true });
  add.call(target, 'y', record);
})js"_kj;

constexpr kj::StringPtr SEEN = "() => globalThis.seen.join()"_kj;

KJ_TEST("A target JavaScript has not seen, or given listeners, has none") {
  onBothArms([](const TestFixture::Environment& env, bool) {
    auto& js = env.js;
    auto unseen = EventTarget::constructor(js);
    auto wrapped = wrapNewTarget(js);
    for (auto* target: {unseen.get(), wrapped.target.get()}) {
      auto bridge = JsEventTarget::from(js, *target);
      KJ_EXPECT(bridge.getListenerCount(js, "x"_kj) == 0);
      KJ_EXPECT(bridge.getListenerTypes(js).size() == 0);
      auto result = bridge.dispatch(js, JsEvent::createTrusted(js, "x"));
      KJ_EXPECT(result.result);
      KJ_EXPECT(result.firstException == kj::none);
      bridge.removeAllListeners(js);
    }
  });
}

KJ_TEST("A dispatch calls the on<type> property of a target with no listeners") {
  onBothArms([](const TestFixture::Environment& env, bool) {
    auto& js = env.js;
    auto [target, wrapper] = wrapNewTarget(js);
    callScript(js, R"js((target) => {
      globalThis.seen = [];
      target.onx = (e) => seen.push(e.type);
    })js"_kj,
        wrapper);
    auto bridge = JsEventTarget::from(js, *target);
    KJ_EXPECT(bridge.getListenerCount(js, "x"_kj) == 0);
    bridge.dispatch(js, JsEvent::createTrusted(js, "x"));
    auto seen = callScriptToString(js, SEEN, js.undefined());
    KJ_EXPECT(seen == "x", seen);
  });
}

KJ_TEST("The bridge sees the listeners JavaScript adds, and dispatches to them") {
  onBothArms([](const TestFixture::Environment& env, bool typeScript) {
    auto& js = env.js;
    auto [target, wrapper] = wrapNewTarget(js);
    callScript(js, ADD_LISTENERS, wrapper);

    auto bridge = JsEventTarget::from(js, *target);
    KJ_EXPECT(bridge.getListenerCount(js, "x"_kj) == 2);
    KJ_EXPECT(bridge.getListenerCount(js, kj::arr("x"_kj, "y"_kj, "z"_kj)) == 3);
    auto types = kj::strArray(bridge.getListenerTypes(js), ",");
    KJ_EXPECT(types == "x,y", types);

    KJ_EXPECT(bridge.dispatch(js, JsEvent::createTrusted(js, "x")).result);
    KJ_EXPECT(bridge.dispatch(js, JsEvent::createTrusted(js, "y")).result);
    auto seen = callScriptToString(js, SEEN, js.undefined());
    KJ_EXPECT(seen == "x:true:true,x:true:true,y:true:true", seen);

    // The C++ EventTarget remembers a type whose listeners JavaScript has removed.
    callScript(js,
        "(target) => EventTarget.prototype.removeEventListener.call(target, 'y', record)"_kj,
        wrapper);
    KJ_EXPECT(bridge.getListenerCount(js, "y"_kj) == 0);
    types = kj::strArray(bridge.getListenerTypes(js), ",");
    KJ_EXPECT(types == (typeScript ? "x"_kj : "x,y"_kj), types);

    // Nothing is told of the removal of them all.
    bridge.removeAllListeners(js);
    KJ_EXPECT(bridge.getListenerCount(js, kj::arr("x"_kj, "y"_kj)) == 0);
    KJ_EXPECT(bridge.getListenerTypes(js).size() == 0);
    KJ_EXPECT(bridge.dispatch(js, JsEvent::createTrusted(js, "x")).result);
    seen = callScriptToString(js, SEEN, js.undefined());
    KJ_EXPECT(seen == "x:true:true,x:true:true,y:true:true", seen);
  });
}

KJ_TEST("The bridge reports or propagates listener exceptions, as asked") {
  onBothArms([](const TestFixture::Environment& env, bool) {
    auto& js = env.js;
    auto [target, wrapper] = wrapNewTarget(js);
    callScript(js, R"js((target) => {
      globalThis.reported = [];
      addEventListener('error', (e) => {
        reported.push(e.error.message);
        e.preventDefault();
      });
      const add = EventTarget.prototype.addEventListener;
      add.call(target, 'x', () => { throw new Error('first'); });
      add.call(target, 'x', () => { throw new Error('second'); });
    })js"_kj,
        wrapper);
    auto bridge = JsEventTarget::from(js, *target);

    auto result = bridge.dispatch(
        js, JsEvent::createTrusted(js, "x"), JsEventTarget::DispatchExceptionPolicy::REPORT);
    KJ_EXPECT(result.result);
    auto& exception = KJ_ASSERT_NONNULL(result.firstException);
    auto message = callScriptToString(js, "(e) => e.message"_kj, exception.getHandle(js));
    KJ_EXPECT(message == "first", message);
    auto reported = callScriptToString(js, "() => reported.join()"_kj, js.undefined());
    KJ_EXPECT(reported == "first,second", reported);

    auto thrown = js.tryCatch([&]() -> kj::String {
      bridge.dispatch(js, JsEvent::createTrusted(js, "x"));
      return kj::str("did not throw");
    }, [&](jsg::Value exception) {
      return callScriptToString(js, "(e) => e.message"_kj, jsg::JsValue(exception.getHandle(js)));
    });
    KJ_EXPECT(thrown == "first", thrown);
  });
}

KJ_TEST("The bridge reaches the global scope's listeners") {
  onBothArms([](const TestFixture::Environment& env, bool) {
    auto& js = env.js;
    callScript(js, R"js(() => {
      globalThis.seen = [];
      addEventListener('global', function (e) {
        seen.push(this === globalThis, e.target === globalThis, e.isTrusted);
      });
    })js"_kj,
        js.undefined());

    auto bridge = JsEventTarget::from(js, env.lock.getGlobalScope());
    KJ_EXPECT(bridge.getListenerCount(js, "global"_kj) == 1);
    auto types = kj::strArray(bridge.getListenerTypes(js), ",");
    KJ_EXPECT(types.contains("global"), types);
    KJ_EXPECT(bridge.dispatch(js, JsEvent::createTrusted(js, "global")).result);
    auto seen = callScriptToString(js, SEEN, js.undefined());
    KJ_EXPECT(seen == "true,true,true", seen);
  });
}

KJ_TEST("The runtime's events reach listeners as instances of the global Event") {
  onBothArms([](const TestFixture::Environment& env, bool) {
    auto& js = env.js;
    auto [target, wrapper] = wrapNewTarget(js);
    callScript(js, R"js((target) => {
      globalThis.seen = [];
      const record = (e) => seen.push([
        e.type,
        Object.getPrototypeOf(e).constructor.name,
        e instanceof Event,
        e.isTrusted,
        e.cancelable,
        e.code,
      ].join(':'));
      for (const type of ['plain', 'close', 'extendable']) {
        EventTarget.prototype.addEventListener.call(target, type, record);
      }
    })js"_kj,
        wrapper);
    auto bridge = JsEventTarget::from(js, *target);
    bridge.dispatch(js, JsEvent::createTrusted(js, "plain"));
    bridge.dispatch(js, JsEvent::createCloseEvent(js, 1000, kj::str("bye"), true));
    bridge.dispatch(js, JsEvent(js.alloc<ExtendableEvent>("extendable")));
    auto seen = callScriptToString(js, SEEN, js.undefined());
    KJ_EXPECT(seen ==
            "plain:Event:true:true:false:,"
            "close:CloseEvent:true:true:false:1000,"
            "extendable:ExtendableEvent:true:true:false:",
        seen);
  });
}

// What FetchEvent.respondWith() does from inside a listener: it forces the event's canceled flag,
// even in a passive listener, and stops its immediate propagation.
KJ_TEST("JsEvent forces cancellation and stops immediate propagation mid-dispatch") {
  onBothArms([](const TestFixture::Environment& env, bool) {
    auto& js = env.js;
    auto [target, wrapper] = wrapNewTarget(js);
    auto event = js.alloc<ExtendableEvent>("x");
    Callback respond = [&event](jsg::Lock& js,
                           const v8::FunctionCallbackInfo<v8::Value>&) -> v8::Local<v8::Value> {
      JsEvent(event.addRef()).forcePreventDefault(js);
      JsEvent(event.addRef()).stopImmediatePropagation(js);
      return js.undefined();
    };
    auto respondFn = jsg::JsValue(js.wrapReturningFunction(js.v8Context(), kj::mv(respond)));
    jsg::JsValue args = js.arr(wrapper, respondFn);
    callScript(js, R"js(([target, respond]) => {
      globalThis.seen = [];
      const add = EventTarget.prototype.addEventListener;
      add.call(target, 'x', (e) => {
        // Has no effect in a passive listener.
        e.preventDefault();
        seen.push('passive');
      }, { passive: true });
      add.call(target, 'x', () => {
        seen.push('respond');
        respond();
      }, { passive: true });
      add.call(target, 'x', () => seen.push('stopped'));
    })js"_kj,
        args);

    auto bridge = JsEventTarget::from(js, *target);
    KJ_EXPECT(!bridge.dispatch(js, JsEvent(event.addRef())).result);
    auto seen = callScriptToString(js, SEEN, js.undefined());
    KJ_EXPECT(seen == "passive,respond", seen);
  });
}

// AbortSignal removes its listeners in a KJ_DEFER, so as the stack unwinds from a termination.
KJ_TEST("While execution is terminating, the bridge leaves the termination pending") {
  onBothArms([](const TestFixture::Environment& env, bool) {
    auto& js = env.js;
    auto [target, wrapper] = wrapNewTarget(js);
    callScript(js, ADD_LISTENERS, wrapper);
    auto bridge = JsEventTarget::from(js, *target);
    auto global = JsEventTarget::from(js, env.lock.getGlobalScope());

    auto event = JsEvent::createTrusted(js, "x");

    js.v8Isolate->TerminateExecution();
    KJ_DEFER(js.v8Isolate->CancelTerminateExecution());
    // A dispatch that would call a listener throws.
    try {
      bridge.dispatch(js, kj::mv(event));
      KJ_FAIL_EXPECT("dispatch did not throw");
    } catch (jsg::JsExceptionThrown&) {}
    KJ_EXPECT(js.v8Isolate->IsExecutionTerminating());

    bridge.getListenerCount(js, "x"_kj);
    bridge.getListenerTypes(js);
    bridge.removeAllListeners(js);
    global.removeAllListeners(js);
    KJ_EXPECT(js.v8Isolate->IsExecutionTerminating());
  });
}

KJ_TEST("The event handler attribute goes through the bridge under TS_EVENT_TARGET") {
  onBothArms([](const TestFixture::Environment& env, bool typeScript) {
    if (!typeScript) return;
    auto& js = env.js;
    auto [target, wrapper] = wrapNewTarget(js);
    auto bridge = JsEventTarget::from(js, *target);
    auto handler = callScript(js, R"js((target) => {
      globalThis.seen = [];
      return function (e) {
        seen.push(this === globalThis, e.target === target);
        return true;
      };
    })js"_kj,
        wrapper);

    KJ_EXPECT(bridge.getEventHandlerAttribute(js, "x"_kj) == kj::none);
    bridge.setEventHandlerAttribute(js, "x"_kj, handler);
    KJ_EXPECT(KJ_ASSERT_NONNULL(bridge.getEventHandlerAttribute(js, "x"_kj)) == handler);
    KJ_EXPECT(bridge.getListenerCount(js, "x"_kj) == 1);
    KJ_EXPECT(!bridge.dispatch(js, JsEvent::createTrusted(js, "x")).result);
    auto seen = callScriptToString(js, SEEN, js.undefined());
    KJ_EXPECT(seen == "true,true", seen);

    bridge.setEventHandlerAttribute(js, "x"_kj, js.null());
    KJ_EXPECT(bridge.getEventHandlerAttribute(js, "x"_kj) == kj::none);
    KJ_EXPECT(bridge.getListenerCount(js, "x"_kj) == 0);
  });
}

}  // namespace
}  // namespace workerd::api
