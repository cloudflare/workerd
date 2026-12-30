// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "abort-bootstrap.h"
#include "abort-signal-handle.h"
#include "basics.h"
#include "js-event-target.h"
#include "scheduler.h"
#include "util.h"

#include <workerd/io/promise-wrapper.h>
#include <workerd/jsg/jsg-test.h>
#include <workerd/jsg/jsg.h>

namespace workerd::api {
namespace {

jsg::V8System v8System({"--expose-gc"_kj});

struct BasicsContext: public jsg::Object, public jsg::ContextGlobal {

  bool testAbortAlgorithmsRun(jsg::Lock& js) {
    auto signal = js.alloc<api::AbortSignal>();

    kj::Vector<int> order;
    auto reg1 = signal->addAbortAlgorithm(js, [&order](jsg::Lock&) { order.add(1); });
    auto reg2 = signal->addAbortAlgorithm(js, [&order](jsg::Lock&) { order.add(2); });
    auto reg3 = signal->addAbortAlgorithm(js, [&order](jsg::Lock&) { order.add(3); });

    // Dropping a registration unregisters its algorithm.
    reg2 = kj::Own<void>();

    // A synthetic dispatch of an 'abort' event does not run abort algorithms; only a real
    // abort does. The event is untrusted, as one that user code creates, which no JsEvent
    // factory makes.
    api::JsEventTarget::from(js, *signal)
        .dispatch(
            // NOLINTNEXTLINE(workerd-legacy-event-dispatch): see above.
            js, js.alloc<api::Event>(kj::str("abort")));
    KJ_ASSERT(order.empty());

    signal->triggerAbort(js, kj::none);
    KJ_ASSERT(order.size() == 2);
    KJ_ASSERT(order[0] == 1);
    KJ_ASSERT(order[1] == 3);
    KJ_ASSERT(signal->getAborted(js));

    // Algorithms are emptied by the abort; a second trigger is a no-op.
    signal->triggerAbort(js, kj::none);
    KJ_ASSERT(order.size() == 2);
    return true;
  }

  bool testAbortAlgorithmHandleAfterSignalGone(jsg::Lock& js) {
    // A registration handle may safely outlive its signal: dropping it afterward is a no-op.
    kj::Own<void> reg;
    {
      auto signal = js.alloc<api::AbortSignal>();
      reg = signal->addAbortAlgorithm(js, [](jsg::Lock&) {});
    }
    js.v8Isolate->RequestGarbageCollectionForTesting(v8::Isolate::kFullGarbageCollection);
    reg = kj::Own<void>();
    return true;
  }

  bool testAbortAlgorithmAddedWhileAborted(jsg::Lock& js) {
    // Callers are expected to check getAborted() first; an algorithm registered against an
    // already-aborted signal never runs (a real abort happens at most once).
    auto signal = js.alloc<api::AbortSignal>();
    signal->triggerAbort(js, kj::none);

    bool called = false;
    auto reg = signal->addAbortAlgorithm(js, [&called](jsg::Lock&) { called = true; });
    signal->triggerAbort(js, kj::none);
    KJ_ASSERT(!called);
    return true;
  }

  jsg::Ref<api::AbortSignal> newSignal(jsg::Lock& js) {
    return js.alloc<api::AbortSignal>();
  }

  void abortSignal(jsg::Lock& js, jsg::Ref<api::AbortSignal> signal) {
    signal->triggerAbort(js, kj::none);
  }

  jsg::Ref<api::AbortSignal> newNeverAbortingSignal(jsg::Lock& js) {
    return js.alloc<api::AbortSignal>(kj::none, kj::none, api::AbortSignal::Flag::NEVER_ABORTS);
  }

  void signalAbort(jsg::Lock& js, jsg::JsValue signal, jsg::JsValue reason) {
    signalAbortForBootstrap(js, signal, reason);
  }

  jsg::JsValue addAbortAlgorithm(jsg::Lock& js, jsg::JsValue signal, jsg::JsValue algorithm) {
    return addAbortAlgorithmForBootstrap(js, signal, algorithm);
  }

  double abortAlgorithmEntries(jsg::Ref<api::AbortSignal> signal) {
    return signal->getAbortAlgorithmEntryCountForTest();
  }

  JSG_RESOURCE_TYPE(BasicsContext) {
    JSG_METHOD(testAbortAlgorithmsRun);
    JSG_METHOD(testAbortAlgorithmHandleAfterSignalGone);
    JSG_METHOD(testAbortAlgorithmAddedWhileAborted);
    JSG_METHOD(newSignal);
    JSG_METHOD(abortSignal);
    JSG_METHOD(addAbortAlgorithm);
    JSG_METHOD(newNeverAbortingSignal);
    JSG_METHOD(signalAbort);
    JSG_METHOD(abortAlgorithmEntries);
  }
};
JSG_DECLARE_ISOLATE_TYPE(BasicsIsolate,
    BasicsContext,
    EW_BASICS_ISOLATE_TYPES,
    jsg::TypeWrapperExtension<PromiseWrapper>);

KJ_TEST("AbortSignal abort algorithms run in order, once, and only for real aborts") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  e.expectEval("testAbortAlgorithmsRun()", "boolean", "true");
}

KJ_TEST("AbortSignal abort algorithm handles are safe after the signal is gone") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  e.expectEval("testAbortAlgorithmHandleAfterSignalGone()", "boolean", "true");
}

