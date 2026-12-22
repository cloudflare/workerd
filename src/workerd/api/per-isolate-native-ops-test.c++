// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The native ops called as user code could call them, were one to reach it (see NativeOps in
// per-isolate-native-ops.h). The suites of the globals that the ops back test the bootstrap's own
// calls.

#include <workerd/api/per-isolate-native-ops.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd {
namespace {

// What `fn()` throws, as a string.
constexpr kj::StringPtr ERROR_OF = R"js(
  const errorOf = (fn) => {
    try { fn(); return 'no error'; } catch (e) { return String(e); }
  };
)js"_kj;

// Runs `body` as the body of a function of `ops`, the object that nativeOps(`name`) returns to a
// bootstrap script, after ERROR_OF. Returns the function's result as a string.
kj::String runWithOps(kj::StringPtr name, kj::StringPtr body) {
  TestFixture fixture;

  kj::String result;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto ops = js.objNoProto();
    bool found = false;
    for (auto& entry: getPerIsolateNativeOps()) {
      if (entry.name == name) {
        entry.initialize(js, ops);
        found = true;
      }
    }
    KJ_ASSERT(found, "no such native ops", name);

    auto code = kj::str("((ops) => {", ERROR_OF, body, "})");
    auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, code, "native-ops-test.js"_kj)
                                    .runAndReturn(js)
                                    .tryCast<jsg::JsFunction>());
    result = fn.call(js, js.undefined(), ops).toString(js);
  });
  return result;
}

KJ_TEST("structuredClone op rejects a transfer list with holes") {
  auto result = runWithOps("serialization"_kj, R"js(
    const short = [new ArrayBuffer(1)];
    short.length = 3;
    return [
      errorOf(() => ops.structuredClone({}, short)),
      errorOf(() => ops.structuredClone({}, [new ArrayBuffer(1), , new ArrayBuffer(1)])),
      errorOf(() => ops.structuredClone({}, 1)),
      errorOf(() => ops.structuredClone({}, undefined)),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "TypeError: structuredClone() expects an array without holes.\n"
          "TypeError: structuredClone() expects an array without holes.\n"
          "TypeError: structuredClone() expects an array of objects to transfer.\n"
          "no error",
      result);
}

KJ_TEST("timer ops reject an argument list with holes") {
  // The checks precede scheduling, so none of these sets a timer.
  auto result = runWithOps("timers"_kj, R"js(
    const short = [1];
    short.length = 3;
    return [
      errorOf(() => ops.setTimeout(() => {}, 0, short)),
      errorOf(() => ops.setInterval(() => {}, 0, [1, , 3])),
      errorOf(() => ops.setImmediate(() => {}, short)),
      errorOf(() => ops.setTimeout(() => {}, 0, 1)),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "TypeError: setTimeout() expects an array without holes.\n"
          "TypeError: setInterval() expects an array without holes.\n"
          "TypeError: setImmediate() expects an array without holes.\n"
          "TypeError: setTimeout() expects an array of arguments.",
      result);
}

KJ_TEST("getAborted op reads a signal's state and nothing else") {
  auto result = runWithOps("abort"_kj, R"js(
    const live = new AbortController().signal;
    const aborted = AbortSignal.abort();
    // A redefined `aborted` property is not what the op reads.
    Object.defineProperty(aborted, 'aborted', { get() { throw new Error('read'); } });
    return [
      ops.getAborted(live),
      ops.getAborted(aborted),
      ops.getAborted(undefined),
      ops.getAborted({ aborted: true }),
      ops.getAborted(Object.create(AbortSignal.prototype)),
      ops.getAborted(new EventTarget()),
    ].map(String).join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "false\n"
          "true\n"
          "undefined\n"
          "undefined\n"
          "undefined\n"
          "undefined",
      result);
}

KJ_TEST("pending-reason ops take only a signal's handle") {
  // The handle is reachable only through a signal's private property, so none of these is one: an
  // ordinary object, the wrapper of another C++ type, and a signal, of either implementation.
  auto result = runWithOps("abort"_kj, R"js(
    const values = [undefined, {}, new Headers(), AbortSignal.abort()];
    return values.flatMap((value) => [
      errorOf(() => ops.hasPendingReason(value)),
      errorOf(() => ops.pendingReason(value)),
    ]).join('\n');
  )js"_kj);
  kj::Vector<kj::StringPtr> expected;
  for (auto i KJ_UNUSED: kj::zeroTo(4)) {
    expected.add("TypeError: hasPendingReason() expects the handle of an AbortSignal"_kj);
    expected.add("TypeError: pendingReason() expects the handle of an AbortSignal"_kj);
  }
  KJ_EXPECT(result == kj::strArray(expected, "\n"), result);
}

KJ_TEST("logWarning op rejects a non-string") {
  auto result = runWithOps("warnings"_kj, R"js(
    return [
      errorOf(() => ops.logWarning(1)),
      errorOf(() => ops.logWarning()),
      errorOf(() => ops.logWarning('a warning')),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "TypeError: logWarning() expects a string\n"
          "TypeError: logWarning() expects a string\n"
          "no error",
      result);
}

KJ_TEST("reportListenerError op reports any value without throwing") {
  auto result = runWithOps("events"_kj, R"js(
    return [
      errorOf(() => ops.reportListenerError(new Error('boom'))),
      errorOf(() => ops.reportListenerError(undefined)),
      errorOf(() => ops.reportListenerError({ get stack() { throw new Error('stack'); } })),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "no error\n"
          "no error\n"
          "no error",
      result);
}

KJ_TEST("describeNativeTarget op describes a C++ EventTarget's own wrapper and nothing else") {
  auto result = runWithOps("events"_kj, R"js(
    const describe = (value) => {
      const types = ops.describeNativeTarget(value);
      if (types === undefined) return 'undefined';
      return `${Array.isArray(types)}:[${types}]`;
    };
    class Subclass extends EventTarget {}
    return [
      describe(new EventTarget()),
      describe(new Subclass()),
      describe(new AbortController().signal),
      describe(new WebSocketPair()[0]),
      // An object that inherits from a wrapper is not one.
      describe(Object.create(new EventTarget())),
      // Nor is the global scope, which is a target of its own kind.
      describe(globalThis),
      describe({}),
      describe(new Event('x')),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "true:[]\n"
          "true:[]\n"
          "true:[abort]\n"
          "true:[]\n"
          "undefined\n"
          "undefined\n"
          "undefined\n"
          "undefined",
      result);
}

KJ_TEST("nativeListenerCountChanged op checks its arguments") {
  auto result = runWithOps("events"_kj, R"js(
    const signal = new AbortController().signal;
    return [
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', 1)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', 0)),
      errorOf(() => ops.nativeListenerCountChanged(Object.create(signal), 'abort', 1)),
      errorOf(() => ops.nativeListenerCountChanged({}, 'abort', 1)),
      errorOf(() => ops.nativeListenerCountChanged(globalThis, 'abort', 1)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 1, 1)),
      // Only the types the target observes.
      errorOf(() => ops.nativeListenerCountChanged(signal, 'other', 1)),
      errorOf(() => ops.nativeListenerCountChanged(new EventTarget(), 'abort', 1)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', '1')),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', -1)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', 1.5)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', NaN)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', Infinity)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', 2 ** 53)),
      errorOf(() => ops.nativeListenerCountChanged(signal, 'abort', 2 ** 53 - 1)),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "no error\n"
          "no error\n"
          "TypeError: nativeListenerCountChanged() expects a C++ EventTarget\n"
          "TypeError: nativeListenerCountChanged() expects a C++ EventTarget\n"
          "TypeError: nativeListenerCountChanged() expects a C++ EventTarget\n"
          "TypeError: nativeListenerCountChanged() expects a string event type\n"
          "TypeError: nativeListenerCountChanged() expects an event type that the target "
          "observes\n"
          "TypeError: nativeListenerCountChanged() expects an event type that the target "
          "observes\n"
          "TypeError: nativeListenerCountChanged() expects a number count\n"
          "TypeError: nativeListenerCountChanged() expects an integer count of zero or more\n"
          "TypeError: nativeListenerCountChanged() expects an integer count of zero or more\n"
          "TypeError: nativeListenerCountChanged() expects an integer count of zero or more\n"
          "TypeError: nativeListenerCountChanged() expects an integer count of zero or more\n"
          "TypeError: nativeListenerCountChanged() expects an integer count of zero or more\n"
          "no error",
      result);
}

