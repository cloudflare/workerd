// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/global-scope.h>
#include <workerd/api/per-isolate-bootstrap-audit.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/io/worker.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd {
namespace {

void runScript(jsg::Lock& js, kj::StringPtr code) {
  auto context = js.v8Context();
  auto script = jsg::check(v8::Script::Compile(context, jsg::v8Str(js.v8Isolate, code)));
  jsg::check(script->Run(context));
}

// Runs `func` in a context of the test's own, which no bootstrap script has run in.
void withFreshContext(kj::Function<void(jsg::Lock&, const Worker::Api&)> func) {
  TestFixture fixture;
  fixture.enterWorkerLockSynchronously([&](Worker::Lock& lock) {
    auto& js = jsg::Lock::from(lock.getIsolate());
    auto& api = lock.getWorker().getIsolate().getApi();
    js.withinHandleScope([&] {
      auto context = api.newContext(js);
      auto v8Context = context.getHandle(js);
      KJ_DEFER(cleanupPerIsolateBootstrap(js, v8Context));
      JSG_WITHIN_CONTEXT_SCOPE(js, v8Context, [&](jsg::Lock& js) { func(js, api); });
    });
  });
}

KJ_TEST("the per-isolate bootstrap leaves the built-ins and the undeclared globals alone") {
  withFreshContext([](jsg::Lock& js, const Worker::Api& api) {
    PerIsolateBootstrapAudit audit(js);
    runPerIsolateBootstrap(js);
    KJ_EXPECT(audit.findChanges(js) == kj::none);

    runPostSnapshotBootstrap(js, api.getFeatureFlags());
    // The fixture leaves the WeakRef globals off, which the post-snapshot phase then deletes,
    // from C++.
    KJ_EXPECT(KJ_ASSERT_NONNULL(audit.findChanges(js)) ==
        "globalThis.FinalizationRegistry: removed\nglobalThis.WeakRef: removed");
  });
}

KJ_TEST("PerIsolateBootstrapAudit finds changes to built-ins and globals") {
  withFreshContext([](jsg::Lock& js, const Worker::Api&) {
    PerIsolateBootstrapAudit audit(js);
    KJ_EXPECT(audit.findChanges(js) == kj::none);

    runScript(js, R"js(
      Array.prototype.added = 1;
      delete Map.prototype.get;
      String.prototype.at = function () {};
      Object.defineProperty(Promise.prototype, 'then', { enumerable: true });
      Object.defineProperty(Set.prototype, 'size', { get() { return 0; } });
      Math[Symbol.for('added')] = 1;
      Object.setPrototypeOf(Uint8Array.prototype, null);
      Object.preventExtensions(JSON);
      Object.getPrototypeOf([][Symbol.iterator]()).next = function () {};
      globalThis.addedGlobal = 1;
      Object.getPrototypeOf(globalThis).addedToScope = 1;
      delete globalThis.Array;
    )js"_kj);

    auto changes = KJ_ASSERT_NONNULL(audit.findChanges(js));
    for (auto expected: {
           "Array.prototype.added: added"_kj,
           "Map.prototype.get: removed"_kj,
           "String.prototype.at: changed"_kj,
           "Promise.prototype.then: changed"_kj,
           "Set.prototype.size: changed"_kj,
           "Math[Symbol(added)]: added"_kj,
           "Uint8Array.prototype: prototype replaced"_kj,
           "JSON: made non-extensible"_kj,
           "%ArrayIteratorPrototype%.next: changed"_kj,
           "globalThis.addedGlobal: added"_kj,
           "globalThis.__proto__.addedToScope: added"_kj,
           "globalThis.Array: removed"_kj,
         }) {
      KJ_EXPECT(changes.contains(expected), expected, changes);
    }

    auto builtinChanges = KJ_ASSERT_NONNULL(audit.findBuiltinChanges(js));
    KJ_EXPECT(builtinChanges.contains("Array.prototype.added: added"), builtinChanges);
    KJ_EXPECT(!builtinChanges.contains("globalThis"), builtinChanges);

    auto globalChanges = KJ_ASSERT_NONNULL(audit.findGlobalChanges(js));
    KJ_EXPECT(globalChanges ==
            "globalThis.addedGlobal: added\nglobalThis.Array: removed\n"
            "globalThis.__proto__.addedToScope: added",
        globalChanges);
  });
}

KJ_TEST("PerIsolateBootstrapAudit still works once the built-ins it uses are patched") {
  withFreshContext([](jsg::Lock& js, const Worker::Api&) {
    PerIsolateBootstrapAudit audit(js);
    runScript(js, R"js(
      const fail = () => { throw new Error('patched'); };
      Reflect.ownKeys = Reflect.getOwnPropertyDescriptor = Reflect.getPrototypeOf = fail;
      Object.is = Set.prototype.has = Array.prototype.join = fail;
      Function.prototype.call = fail;
    )js"_kj);
    auto changes = KJ_ASSERT_NONNULL(audit.findChanges(js));
    KJ_EXPECT(changes.contains("Reflect.ownKeys: changed"), changes);
    KJ_EXPECT(changes.contains("Function.prototype.call: changed"), changes);
  });
}

KJ_TEST("PerIsolateBootstrapAudit does not read a property V8 instantiates on first read") {
  withFreshContext([](jsg::Lock& js, const Worker::Api&) {
    // Reading the descriptor of Date.prototype.toTemporalInstant builds Temporal. The context has
    // the property only with the temporal flag, so the test defines it otherwise.
    runScript(js, R"js(
      if (!Object.hasOwn(Date.prototype, 'toTemporalInstant')) {
        Object.defineProperty(Date.prototype, 'toTemporalInstant', {
          value() {}, writable: true, configurable: true,
        });
      }
      globalThis.lazyReads = 0;
      const getOwnPropertyDescriptor = Reflect.getOwnPropertyDescriptor;
      Reflect.getOwnPropertyDescriptor = function (object, key) {
        if (object === Date.prototype && key === 'toTemporalInstant') globalThis.lazyReads++;
        return getOwnPropertyDescriptor(object, key);
      };
    )js"_kj);
    PerIsolateBootstrapAudit audit(js);
    KJ_EXPECT(audit.findBuiltinChanges(js) == kj::none);
    KJ_EXPECT(js.global().get(js, "lazyReads"_kj).toString(js) == "0");

    // Its presence is still compared.
    runScript(js, "delete Date.prototype.toTemporalInstant;"_kj);
    KJ_EXPECT(KJ_ASSERT_NONNULL(audit.findBuiltinChanges(js)) ==
        "Date.prototype.toTemporalInstant: removed");
  });
}

}  // namespace
}  // namespace workerd
