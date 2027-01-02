// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The contract of events/event-target-internals.ts, the seam the bootstrap's EventTarget
// subclasses use, on both of its arms: over the C++ EventTarget, and under the TS_EVENT_TARGET
// autogate over the TypeScript one. The subclasses rely on the contract alone, so each case
// expects the same of both. event-target-bootstrap-test.c++ tests the native ops of the C++ arm.

#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/test.h>

namespace workerd {
namespace {

// Runs `body` as the body of a function of `seam`, the exports of events/event-target-internals,
// on each arm, and expects it to return `expected` (as a string) on both.
void expectOnBothArms(kj::StringPtr body,
    kj::StringPtr expected,
    kj::Maybe<CompatibilityFlags::Reader> featureFlags = kj::none) {
  for (bool typeScript: {false, true}) {
    TestFixture::SetupParams params{.featureFlags = featureFlags};
    if (typeScript) {
      params.autogateKeys = kj::arr(util::AutogateKey::TS_EVENT_TARGET);
    } else {
      params.excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_EVENT_TARGET);
    }
    TestFixture fixture(kj::mv(params));
    fixture.runInIoContext([&](const TestFixture::Environment& env) {
      auto& js = env.js;
      auto seam = requireBootstrapExport(js, "events/event-target-internals"_kj);
      // Only the TypeScript EventTarget's prototype is on the global's chain.
      auto usesTypeScript =
          jsg::NonModuleScript::compile(js, "globalThis instanceof EventTarget"_kj, "arm.js"_kj)
              .runAndReturn(js);
      KJ_EXPECT(usesTypeScript.toString(js) == (typeScript ? "true"_kj : "false"_kj));
      auto code = kj::str("((seam) => {", body, "})");
      auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, code, "seam-test.js"_kj)
                                      .runAndReturn(js)
                                      .tryCast<jsg::JsFunction>());
      auto result = fn.call(js, js.undefined(), seam).toString(js);
      KJ_EXPECT(result == expected, typeScript, result, expected);
    });
  }
}

KJ_TEST("The seam's EventTarget is the global one") {
  expectOnBothArms(R"js(
    return [
      seam.EventTarget === EventTarget,
      seam.EventTargetPrototype === EventTarget.prototype,
      new (class extends seam.EventTarget {})() instanceof EventTarget,
    ].join();
  )js"_kj,
      "true,true,true"_kj);
}

KJ_TEST("Listener-count hooks see every change in the number of listeners of their type") {
  expectOnBothArms(R"js(
    const target = new (class Port extends seam.EventTarget {})();
    const calls = [];
    seam.setListenerCountHook(target, 'message', (type, count) => calls.push(type + count));

    const a = () => {};
    target.addEventListener('message', a);
    // A duplicate registration changes nothing, and other types are not reported.
    target.addEventListener('message', a);
    target.addEventListener('other', a);

    // A once-listener is removed as it is dispatched.
    target.addEventListener('message', () => {}, { once: true });
    seam.dispatchEvent(target, new Event('message'), 'report');

    // A listener registered with an AbortSignal is removed when it aborts.
    const controller = new AbortController();
    target.addEventListener('message', () => {}, { signal: controller.signal });
    controller.abort();

    target.removeEventListener('message', a);

    // The handler attribute's listener occupies a slot of its own, kept across reassignment.
    seam.setEventHandlerAttribute(target, 'message', () => {});
    seam.setEventHandlerAttribute(target, 'message', () => {});
    seam.setEventHandlerAttribute(target, 'message', null);
    return calls.join();
  )js"_kj,
      "message1,message2,message1,message2,message1,message0,message1,message0"_kj);
}

KJ_TEST("A listener-count hook replaces the previous hook for its type") {
  expectOnBothArms(R"js(
    const target = new EventTarget();
    const calls = [];
    seam.setListenerCountHook(target, 'a', (type, count) => calls.push('first:' + type));
    seam.setListenerCountHook(target, 'b', (type, count) => calls.push('b:' + type));
    seam.setListenerCountHook(target, 'a', (type, count) => calls.push('second:' + type));
    target.addEventListener('a', () => {});
    target.addEventListener('b', () => {});
    return calls.join();
  )js"_kj,
      "second:a,b:b"_kj);
}

KJ_TEST("The handler attribute keeps its position across reassignment, and fires once") {
  expectOnBothArms(R"js(
    const target = new EventTarget();
    const order = [];
    target.addEventListener('message', () => order.push('a'));
    const first = () => order.push('first');
    seam.setEventHandlerAttribute(target, 'message', first);
    const same = seam.getEventHandlerAttribute(target, 'message') === first;
    target.addEventListener('message', () => order.push('c'));
    seam.setEventHandlerAttribute(target, 'message', () => order.push('b'));
    // A managed type is not also read as a plain on<type> property.
    target.onmessage = () => order.push('reflected');
    seam.dispatchEvent(target, new Event('message'), 'report');

    // Clearing it, then assigning again, takes a fresh position at the end.
    seam.setEventHandlerAttribute(target, 'message', undefined);
    const cleared = seam.getEventHandlerAttribute(target, 'message');
    seam.setEventHandlerAttribute(target, 'message', () => order.push('last'));
    seam.dispatchEvent(target, new Event('message'), 'report');
    return [same, cleared, order.join()].join(';');
  )js"_kj,
      "true;;a,b,c,a,c,last"_kj);
}

