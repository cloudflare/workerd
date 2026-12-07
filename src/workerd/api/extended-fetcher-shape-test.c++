// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of an ExtendedFetcher (a connection-string binding, which only an embedder creates)
// as JavaScript observes it, next to a plain Fetcher in the same context. tests/
// service-stub-shape-test.js covers the kinds of stub that workerd's config creates, and
// structuredClone(), which an ExtendedFetcher fails as a Fetcher does; this fixture has no
// subrequest channels to serialize.

#include <workerd/api/http.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

constexpr uint CHANNEL = 3;
constexpr uint16_t PORT = 5432;

template <typename T>
jsg::JsValue wrap(jsg::Lock& js, jsg::Ref<T> value) {
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<T>>());
  return jsg::JsValue(handler.wrap(js, kj::mv(value)));
}

// Sets the globals `ext`, an ExtendedFetcher on CHANNEL with PORT, and `plain`, a Fetcher on
// CHANNEL.
void setGlobals(const TestFixture::Environment& env) {
  auto& js = env.js;
  auto global = jsg::JsObject(js.v8Context()->Global());
  global.set(js, "ext"_kj,
      wrap(js, js.alloc<ExtendedFetcher>(CHANNEL, Fetcher::RequiresHostAndProtocol::YES, PORT)));
  global.set(
      js, "plain"_kj, wrap(js, js.alloc<Fetcher>(CHANNEL, Fetcher::RequiresHostAndProtocol::YES)));
}

// `source`'s value, as a string.
kj::String eval(const TestFixture::Environment& env, kj::StringPtr source) {
  return jsg::NonModuleScript::compile(env.js, source, "extended-fetcher-shape-test.js"_kj)
      .runAndReturn(env.js)
      .toString(env.js);
}

// What `source` threw, or "no exception".
kj::String thrownBy(const TestFixture::Environment& env, kj::StringPtr source) {
  return eval(
      env, kj::str("try { ", source, "; 'no exception' } catch (e) { `${e.name}: ${e.message}` }"));
}

#define EXPECT_EVAL(source, expected)                                                              \
  do {                                                                                             \
    auto actual = eval(env, source);                                                               \
    KJ_EXPECT(actual == expected, source, actual);                                                 \
  } while (false)

#define EXPECT_THROWN(source, expected)                                                            \
  do {                                                                                             \
    auto actual = thrownBy(env, source);                                                           \
    KJ_EXPECT(actual == expected, source, actual);                                                 \
  } while (false)

// What does not depend on compat flags.
void checkShape(const TestFixture::Environment& env) {
  setGlobals(env);
  EXPECT_EVAL("typeof ext", "object");
  EXPECT_EVAL(R"(
    const names = [];
    for (let p = Object.getPrototypeOf(ext); p; p = Object.getPrototypeOf(p)) {
      names.push(p.constructor.name);
    }
    names.join()
  )",
      "ExtendedFetcher,Fetcher,Object");
  EXPECT_EVAL(
      "Object.getPrototypeOf(Object.getPrototypeOf(ext)) === Object.getPrototypeOf(plain)", "true");
  // The constructor does not inherit from Fetcher, only the prototype does.
  EXPECT_EVAL("Object.getPrototypeOf(ext.constructor) === Function.prototype", "true");
  EXPECT_EVAL("ext.constructor.prototype === Object.getPrototypeOf(ext)", "true");
  EXPECT_THROWN("new ext.constructor()", "TypeError: Illegal constructor");

  // ExtendedFetcher.prototype adds no methods.
  EXPECT_EVAL(R"(
    Reflect.ownKeys(Object.getPrototypeOf(ext))
        .map((k) => typeof k === 'symbol' ? `@@${k.description}` : k).join()
  )",
      "constructor,@@cloudflare:internal-class,@@kResourceTypeInspect");

  // `port` and `host` are own data properties, in that order.
  EXPECT_EVAL("Reflect.ownKeys(ext).join()", "port,host");
  EXPECT_EVAL("JSON.stringify(Object.getOwnPropertyDescriptor(ext, 'port'))",
      R"({"value":5432,"writable":false,"enumerable":true,"configurable":true})");
  EXPECT_EVAL(R"(
    const d = Object.getOwnPropertyDescriptor(ext, 'host');
    JSON.stringify([d.writable, d.enumerable, d.configurable, typeof d.get, typeof d.value])
  )",
      R"([false,true,true,"undefined","string"])");
  EXPECT_EVAL("/^[0-9a-f]{32}\\.workers\\.alt$/.test(ext.host)", "true");
  EXPECT_EVAL("ext.host === ext.host", "true");
  EXPECT_EVAL("Object.keys(ext).join()", "port,host");
  EXPECT_EVAL("JSON.stringify(ext) === `{\"port\":5432,\"host\":\"${ext.host}\"}`", "true");
  EXPECT_THROWN("ext.port = 1", "no exception");
  EXPECT_EVAL("ext.port", "5432");

  // Methods come from Fetcher.prototype.
  EXPECT_EVAL("ext.fetch === plain.fetch && ext.connect === plain.connect", "true");
  EXPECT_EVAL("Object.prototype.toString.call(ext)", "[object Object]");
  EXPECT_EVAL("ext.then === undefined && !('then' in ext)", "true");
  EXPECT_EVAL("try { ext(); 'no exception' } catch (e) { e.name }", "TypeError");
}

KJ_TEST("ExtendedFetcher shape without compat flags") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    checkShape(env);
    // Without the `rpc` flag, names off the prototype chain are absent.
    EXPECT_EVAL("typeof ext.foo", "undefined");
    EXPECT_EVAL("'foo' in ext", "false");
    EXPECT_EVAL("['get', 'put', 'delete'].every((m) => ext[m] === Object.getPrototypeOf(plain)[m])",
        "true");
    EXPECT_EVAL("[ext.queue, ext.scheduled, ext.getRpcMethodForTestOnly].join()", ",,");
  });
}

KJ_TEST("ExtendedFetcher shape with RPC and the Fetcher method flags") {
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  flags.setServiceBindingExtraHandlers(true);
  flags.setFetcherNoGetPutDelete(true);
  flags.setWorkerdExperimental(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    checkShape(env);
    // Names off the prototype chain are RPC properties.
    EXPECT_EVAL("typeof ext.foo", "function");
    EXPECT_EVAL("ext.foo === ext.foo", "false");
    EXPECT_EVAL("'foo' in ext", "true");
    EXPECT_EVAL("ext.get.constructor === ext.foo.constructor", "true");
    EXPECT_EVAL(R"(
      ['queue', 'scheduled', 'getRpcMethodForTestOnly']
          .every((m) => ext[m] === Object.getPrototypeOf(plain)[m])
    )",
        "true");
  });
}

}  // namespace
}  // namespace workerd::api