KJ_TEST("describeNativeEvent op describes a C++ Event's own wrapper and nothing else") {
  auto result = runWithOps("events"_kj, R"js(
    // The flags' bits, in EventTargetBootstrap::NativeEventFlag's order.
    const names = ['trusted', 'bubbles', 'cancelable', 'composed', 'stopped', 'canceled',
        'propagationStopped'];
    const describe = (value) => {
      const description = ops.describeNativeEvent(value);
      if (description === undefined) return 'undefined';
      const [type, flags] = description;
      if (flags >= 1 << names.length) return `unknown flags ${flags}`;
      const set = names.filter((name, bit) => (flags & (1 << bit)) !== 0);
      return `${description.length}:${type}:[${set}]`;
    };
    const initialized = new Event('init', { bubbles: true, cancelable: true, composed: true });
    const stopped = new Event('stopped');
    stopped.stopImmediatePropagation();
    // preventDefault() sets the flag whether or not the event is cancelable.
    stopped.preventDefault();
    stopped.cancelBubble = true;
    return [
      describe(new Event('plain')),
      describe(initialized),
      describe(stopped),
      describe(ops.createTrustedEvent('trusted')),
      describe(new MessageEvent('message')),
      describe(Object.create(new Event('x'))),
      describe({ type: 'x' }),
      describe(new EventTarget()),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "2:plain:[]\n"
          "2:init:[bubbles,cancelable,composed]\n"
          "2:stopped:[stopped,canceled,propagationStopped]\n"
          "2:trusted:[trusted]\n"
          "2:message:[]\n"
          "undefined\n"
          "undefined\n"
          "undefined",
      result);
}

KJ_TEST("getNativeConstructors op gives the C++ classes by name") {
  auto result = runWithOps("events"_kj, R"js(
    const constructors = ops.getNativeConstructors();
    const { getPrototypeOf } = Object;
    return [
      String(getPrototypeOf(constructors)),
      Object.keys(constructors).join(),
      constructors.EventTarget === EventTarget,
      constructors.Event === Event,
      constructors.AbortSignal === AbortSignal,
      constructors.WebSocket === WebSocket,
      getPrototypeOf(constructors.ExtendableEvent.prototype) === Event.prototype,
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "null\n"
          "EventTarget,AbortSignal,WebSocket,Performance,Event,ExtendableEvent\n"
          "true\n"
          "true\n"
          "true\n"
          "true\n"
          "true",
      result);
}

}  // namespace
}  // namespace workerd
