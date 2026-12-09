// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "util.h"

#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd::api::node {
namespace {

// getOwnNonIndexProperties() forwards its filter to v8::Object::GetPropertyNames. V8's internal
// PropertyFilter has bits beyond the public set (notably PRIVATE_NAMES_ONLY == 32), which collect
// an object's private-name symbols (#fields). Those must stay unobservable, so an out-of-range
// filter must be rejected rather than forwarded.
KJ_TEST("getOwnNonIndexProperties rejects out-of-range property filters") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // An object carrying a JS private name.
    auto script =
        jsg::check(v8::Script::Compile(js.v8Context(), js.str("new (class { #secret = 1; })"_kj)));
    auto obj = jsg::JsObject(jsg::check(script->Run(js.v8Context())).As<v8::Object>());

    auto util = js.alloc<UtilModule>();

    // 32 == V8-internal PRIVATE_NAMES_ONLY. Must be rejected, not forwarded.
    KJ_EXPECT_THROW_MESSAGE("Invalid property filter", util->getOwnNonIndexProperties(js, obj, 32));

    // A valid filter still works, and never surfaces the private name.
    auto keys = util->getOwnNonIndexProperties(js, obj, jsg::PropertyFilter::ALL_PROPERTIES);
    KJ_EXPECT(keys.size() == 0);

    return kj::READY_NOW;
  });
}

}  // namespace
}  // namespace workerd::api::node
