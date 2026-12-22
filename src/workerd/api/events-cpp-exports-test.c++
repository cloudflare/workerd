// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The table that events/cpp_exports.ts gives C++ under the TS_EVENT_TARGET autogate, called as
// C++ calls it. The parity suites in src/tests/events/ test the TypeScript classes' public
// surface.

#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/test.h>

namespace workerd {
namespace {

// What `fn()` throws, as a string, with the long Illegal invocation message shortened.
constexpr kj::StringPtr ERROR_OF = R"js(
  const errorOf = (fn) => {
    try {
      fn();
      return 'no error';
    } catch (e) {
      const message = String(e);
      return message.startsWith('TypeError: Illegal invocation') ? 'Illegal invocation' : message;
    }
  };
)js"_kj;

// Runs `body` as the body of a function of `table`, the exports of events/cpp_exports, after
// ERROR_OF, with the autogate on and getters on prototypes. Returns the function's result as a
// string.
kj::String runWithTable(kj::StringPtr body) {
  // The fixture copies the flags as it is constructed.
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setJsgPropertyOnPrototypeTemplate(true);
  TestFixture fixture({
    .featureFlags = flags.asReader(),
    .autogateKeys = kj::arr(util::AutogateKey::TS_EVENT_TARGET),
  });

  kj::String result;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto table = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "events/cpp_exports"_kj));
    auto code = kj::str("((table) => {", ERROR_OF, body, "})");
    auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, code, "cpp-exports-test.js"_kj)
                                    .runAndReturn(js)
                                    .tryCast<jsg::JsFunction>());
    result = fn.call(js, js.undefined(), table).toString(js);
  });
  return result;
}

KJ_TEST("The table is frozen, inherits nothing, and checks its arguments") {
  auto result = runWithTable(R"js(
    const prototype = Object.getPrototypeOf(table);
    return [
      `${Reflect.ownKeys(prototype).length} ${Object.getPrototypeOf(prototype)}`,
      Object.isFrozen(table),
      Object.keys(table).join(),
      errorOf(() => table.listenerCount(new EventTarget(), 'x', 1)),
      errorOf(() => table.getEventHandlerAttribute(new EventTarget(), {})),
      errorOf(() => table.setEventHandlerAttribute(new EventTarget(), undefined, null)),
      errorOf(() => table.createTrustedEvent(1)),
      errorOf(() => table.createCloseEvent('1000', '', true)),
      errorOf(() => table.createErrorEvent('m', 'f', '1', 2, undefined)),
      errorOf(() => table.createPromiseRejectionEvent('error', Promise.resolve(), 1)),
      errorOf(() => table.createPromiseRejectionEvent('unhandledrejection', {}, 1)),
      errorOf(() => table.forcePreventDefault({})),
      errorOf(() => table.stopImmediatePropagation(new EventTarget())),
      errorOf(() => table.dispatch(new EventTarget(), {}, true)),
      // The target is checked first, as a member checks its receiver.
      errorOf(() => table.dispatch(1, {}, true)),
      errorOf(() => table.listenerTypes({})),
      // An object that inherits from a target is not one.
      errorOf(() => table.listenerCount(Object.create(new EventTarget()), 'x')),
    ].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "0 null\n"
          "true\n"
          "dispatch,listenerCount,listenerTypes,removeAllListeners,getEventHandlerAttribute,"
          "setEventHandlerAttribute,enableWarningOnSpecialEvents,createTrustedEvent,"
          "createMessageEvent,createCloseEvent,createErrorEvent,createPromiseRejectionEvent,"
          "forcePreventDefault,stopImmediatePropagation\n"
          "TypeError: listenerCount() expects a string event type\n"
          "TypeError: getEventHandlerAttribute() expects a string event type\n"
          "TypeError: setEventHandlerAttribute() expects a string event type\n"
          "TypeError: createTrustedEvent() expects a string event type\n"
          "TypeError: createCloseEvent() expects a number, a string and a boolean\n"
          "TypeError: createErrorEvent() expects two strings and two numbers\n"
          "TypeError: createPromiseRejectionEvent() expects a rejection event type and a promise\n"
          "TypeError: createPromiseRejectionEvent() expects a rejection event type and a promise\n"
          "TypeError: forcePreventDefault() expects an Event\n"
          "TypeError: stopImmediatePropagation() expects an Event\n"
          "TypeError: Failed to execute 'dispatchEvent' on 'EventTarget': parameter 1 is not of "
          "type 'Event'.\n"
          "Illegal invocation\n"
          "Illegal invocation\n"
          "Illegal invocation",
      result);
}

