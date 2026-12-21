// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "util.h"

#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd::api::node {
namespace {

jsg::JsArray evalArray(jsg::Lock& js, kj::StringPtr expr) {
  auto script = jsg::check(v8::Script::Compile(js.v8Context(), js.str(expr)));
  auto value = jsg::JsValue(jsg::check(script->Run(js.v8Context())));
  return KJ_ASSERT_NONNULL(value.tryCast<jsg::JsArray>());
}

KJ_TEST("serializeMimeType and serializeMimeParams serialize valid parameter arrays") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto util = js.alloc<UtilModule>();

    auto empty = evalArray(js, "[]"_kj);
    KJ_EXPECT(
        util->serializeMimeType(js, js.str("text"_kj), js.str("plain"_kj), empty).toString(js) ==
        "text/plain"_kj);
    KJ_EXPECT(util->serializeMimeParams(js, empty).toString(js) == ""_kj);

    auto params =
        evalArray(js, "Object.setPrototypeOf(['charset', 'utf-8', 'format', 'a b'], null)"_kj);
    KJ_EXPECT(
        util->serializeMimeType(js, js.str("text"_kj), js.str("plain"_kj), params).toString(js) ==
        "text/plain;charset=utf-8;format=\"a b\""_kj);
    KJ_EXPECT(
        util->serializeMimeParams(js, params).toString(js) == "charset=utf-8;format=\"a b\""_kj);

    return kj::READY_NOW;
  });
}

KJ_TEST("serializeMimeType and serializeMimeParams reject malformed, sparse, and huge arrays") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto util = js.alloc<UtilModule>();
    auto type = js.str("text"_kj);
    auto subtype = js.str("plain"_kj);

    auto odd = evalArray(js, "['charset']"_kj);
    KJ_EXPECT_THROW_MESSAGE(
        "name and a value for each parameter", util->serializeMimeType(js, type, subtype, odd));
    KJ_EXPECT_THROW_MESSAGE(
        "name and a value for each parameter", util->serializeMimeParams(js, odd));

    auto nonString = evalArray(js, "['charset', 1]"_kj);
    KJ_EXPECT_THROW_MESSAGE(
        "must hold only strings", util->serializeMimeType(js, type, subtype, nonString));
    KJ_EXPECT_THROW_MESSAGE("must hold only strings", util->serializeMimeParams(js, nonString));

    // A sparse array with a ~4B length must fail immediately at index 0 without pre-allocating.
    auto hugeSparse = evalArray(js, "new Array(0xfffffffe)"_kj);
    KJ_EXPECT_THROW_MESSAGE(
        "must not contain holes", util->serializeMimeType(js, type, subtype, hugeSparse));
    KJ_EXPECT_THROW_MESSAGE("must not contain holes", util->serializeMimeParams(js, hugeSparse));

    // A Proxy prototype on a sparse array must not satisfy missing elements or be invoked.
    auto proxySparse = evalArray(js, R"js(
      (() => {
        globalThis.__proxyHits = 0;
        const a = new Array(0xfffffffe);
        Object.setPrototypeOf(a, new Proxy({}, {
          get() {
            globalThis.__proxyHits++;
            return 'x';
          }
        }));
        return a;
      })()
    )js"_kj);
    KJ_EXPECT_THROW_MESSAGE(
        "must not contain holes", util->serializeMimeType(js, type, subtype, proxySparse));
    KJ_EXPECT_THROW_MESSAGE("must not contain holes", util->serializeMimeParams(js, proxySparse));
    auto hitsScript = jsg::check(v8::Script::Compile(js.v8Context(), js.str("__proxyHits"_kj)));
    auto hits = jsg::check(hitsScript->Run(js.v8Context()));
    KJ_EXPECT(hits->Int32Value(js.v8Context()).FromJust() == 0);

    // A hole after valid elements must also be rejected.
    auto trailingHole = evalArray(js, "['a', 'b', , 'd']"_kj);
    KJ_EXPECT_THROW_MESSAGE(
        "must not contain holes", util->serializeMimeType(js, type, subtype, trailingHole));
    KJ_EXPECT_THROW_MESSAGE("must not contain holes", util->serializeMimeParams(js, trailingHole));

    // An element getter that deletes a later element must be caught as a hole.
    auto mutatingGetter = evalArray(js, R"js(
      (() => {
        const a = ['a', 'b'];
        Object.defineProperty(a, 0, {
          get() {
            delete a[1];
            return 'a';
          },
          configurable: true,
        });
        return a;
      })()
    )js"_kj);
    KJ_EXPECT_THROW_MESSAGE(
        "must not contain holes", util->serializeMimeParams(js, mutatingGetter));

    // Repeated references to a 1 MiB string totaling > v8::String::kMaxLength (~512 MiB) must
    // fail with RangeError before allocating a huge serialization buffer.
    auto oversized = evalArray(js, "new Array(600).fill('a'.repeat(1024 * 1024))"_kj);
    KJ_EXPECT_THROW_MESSAGE("String is too long for a V8 string",
        util->serializeMimeType(js, type, subtype, oversized));
    KJ_EXPECT_THROW_MESSAGE(
        "String is too long for a V8 string", util->serializeMimeParams(js, oversized));

    return kj::READY_NOW;
  });
}

}  // namespace
}  // namespace workerd::api::node