KJ_TEST("The handler attribute retains non-callable objects and drops primitives") {
  expectOnBothArms(R"js(
    const target = new EventTarget();
    const object = {};
    seam.setEventHandlerAttribute(target, 'x', object);
    const retained = seam.getEventHandlerAttribute(target, 'x') === object;
    seam.dispatchEvent(target, new Event('x'), 'report');
    seam.setEventHandlerAttribute(target, 'x', 5);
    return [retained, seam.getEventHandlerAttribute(target, 'x')].join();
  )js"_kj,
      "true,"_kj);
}

constexpr kj::StringPtr HANDLER_RECEIVER = R"js(
  const target = new EventTarget();
  let receiver;
  seam.setEventHandlerAttribute(target, 'x', function () {
    receiver = this;
    return true;
  });
  const event = new Event('x', { cancelable: true });
  seam.dispatchEvent(target, event, 'report');
  return [receiver === globalThis, receiver === target, event.defaultPrevented].join();
)js"_kj;

KJ_TEST("The handler attribute is called on the global object and cancels by returning true") {
  expectOnBothArms(HANDLER_RECEIVER, "true,false,true"_kj);
}

KJ_TEST("The handler attribute is called on the target under set_event_target_this") {
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setSetEventTargetThis(true);
  expectOnBothArms(HANDLER_RECEIVER, "false,true,true"_kj, flags.asReader());
}

KJ_TEST("A reporting dispatch reports each listener exception and returns the first") {
  expectOnBothArms(R"js(
    const reported = [];
    const onError = (event) => {
      reported.push(event.error instanceof Error ? event.error.message : String(event.error));
      event.preventDefault();
    };
    addEventListener('error', onError);
    try {
      const target = new EventTarget();
      const order = [];
      const boom = new Error('first');
      target.addEventListener('x', () => { order.push(1); throw boom; });
      target.addEventListener('x', () => { order.push(2); throw new Error('second'); });
      target.addEventListener('x', () => order.push(3));
      const outcome = seam.dispatchEvent(target, new Event('x'), 'report');

      const quiet = seam.dispatchEvent(new EventTarget(), new Event('x'), 'report');

      // A thrown undefined is still distinguishable from no exception.
      const undefinedThrower = new EventTarget();
      undefinedThrower.addEventListener('x', () => { throw undefined; });
      const thrownUndefined = seam.dispatchEvent(undefinedThrower, new Event('x'), 'report');

      return [
        outcome.exception === boom,
        // A record that inherits nothing from Object.prototype.
        outcome instanceof Object,
        order.join(''),
        reported.join('+'),
        quiet,
        'exception' in thrownUndefined && thrownUndefined.exception === undefined,
      ].join();
    } finally {
      removeEventListener('error', onError);
    }
  )js"_kj,
      "true,false,123,first+second+undefined,,true"_kj);
}

KJ_TEST("A propagating dispatch ends at the first listener exception and throws it") {
  expectOnBothArms(R"js(
    const target = new EventTarget();
    const order = [];
    target.addEventListener('x', () => { order.push(1); throw new Error('boom'); });
    target.addEventListener('x', () => order.push(2));
    try {
      seam.dispatchEvent(target, new Event('x'), 'propagate');
      return 'did not throw';
    } catch (e) {
      return [e.message, order.join('')].join();
    }
  )js"_kj,
      "boom,1"_kj);
}

constexpr kj::StringPtr EFFECTIVE_POLICIES = R"js(
  return [
    seam.effectiveExceptionPolicy('report'),
    seam.effectiveExceptionPolicy('propagate'),
  ].join();
)js"_kj;

KJ_TEST("A reporting dispatch propagates without spec_compliant_dispatch_exceptions") {
  expectOnBothArms(EFFECTIVE_POLICIES, "propagate,propagate"_kj);

  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setSpecCompliantDispatchExceptions(true);
  expectOnBothArms(EFFECTIVE_POLICIES, "report,propagate"_kj, flags.asReader());
}

KJ_TEST("A trusted event looks as the runtime fires one, and dispatches") {
  expectOnBothArms(R"js(
    const event = seam.createTrustedEvent('x');
    const target = new EventTarget();
    let seen;
    target.addEventListener('x', (e) => { seen = e; });
    seam.dispatchEvent(target, event, 'report');
    return [
      Object.getPrototypeOf(event) === Event.prototype,
      event.type,
      event.isTrusted,
      event.bubbles,
      event.cancelable,
      seen === event,
    ].join();
  )js"_kj,
      "true,x,true,false,false,true"_kj);
}

}  // namespace
}  // namespace workerd