KJ_TEST("dispatch() reports listener exceptions, or lets the first one propagate") {
  auto result = runWithTable(R"js(
    const target = new EventTarget();
    let log = [];
    target.addEventListener('x', () => { log.push('a'); throw 'first'; });
    target.addEventListener('x', () => { log.push('b'); throw 'second'; });
    target.addEventListener('x', () => { log.push('c'); });

    // Reported: every listener runs, and the outcome, a null-prototype record, carries the first
    // exception.
    const outcome = table.dispatch(target, new Event('x'), true);
    const reported = [
      log.join(''), outcome instanceof Object, outcome.result, outcome.exception,
    ].join();

    log = [];
    const propagated = errorOf(() => table.dispatch(target, new Event('x'), false));

    // Where no listener throws, the result is dispatch's result, either way.
    const quiet = new EventTarget();
    quiet.addEventListener('x', (e) => { if (e.cancelable) e.preventDefault(); });
    const results = [
      table.dispatch(quiet, new Event('x', { cancelable: true }), true),
      table.dispatch(quiet, new Event('x'), false),
    ];
    return [reported, `${log.join('')},${propagated}`, results.join()].join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "abc,false,true,first\n"
          "a,first\n"
          "false,true",
      result);
}

KJ_TEST("createTrustedEvent() makes a trusted Event that neither bubbles nor is cancelable") {
  auto result = runWithTable(R"js(
    const event = table.createTrustedEvent('ping');
    return [
      Object.getPrototypeOf(event) === Event.prototype,
      event.type,
      event.isTrusted,
      event.bubbles,
      event.cancelable,
      event.composed,
      errorOf(() => structuredClone(event)).split(':')[0],
    ].join();
  )js"_kj);
  KJ_EXPECT(result == "true,ping,true,false,false,false,DataCloneError", result);
}

KJ_TEST("createMessageEvent() makes a trusted 'message' MessageEvent") {
  auto result = runWithTable(R"js(
    const data = new ArrayBuffer(2);
    const event = table.createMessageEvent(data);
    return [
      Object.getPrototypeOf(event) === MessageEvent.prototype,
      event.type,
      event.isTrusted,
      event.bubbles,
      event.cancelable,
      event.data === data,
      event.origin,
      JSON.stringify(event.lastEventId),
      event.source,
      event.ports.length,
      Reflect.ownKeys(event).slice(0, 5).join(' '),
    ].join();
  )js"_kj);
  KJ_EXPECT(
      result == "true,message,true,false,false,true,,\"\",,0,ports source lastEventId origin data",
      result);
}

KJ_TEST("createCloseEvent() makes a trusted 'close' CloseEvent") {
  auto result = runWithTable(R"js(
    const event = table.createCloseEvent(1006, 'gone', false);
    return [
      Object.getPrototypeOf(event) === CloseEvent.prototype,
      event.type,
      event.isTrusted,
      event.bubbles,
      event.cancelable,
      event.code,
      event.reason,
      event.wasClean,
    ].join();
  )js"_kj);
  KJ_EXPECT(result == "true,close,true,false,false,1006,gone,false", result);
}

