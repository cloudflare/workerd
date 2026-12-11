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

}  // namespace
}  // namespace workerd
