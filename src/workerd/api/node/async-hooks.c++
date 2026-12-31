// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
#include "async-hooks.h"

#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/util/autogate.h>

namespace workerd::api::node {

namespace {
// If there is a current IoContext, then it is possible/likely that the current
// AsyncContextFrame is storing values that are bound to that IoContext. In
// that case, we protect against entering the frame from a different IoContext.
// To do this we capture the current IoContext's unique id and compare it
// against the current IoContext where the frame is entered.
// Capturing the id (rather than a weak reference) is cheaper and avoids
// keeping any state tied to the IoContext alive after it is destroyed:
// because ids are never reused, a stale id can never match a later context.
kj::Maybe<IoContext::Id> getIoContextId(jsg::Lock& js) {
  if (FeatureFlags::get(js).getBindAsyncLocalStorageSnapshot() && IoContext::hasCurrent()) {
    return IoContext::current().getId();
  }
  return kj::none;
}

void validateIoContext(jsg::Lock&, kj::Maybe<IoContext::Id> maybeIoContextId) {
  static constexpr auto kErrorMessage =
      "Cannot call this AsyncLocalStorage bound function outside of the "
      "request in which it was created."_kj;

  KJ_IF_SOME(originIoContextId, maybeIoContextId) {
    JSG_REQUIRE(originIoContextId.isCurrent(), Error, kErrorMessage);
  }
}

jsg::Function<void()> getValidator(jsg::Lock& js) {
  return [maybeIoContextId = getIoContextId(js)](
             jsg::Lock& js) { validateIoContext(js, maybeIoContextId); };
}

jsg::Function<void()> getValidator(kj::Maybe<IoContext::Id> maybeIoContextId) {
  return [maybeIoContextId](jsg::Lock& js) { validateIoContext(js, maybeIoContextId); };
}

}  // namespace

jsg::Ref<AsyncLocalStorage> AsyncLocalStorage::constructor(
    jsg::Lock& js, jsg::Optional<AsyncLocalStorage::AsyncLocalStorageOptions> options) {
  return js.alloc<AsyncLocalStorage>(kj::mv(options));
}

v8::Local<v8::Value> AsyncLocalStorage::run(jsg::Lock& js,
    v8::Local<v8::Value> store,
    jsg::Function<v8::Local<v8::Value>(jsg::Arguments<jsg::Value>)> callback,
    jsg::Arguments<jsg::Value> args) {
  callback.setReceiver(js.v8Ref<v8::Value>(js.v8Context()->Global()));
  if (!enabled) return callback(js, kj::mv(args));
  jsg::AsyncContextFrame::StorageScope scope(js, key.addRef(), js.v8Ref(store));
  return callback(js, kj::mv(args));
}

void AsyncLocalStorage::enterWith(jsg::Lock& js, v8::Local<v8::Value> store) {
  if (!enabled) return;
  auto frame = jsg::AsyncContextFrame::create(
      js, jsg::AsyncContextFrame::StorageEntry(key.addRef(), js.v8Ref<v8::Value>(store)));
  jsg::AsyncContextFrame::enter(js, *frame);
}

v8::Local<v8::Value> AsyncLocalStorage::exit(jsg::Lock& js,
    jsg::Function<v8::Local<v8::Value>(jsg::Arguments<jsg::Value>)> callback,
    jsg::Arguments<jsg::Value> args) {
  // Node.js defines exit as running "a function synchronously outside of a context".
  // It goes on to say that the store is not accessible within the callback or the
  // asynchronous operations created within the callback. Any getStore() call done
  // within the callback function will always return undefined... except if run() is
  // called which implicitly enables the context again within that scope.
  //
  return run(js, js.undefined(), kj::mv(callback), kj::mv(args));
}

v8::Local<v8::Value> AsyncLocalStorage::getStore(jsg::Lock& js) {
  if (!enabled) return js.undefined();
  KJ_IF_SOME(context, jsg::AsyncContextFrame::current(js)) {
    KJ_IF_SOME(value, context.get(*key)) {
      return value.getHandle(js);
    }
  }
  KJ_IF_SOME(value, defaultValue) {
    return value.getHandle(js);
  }
  return js.undefined();
}

kj::StringPtr AsyncLocalStorage::getName() {
  KJ_IF_SOME(n, name) {
    return n.asPtr();
  }
  return nullptr;
}

v8::Local<v8::Function> AsyncLocalStorage::bind(jsg::Lock& js, v8::Local<v8::Function> fn) {
  KJ_IF_SOME(frame, jsg::AsyncContextFrame::current(js)) {
    return frame.wrap(js, fn, getValidator(js));
  } else {
    // A request can run in the root frame (see IoContext::makeRequestTraceScope()). As
    // AsyncLocalStorage.snapshot() does, tie a function bound there to the request that bound it.
    return jsg::AsyncContextFrame::wrapRoot(js, fn, getValidator(js));
  }
}

v8::Local<v8::Function> AsyncLocalStorage::snapshot(jsg::Lock& js) {
  return jsg::AsyncContextFrame::wrapSnapshot(js, getValidator(js));
}

namespace {
kj::Maybe<jsg::Ref<jsg::AsyncContextFrame>> tryGetFrameRef(jsg::Lock& js) {
  return jsg::AsyncContextFrame::current(js).map(
      [](jsg::AsyncContextFrame& frame) { return frame.addRef(); });
}
}  // namespace

AsyncResource::AsyncResource(jsg::Lock& js): frame(tryGetFrameRef(js)) {
  if (frame != kj::none) {
    originIoContextId = getIoContextId(js);
  }
}

jsg::Ref<AsyncResource> AsyncResource::constructor(
    jsg::Lock& js, jsg::Optional<kj::String> type, jsg::Optional<Options> options) {
  // The type and options are required as part of the Node.js API compatibility
  // but our implementation does not currently make use of them at all. It is OK
  // for us to silently ignore both here.
  return js.alloc<AsyncResource>(js);
}

v8::Local<v8::Function> AsyncResource::staticBind(jsg::Lock& js,
    v8::Local<v8::Function> fn,
    jsg::Optional<kj::String> type,
    jsg::Optional<v8::Local<v8::Value>> thisArg,
    const jsg::TypeHandler<jsg::Ref<AsyncResource>>& handler) {
  return AsyncResource::constructor(js, kj::mv(type).orDefault([] {
    return kj::str("AsyncResource");
  }))->bind(js, fn, thisArg, handler);
}

kj::Maybe<jsg::AsyncContextFrame&> AsyncResource::getFrame() {
  return frame.map([](jsg::Ref<jsg::AsyncContextFrame>& frame) -> jsg::AsyncContextFrame& {
    return *(frame.get());
  });
}

v8::Local<v8::Function> AsyncResource::bind(jsg::Lock& js,
    v8::Local<v8::Function> fn,
    jsg::Optional<v8::Local<v8::Value>> thisArg,
    const jsg::TypeHandler<jsg::Ref<AsyncResource>>& handler) {
  v8::Local<v8::Function> bound;
  KJ_IF_SOME(frame, getFrame()) {
    bound = frame.wrap(js, fn, getValidator(originIoContextId), thisArg);
  } else {
    // The root frame holds no request's state, so the bound function can run in any request.
    bound = jsg::AsyncContextFrame::wrapRoot(js, fn, getValidator(kj::none), thisArg);
  }

  // Per Node.js documentation (https://nodejs.org/dist/latest-v19.x/docs/api/async_context.html#asyncresourcebindfn-thisarg), the returned function "will have an
  // asyncResource property referencing the AsyncResource to which the function
  // is bound".
  js.v8Set(bound, "asyncResource"_kj, handler.wrap(js, JSG_THIS));
  return bound;
}

v8::Local<v8::Value> AsyncResource::runInAsyncScope(jsg::Lock& js,
    jsg::Function<v8::Local<v8::Value>(jsg::Arguments<jsg::Value>)> fn,
    jsg::Optional<v8::Local<v8::Value>> thisArg,
    jsg::Arguments<jsg::Value> args) {
  v8::Local<v8::Value> receiver = js.v8Context()->Global();
  KJ_IF_SOME(arg, thisArg) {
    receiver = arg;
  }
  fn.setReceiver(js.v8Ref<v8::Value>(receiver));
  validateIoContext(js, originIoContextId);
  jsg::AsyncContextFrame::Scope scope(js, getFrame());
  return fn(js, kj::mv(args));
}

kj::Arc<jsg::AsyncContextFrame::StorageKey> AsyncLocalStorage::getKey() {
  return key.addRef();
}

bool AsyncContextOps::isEnabled() {
  return util::Autogate::isEnabled(util::AutogateKey::TS_ASYNC_LOCAL_STORAGE);
}

jsg::Ref<AsyncContextKey> AsyncContextOps::createKey(jsg::Lock& js) {
  return js.alloc<AsyncContextKey>();
}

jsg::JsValue AsyncContextKey::get(jsg::Lock& js, jsg::JsValue missing) {
  KJ_IF_SOME(frame, jsg::AsyncContextFrame::current(js)) {
    KJ_IF_SOME(value, frame.get(*key)) {
      return jsg::JsValue(value.getHandle(js));
    }
  }
  return missing;
}

jsg::JsValue AsyncContextKey::enter(jsg::Lock& js, jsg::JsValue store) {
  auto prior = jsg::AsyncContextFrame::currentWrapper(js);
  auto frame = jsg::AsyncContextFrame::create(
      js, jsg::AsyncContextFrame::StorageEntry(key.addRef(), js.v8Ref<v8::Value>(store)));
  jsg::AsyncContextFrame::enter(js, *frame);
  return prior;
}

void AsyncContextOps::restore(jsg::Lock& js, jsg::JsValue prior) {
  jsg::AsyncContextFrame::enterWrapper(js, prior);
}

jsg::Ref<CapturedAsyncContext> AsyncContextOps::capture(jsg::Lock& js) {
  auto frame = jsg::AsyncContextFrame::currentRef(js);
  kj::Maybe<IoContext::Id> id;
  if (frame != kj::none) id = getIoContextId(js);
  return js.alloc<CapturedAsyncContext>(kj::mv(frame), id);
}

jsg::Ref<CapturedAsyncContext> AsyncContextOps::captureWithRequest(jsg::Lock& js) {
  return js.alloc<CapturedAsyncContext>(jsg::AsyncContextFrame::currentRef(js), getIoContextId(js));
}

jsg::JsValue CapturedAsyncContext::enter(jsg::Lock& js) {
  validateIoContext(js, ioContextId);
  auto prior = jsg::AsyncContextFrame::currentWrapper(js);
  jsg::AsyncContextFrame::enter(js,
      frame.map([](jsg::Ref<jsg::AsyncContextFrame>& f) -> jsg::AsyncContextFrame& { return *f; }));
  return prior;
}

}  // namespace workerd::api::node