KJ_TEST("createErrorEvent() makes a trusted 'error' ErrorEvent") {
  auto result = runWithTable(R"js(
    const error = new Error('boom');
    const event = table.createErrorEvent('Uncaught Error: boom', 'worker.js', 3, 7, error);
    return [
      Object.getPrototypeOf(event) === ErrorEvent.prototype,
      event.type,
      event.isTrusted,
      event.bubbles,
      event.cancelable,
      event.message,
      event.filename,
      event.lineno,
      event.colno,
      event.error === error,
      table.createErrorEvent('', '', 0, 0, undefined).error,
    ].join();
  )js"_kj);
  KJ_EXPECT(
      result == "true,error,true,false,false,Uncaught Error: boom,worker.js,3,7,true,", result);
}

KJ_TEST("createPromiseRejectionEvent() makes a trusted PromiseRejectionEvent") {
  auto result = runWithTable(R"js(
    const promise = Promise.resolve();
    const event = table.createPromiseRejectionEvent('rejectionhandled', promise, 'why');
    return [
      Object.getPrototypeOf(event) === PromiseRejectionEvent.prototype,
      event.type,
      event.isTrusted,
      event.bubbles,
      event.cancelable,
      event.promise === promise,
      event.reason,
      Reflect.ownKeys(event).slice(0, 2).join(' '),
    ].join();
  )js"_kj);
  KJ_EXPECT(result == "true,rejectionhandled,true,false,false,true,why,reason promise", result);
}

KJ_TEST("forcePreventDefault() cancels an event in a passive listener") {
  auto result = runWithTable(R"js(
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', (e) => {
      e.preventDefault();
      log.push(e.defaultPrevented);
      table.forcePreventDefault(e);
      table.stopImmediatePropagation(e);
      log.push(e.defaultPrevented);
    }, { passive: true });
    target.addEventListener('x', () => { log.push('stopped'); });
    const result = target.dispatchEvent(new Event('x', { cancelable: true }));
    return `${log.join()};${result}`;
  )js"_kj);
  KJ_EXPECT(result == "false,true;false", result);
}

KJ_TEST("A managed on<type> attribute keeps its listener's place until it is cleared") {
  auto result = runWithTable(R"js(
    const target = new EventTarget();
    let log = [];
    const dispatch = (on) => {
      log = [];
      const result = on.dispatchEvent(new Event('x', { cancelable: true }));
      return `${log.join()}=${result}`;
    };
    const results = [];

    target.addEventListener('x', () => { log.push('before'); });
    table.setEventHandlerAttribute(target, 'x', function () {
      log.push(`first:${this === globalThis}`);
    });
    target.addEventListener('x', () => { log.push('after'); });
    results.push(dispatch(target));

    // Reassignment keeps the listener's place; returning true cancels.
    table.setEventHandlerAttribute(target, 'x', () => { log.push('second'); return true; });
    results.push(dispatch(target));

    // An object that is not callable is kept but not called, and on<type> is no longer read.
    target.onx = () => { log.push('property'); };
    const value = {};
    table.setEventHandlerAttribute(target, 'x', value);
    results.push(table.getEventHandlerAttribute(target, 'x') === value);
    results.push(dispatch(target));

    // Anything else clears it and removes its listener, and on<type> stays unread.
    table.setEventHandlerAttribute(target, 'x', 1);
    results.push(`${table.getEventHandlerAttribute(target, 'x')}:${table.listenerCount(target, 'x')}`);
    results.push(dispatch(target));

    // Assigned again, its listener goes at the end.
    table.setEventHandlerAttribute(target, 'x', () => { log.push('third'); });
    results.push(dispatch(target));

    // A first assignment of anything but an object leaves on<type> unmanaged.
    const other = new EventTarget();
    table.setEventHandlerAttribute(other, 'x', null);
    other.onx = () => { log.push('property'); };
    results.push(dispatch(other));
    return results.join('\n');
  )js"_kj);
  KJ_EXPECT(result ==
          "before,first:true,after=true\n"
          "before,second,after=false\n"
          "true\n"
          "before,after=true\n"
          "null:2\n"
          "before,after=true\n"
          "before,after,third=true\n"
          "property=true",
      result);
}

