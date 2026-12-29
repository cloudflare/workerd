// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/global-scope.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/io/worker.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/function.h>
#include <kj/test.h>

namespace workerd {
namespace {

// Calls runtime-class's removeToStringTagUnlessFlagged() on `proto`, returning the message of the
// error it throws, if any. The function calls nativeOps('bootstrap').getCompatFlags() each time it
// runs. Loading the module, if nothing has yet, reads no flags.
kj::Maybe<kj::String> tryRemoveToStringTag(jsg::Lock& js, jsg::JsObject proto) {
  auto exports =
      KJ_ASSERT_NONNULL(requireBootstrapExport(js, "runtime-class").tryCast<jsg::JsObject>());
  auto fn = KJ_ASSERT_NONNULL(
      exports.get(js, "removeToStringTagUnlessFlagged").tryCast<jsg::JsFunction>());
  kj::Maybe<kj::String> message;
  js.tryCatch([&]() { std::ignore = fn.call(js, js.undefined(), proto); },
      [&](jsg::Value exception) { message = jsg::JsValue(exception.getHandle(js)).toString(js); });
  return message;
}

// Runs `fn` on a context of the test's own, under the isolate lock and within the context's scope,
// so that the test can run the two phases of its bootstrap one at a time. `fn` takes the lock and
// the flags of the fixture's Worker.
void withOwnContext(
    TestFixture& fixture, kj::FunctionParam<void(jsg::Lock&, CompatibilityFlags::Reader)> fn) {
  fixture.enterWorkerLockSynchronously([&](Worker::Lock& lock) {
    auto& js = jsg::Lock::from(lock.getIsolate());
    auto& api = lock.getWorker().getIsolate().getApi();
    js.withinHandleScope([&] {
      auto context = api.newContext(js);
      auto v8Context = context.getHandle(js);
      KJ_DEFER(cleanupPerIsolateBootstrap(js, v8Context));
      JSG_WITHIN_CONTEXT_SCOPE(
          js, v8Context, [&](jsg::Lock& js) { fn(js, api.getFeatureFlags()); });
    });
  });
}

KJ_TEST("nativeOps('bootstrap').getCompatFlags() throws until the post-snapshot phase starts") {
  TestFixture fixture;
  withOwnContext(fixture, [](jsg::Lock& js, CompatibilityFlags::Reader flags) {
    runPerIsolateBootstrap(js);
    auto proto = js.obj();
    proto.set(js, js.symbolToStringTag(), js.str("Tagged"_kj));

    auto message = KJ_ASSERT_NONNULL(tryRemoveToStringTag(js, proto),
        "nativeOps('bootstrap').getCompatFlags() should throw in the main phase");
    KJ_EXPECT(message.contains("cannot be called in the main phase"), message);
    KJ_EXPECT(proto.has(js, js.symbolToStringTag()));

    // The fixture leaves set_tostring_tag off, so once the flags can be read, the tag goes.
    runPostSnapshotBootstrap(js, flags);
    KJ_EXPECT(tryRemoveToStringTag(js, proto) == kj::none);
    KJ_EXPECT(!proto.has(js, js.symbolToStringTag()));
  });
}

KJ_TEST("nativeOps('globals').getGlobalNestedTypes() throws until the post-snapshot phase starts") {
  TestFixture fixture;
  withOwnContext(fixture, [](jsg::Lock& js, CompatibilityFlags::Reader flags) {
    runPerIsolateBootstrap(js);

    // runtime-primordials calls getGlobalNestedTypes() as it loads, and main-post loads it.
    kj::Maybe<kj::String> message;
    js.tryCatch([&]() {
      std::ignore = requireBootstrapExport(js, "runtime-primordials");
    }, [&](jsg::Value exception) { message = jsg::JsValue(exception.getHandle(js)).toString(js); });
    auto& text = KJ_ASSERT_NONNULL(
        message, "nativeOps('globals').getGlobalNestedTypes() should throw in the main phase");
    KJ_EXPECT(text.contains("getGlobalNestedTypes() cannot be called in the main phase"), text);

    // The failed load left nothing behind that would stop main-post from loading the module.
    runPostSnapshotBootstrap(js, flags);
    KJ_EXPECT(tryGetBootstrapExport(js, "runtime-primordials") != kj::none);
  });
}

KJ_TEST("jsg-sequence and webstreams/view-extent load in the main phase") {
  // Neither reads the flags as it loads, nor requires a module that does, such as
  // webstreams/compat, so a module of the main phase can require them.
  TestFixture fixture;
  withOwnContext(fixture, [](jsg::Lock& js, CompatibilityFlags::Reader) {
    runPerIsolateBootstrap(js);
    for (auto specifier: {"jsg-sequence"_kj, "webstreams/view-extent"_kj}) {
      js.tryCatch([&]() { std::ignore = requireBootstrapExport(js, specifier); },
          [&](jsg::Value exception) {
        KJ_FAIL_EXPECT(specifier, jsg::JsValue(exception.getHandle(js)).toString(js));
      });
    }
  });
}

KJ_TEST("main-post installs every class of GlobalNestedTypes") {
  // With these flags and no autogates, main-post installs the C++ class of every name
  // GlobalNestedTypes has, and no TypeScript class replaces one. A class that main-post never
  // installs, or one whose flag main-post misspells, fails this. Set here any flag that a new
  // class of GlobalNestedTypes is installed under.
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setWebFileSystem(true);
  flags.setEnableGlobalPerformanceClasses(true);
  flags.setStreamsJavaScriptControllers(true);
  flags.setGlobalNavigator(true);

  TestFixture fixture({.featureFlags = flags.asReader(), .ignoreAllAutogatesEnv = true});
  withOwnContext(fixture, [](jsg::Lock& js, CompatibilityFlags::Reader flags) {
    runPerIsolateBootstrap(js);
    runPostSnapshotBootstrap(js, flags);

    // Each class is a property of GlobalNestedTypes' prototype, as JSG_NESTED_TYPE defines it.
    auto nestedTypes = js.getPrototypeFor<api::GlobalNestedTypes>();
    auto names = nestedTypes.getPropertyNames(js, jsg::KeyCollectionFilter::OWN_ONLY,
        jsg::PropertyFilter::SKIP_SYMBOLS, jsg::IndexFilter::SKIP_INDICES);
    auto global = js.global();
    kj::Vector<kj::String> missing;
    for (auto i: kj::zeroTo(names.size())) {
      auto name = names.get(js, i).toString(js);
      if (name != "constructor"_kj &&
          !global.get(js, name).strictEquals(nestedTypes.get(js, name))) {
        missing.add(kj::mv(name));
      }
    }
    KJ_EXPECT(names.size() > 1);
    KJ_EXPECT(missing.size() == 0, "main-post does not install these classes of GlobalNestedTypes",
        kj::strArray(missing, ", "));
  });
}

KJ_TEST("LazyDataPropertyGetter reads own exports and ignores prototype getters") {
  TestFixture fixture;
  withOwnContext(fixture, [](jsg::Lock& js, CompatibilityFlags::Reader flags) {
    runPerIsolateBootstrap(js);
    runPostSnapshotBootstrap(js, flags);

    // `globalThis.crypto` is a lazy data property backed by an own getter on `native-globals`.
    auto cryptoVal = js.global().get(js, "crypto"_kj);
    KJ_EXPECT(cryptoVal.isObject());

    // Delete `performance` from `native-globals` so it is missing as an own export, and install an
    // inherited getter on `Object.prototype.performance`. Reading `globalThis.performance` (still
    // lazy) must return undefined without invoking the inherited getter.
    auto nativeGlobals =
        KJ_ASSERT_NONNULL(requireBootstrapExport(js, "native-globals"_kj).tryCast<jsg::JsObject>());
    nativeGlobals.delete_(js, "performance"_kj);

    auto script = jsg::check(v8::Script::Compile(js.v8Context(), js.str(R"js(
      (() => {
        let inheritedRan = false;
        Object.defineProperty(Object.prototype, 'performance', {
          configurable: true,
          get() {
            inheritedRan = true;
            return this;
          },
        });
        try {
          const val = globalThis.performance;
          return val === undefined && !inheritedRan;
        } finally {
          delete Object.prototype.performance;
        }
      })()
    )js"_kj)));
    KJ_EXPECT(jsg::JsValue(jsg::check(script->Run(js.v8Context()))).isTruthy(js));
  });
}

KJ_TEST("main-post installs fuzzilli() only in fuzzilli builds, under the experimental flag") {
#ifdef WORKERD_FUZZILLI
  constexpr bool IS_FUZZILLI_BUILD = true;
#else
  constexpr bool IS_FUZZILLI_BUILD = false;
#endif

  for (bool experimental: {false, true}) {
    capnp::MallocMessageBuilder message;
    auto flags = message.initRoot<CompatibilityFlags>();
    flags.setWorkerdExperimental(experimental);

    TestFixture fixture({.featureFlags = flags.asReader()});
    withOwnContext(fixture, [&](jsg::Lock& js, CompatibilityFlags::Reader flags) {
      runPerIsolateBootstrap(js);
      runPostSnapshotBootstrap(js, flags);
      KJ_EXPECT(js.global().has(js, "fuzzilli"_kj) == (IS_FUZZILLI_BUILD && experimental));
    });
  }
}

}  // namespace
}  // namespace workerd