KJ_TEST("AbortSignal abort algorithms registered after abort never run") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  e.expectEval("testAbortAlgorithmAddedWhileAborted()", "boolean", "true");
}

KJ_TEST("Bootstrap abort algorithms run on abort unless removed") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  e.expectEval("const s = newSignal(); const calls = [];"
               "addAbortAlgorithm(s, () => calls.push(1));"
               "const h = addAbortAlgorithm(s, () => calls.push(2));"
               "h.remove(); h.remove();"
               "addAbortAlgorithm(s, () => calls.push(3));"
               "abortSignal(s);"
               "calls.join(',')",
      "string", "1,3");
}

KJ_TEST("Bootstrap abort algorithms reject bad arguments") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  e.expectEval("addAbortAlgorithm({}, () => {})", "throws",
      "TypeError: addAbortAlgorithm() expects an AbortSignal");
  e.expectEval("addAbortAlgorithm(newSignal(), {})", "throws",
      "TypeError: addAbortAlgorithm() expects a function");
}

KJ_TEST("Bootstrap signalAbort keeps the reason it is given") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  e.expectEval("const s = newSignal(); let calls = 0;"
               "addAbortAlgorithm(s, () => calls++);"
               "signalAbort(s, undefined);"
               "signalAbort(s, 'second');"
               "[s.aborted, s.reason === undefined, calls].join(' ')",
      "string", "true true 1");
  e.expectEval("const s = newSignal(); signalAbort(s, 'why'); s.reason", "string", "why");
}

KJ_TEST("Bootstrap signalAbort rejects bad arguments") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  e.expectEval(
      "signalAbort({}, undefined)", "throws", "TypeError: signalAbort() expects an AbortSignal");
  e.expectEval("signalAbort(newNeverAbortingSignal(), undefined)", "throws",
      "TypeError: signalAbort() expects a signal that can abort");
}

// A handle the GC collects drops its registration inside GC finalization. Returns the signal's
// entry count before the GC, after it, and after one more registration, then the algorithms that
// ran on abort.
constexpr auto REGISTRATION_DROPPED_IN_GC = R"(
  const s = newSignal();
  const calls = [];
  (() => { addAbortAlgorithm(s, () => calls.push(1)); })();
  const kept = addAbortAlgorithm(s, () => calls.push(2));
  const before = abortAlgorithmEntries(s);
  gc();
  const afterGc = abortAlgorithmEntries(s);
  const kept2 = addAbortAlgorithm(s, () => calls.push(3));
  const afterAdd = abortAlgorithmEntries(s);
  abortSignal(s);
  [before, afterGc, afterAdd, calls.join('+')].join(',')
)"_kj;

KJ_TEST("an abort algorithm registration dropped in GC only marks its entry") {
  jsg::test::Evaluator<BasicsContext, BasicsIsolate, CompatibilityFlags::Reader> e(v8System);
  // The GC leaves the entry in place; the next registration sweeps it, and it never runs.
  e.expectEval(REGISTRATION_DROPPED_IN_GC, "string", "2,2,2,2+3");
  // Aborting right after the GC, with no registration to sweep the entry, still skips it.
  e.expectEval("const s = newSignal(); const calls = [];"
               "(() => { addAbortAlgorithm(s, () => calls.push(1)); })();"
               "const kept = addAbortAlgorithm(s, () => calls.push(2));"
               "gc();"
               "const entries = abortAlgorithmEntries(s);"
               "abortSignal(s);"
               "[entries, calls.join('+')].join(',')",
      "string", "2,2");
  // Removal from JavaScript releases the entry at once: an entry no GC has traced yet holds strong
  // handles, so leaving it for a later sweep would keep what it captured alive.
  e.expectEval("const s = newSignal();"
               "addAbortAlgorithm(s, () => s);"
               "const h = addAbortAlgorithm(s, () => s);"
               "h.remove();"
               "abortAlgorithmEntries(s)",
      "number", "1");
  // Removal from JavaScript works as before.
  e.expectEval("const s = newSignal(); const calls = [];"
               "addAbortAlgorithm(s, () => calls.push(1));"
               "const h = addAbortAlgorithm(s, () => calls.push(2));"
               "h.remove(); h.remove();"
               "addAbortAlgorithm(s, () => calls.push(3));"
               "abortSignal(s);"
               "calls.join(',')",
      "string", "1,3");
}

}  // namespace
}  // namespace workerd::api