KJ_TEST("removeAllListeners() keeps attribute values, and their listeners go at the end anew") {
  auto result = runWithTable(R"js(
    const target = new EventTarget();
    const controller = new AbortController();
    let log = [];
    target.addEventListener('x', () => { log.push('listener'); }, { signal: controller.signal });
    const handler = () => { log.push('attribute'); };
    table.setEventHandlerAttribute(target, 'x', handler);
    table.removeAllListeners(target);
    // The signal's abort algorithm went with its listener.
    controller.abort();

    const after = [
      table.listenerCount(target, 'x'),
      table.listenerTypes(target).length,
      table.getEventHandlerAttribute(target, 'x') === handler,
    ];
    target.dispatchEvent(new Event('x'));
    const none = log.join();

    target.addEventListener('x', () => { log.push('new'); });
    table.setEventHandlerAttribute(target, 'x', handler);
    target.dispatchEvent(new Event('x'));
    return `${after.join()};${none};${log.join()}`;
  )js"_kj);
  KJ_EXPECT(result == "0,0,true;;new,attribute", result);
}

KJ_TEST("listenerCount() adds up its types, and listenerTypes() names those with listeners") {
  auto result = runWithTable(R"js(
    const target = new EventTarget();
    const a = () => {};
    target.addEventListener('x', a);
    target.addEventListener('x', a, true);
    target.addEventListener('y', a);
    target.removeEventListener('y', a);
    target.addEventListener('z', a);
    return [
      table.listenerCount(target, 'x'),
      table.listenerCount(target, 'x', 'z'),
      table.listenerCount(target),
      table.listenerCount(target, 'y'),
      table.listenerTypes(target).join(),
    ].join(';');
  )js"_kj);
  KJ_EXPECT(result == "2;3;0;0;x,z", result);
}

KJ_TEST("An undefined target is the global scope") {
  auto result = runWithTable(R"js(
    const log = [];
    table.setEventHandlerAttribute(undefined, 'custom', function (e) {
      log.push(this === globalThis, e.target === globalThis, e.currentTarget === globalThis);
    });
    const before = [
      table.listenerCount(undefined, 'custom'),
      table.listenerTypes(undefined).join(),
    ];
    const result = table.dispatch(undefined, new Event('custom'), false);
    table.setEventHandlerAttribute(undefined, 'custom', null);

    // An unmanaged on<type> property of the global's is called.
    globalThis.oncustom2 = () => { log.push('property'); };
    table.dispatch(undefined, new Event('custom2'), false);
    delete globalThis.oncustom2;
    return `${before.join()};${log.join()};${result};${table.listenerCount(undefined, 'custom')}`;
  )js"_kj);
  KJ_EXPECT(result == "1,custom;true,true,true,property;true;0", result);
}

KJ_TEST("A C++ target is adopted, and a C++ event with the flags it was given") {
  auto result = runWithTable(R"js(
    const { signal } = new AbortController();
    let log = [];
    table.setEventHandlerAttribute(signal, 'abort', () => { log.push('attribute'); });
    const adopted = [
      table.listenerCount(signal, 'abort'),
      table.listenerTypes(signal).join(),
      table.dispatch(signal, new Event('abort'), true),
      log.join(),
      // An object that inherits from the signal is no target.
      errorOf(() => table.listenerCount(Object.create(signal), 'abort')),
    ];

    const target = new EventTarget();
    target.addEventListener('message', (e) => { log.push(e.data); });
    log = [];
    const event = new MessageEvent('message', { data: 'one' });
    const results = [table.dispatch(target, event, false), table.dispatch(target, event, false)];
    // A stopped event reaches no listener.
    const stopped = new MessageEvent('message', { data: 'two' });
    stopped.stopImmediatePropagation();
    results.push(table.dispatch(target, stopped, false));
    return `${adopted.join()};${log.join()};${results.join()}`;
  )js"_kj);
  KJ_EXPECT(result == "1,abort,true,attribute,Illegal invocation;one,one;true,true,true", result);
}

}  // namespace
}  // namespace workerd
