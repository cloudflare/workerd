// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
#pragma once

#include <workerd/io/io-context.h>
#include <workerd/jsg/async-context.h>
#include <workerd/jsg/jsg.h>

namespace workerd::api::node {

// Implements a subset of the Node.js AsyncLocalStorage API.
//
// Example:
//
//   import * as async_hooks from 'node:async_hooks';
//   const als = new async_hooks.AsyncLocalStorage();
//
//   async function doSomethingAsync() {
//     await scheduler.wait(100);
//     console.log(als.getStore()); // 1
//   }
//
//   als.run(1, async () => {
//     console.log(als.getStore());  // 1
//     await doSomethingAsync();
//     console.log(als.getStore());  // 1
//   });
//   console.log(als.getStore());  // undefined
class AsyncLocalStorage final: public jsg::Object {
 public:
  struct AsyncLocalStorageOptions {
    jsg::Optional<jsg::JsRef<jsg::JsValue>> defaultValue;
    jsg::Optional<kj::String> name;
    JSG_STRUCT(defaultValue, name)
  };

  AsyncLocalStorage(jsg::Optional<AsyncLocalStorageOptions> options = kj::none)
      : key(kj::arc<jsg::AsyncContextFrame::StorageKey>()) {
    KJ_IF_SOME(opt, options) {
      defaultValue = kj::mv(opt.defaultValue);
      name = kj::mv(opt.name);
    }
  }

  ~AsyncLocalStorage() noexcept(false) {
    key->reset();
  }

  static jsg::Ref<AsyncLocalStorage> constructor(
      jsg::Lock& js, jsg::Optional<AsyncLocalStorageOptions> options);

  v8::Local<v8::Value> run(jsg::Lock& js,
      v8::Local<v8::Value> store,
      jsg::Function<v8::Local<v8::Value>(jsg::Arguments<jsg::Value>)> callback,
      jsg::Arguments<jsg::Value> args);

  v8::Local<v8::Value> exit(jsg::Lock& js,
      jsg::Function<v8::Local<v8::Value>(jsg::Arguments<jsg::Value>)> callback,
      jsg::Arguments<jsg::Value> args);

  v8::Local<v8::Value> getStore(jsg::Lock& js);

  // Binds the given function to the current async context frame such that
  // whenever the function is called, the bound frame is entered.
  static v8::Local<v8::Function> bind(jsg::Lock& js, v8::Local<v8::Function> fn);

  // Returns a function bound to the current async context frame that calls
  // the function passed to it as the only argument within that frame.
  // Equivalent to AsyncLocalStorage.bind((cb, ...args) => cb(...args)).
  static v8::Local<v8::Function> snapshot(jsg::Lock& js);

  inline void enterWith(jsg::Lock&, v8::Local<v8::Value>) {
    JSG_FAIL_REQUIRE(Error, "asyncLocalStorage.enterWith() is not implemented");
  }

  inline void disable(jsg::Lock&) {
    JSG_FAIL_REQUIRE(Error, "asyncLocalStorage.disable() is not implemented");
  }

  kj::StringPtr getName();

  JSG_RESOURCE_TYPE(AsyncLocalStorage) {
    JSG_METHOD(run);
    JSG_METHOD(exit);
    JSG_METHOD(getStore);
    JSG_METHOD(enterWith);
    JSG_METHOD(disable);
    JSG_STATIC_METHOD(bind);
    JSG_STATIC_METHOD(snapshot);
    JSG_READONLY_PROTOTYPE_PROPERTY(name, getName);

    JSG_TS_OVERRIDE(AsyncLocalStorage<T> {
      constructor(options?: AsyncLocalStorageAsyncLocalStorageOptions);
      readonly name: string;
      getStore(): T | undefined;
      run<R, TArgs extends any[]>(store: T, callback: (...args: TArgs) => R, ...args: TArgs): R;
      exit<R, TArgs extends any[]>(callback: (...args: TArgs) => R, ...args: TArgs): R;
      enterWith(store: T): never;
      disable(): never;
      static bind<Func extends (...args: any[]) => any>(fn: Func): Func;
      static snapshot<R, TArgs extends any[]>(): (fn: (...args: TArgs) => R, ...args: TArgs) => R;
    });
  }

  kj::Arc<jsg::AsyncContextFrame::StorageKey> getKey();

  // The clone gets a key of its own: a key only identifies its instance, and no frame that holds
  // a value under the original's can come with it, since frames are not transferable. A default
  // value is a JavaScript value, which a clone cannot hold, so an instance that has one is not
  // transferable either.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    if (defaultValue != kj::none) return kj::none;
    auto clone = kj::refcounted<AsyncLocalStorage>();
    clone->name = name.clone();
    return ownAsWrappable(kj::mv(clone));
  }

 private:
  kj::Arc<jsg::AsyncContextFrame::StorageKey> key;
  kj::Maybe<jsg::JsRef<jsg::JsValue>> defaultValue;
  kj::Maybe<kj::String> name;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(defaultValue);
  }
};

// Note: The AsyncResource class is provided for Node.js backwards compatibility.
// The class can be replaced entirely for async context tracking using the
// AsyncLocalStorage.bind() and AsyncLocalStorage.snapshot() APIs.
//
// The AsyncResource class is an object that user code can use to define its own
// async resources for the purpose of storage context propagation. For instance,
// let's imagine that we have an EventTarget and we want to register two event listeners
// on it that will share the same AsyncLocalStorage context. We can use AsyncResource
// to easily define the context and bind multiple event handler functions to it:
//
//   const als = new AsyncLocalStorage();
//   const context = als.run(123, () => new AsyncResource('foo'));
//   const target = new EventTarget();
//   target.addEventListener('abc', context.bind(() => console.log(als.getStore())));
//   target.addEventListener('xyz', context.bind(() => console.log(als.getStore())));
//   target.addEventListener('bar', () => console.log(als.getStore()));
//
// When the 'abc' and 'xyz' events are emitted, their event handlers will print 123
// to the console. When the 'bar' event is emitted, undefined will be printed.
//
// Alternatively, we can use EventTarget's object event handler:
//
//   const als = new AsyncLocalStorage();
//
//   class MyHandler extends AsyncResource {
//     constructor() { super('foo'); }
//     void handleEvent() {
//       this.runInAsyncScope(() => console.log(als.getStore()));
//     }
//   }
//
//   const handler = als.run(123, () => new MyHandler());
//   const target = new EventTarget();
//   target.addEventListener('abc', handler);
//   target.addEventListener('xyz', handler);
class AsyncResource final: public jsg::Object {
 public:
  struct Options {
    // Node.js' API allows user code to create AsyncResource instances within an
    // explicitly specified parent execution context (what we call an "Async Context
    // Frame") that is specified by a numeric ID. We do not track our context frames
    // by ID and always create new AsyncResource instances within the current Async
    // Context Frame. To prevent subtle bugs, we'll throw explicitly if user code
    // tries to set the triggerAsyncId option.
    //
    // Node.js also has an additional `requireManualDestroy` boolean option
    // that we do not implement. We can simply omit it here. There's no risk of
    // bugs or unexpected behavior by doing so.
    jsg::WontImplement triggerAsyncId;

    JSG_STRUCT(triggerAsyncId);
  };

  AsyncResource(jsg::Lock& js);

  // A resource of the root frame, with no captured frame or IoContext; what snapshotClone()
  // rebuilds.
  AsyncResource() = default;

  // While Node.js' API expects the first argument passed to the `new AsyncResource(...)`
  // constructor to be a string specifying the resource type, we do not actually use it
  // for anything. We'll just ignore the value and not store it, but we at least need to
  // accept the argument and validate that it is a string.
  static jsg::Ref<AsyncResource> constructor(
      jsg::Lock& js, jsg::Optional<kj::String> type, jsg::Optional<Options> options = kj::none);

  static v8::Local<v8::Function> staticBind(jsg::Lock& js,
      v8::Local<v8::Function> fn,
      jsg::Optional<kj::String> type,
      jsg::Optional<v8::Local<v8::Value>> thisArg,
      const jsg::TypeHandler<jsg::Ref<AsyncResource>>& handler);

  // Binds the given function to this async context.
  v8::Local<v8::Function> bind(jsg::Lock& js,
      v8::Local<v8::Function> fn,
      jsg::Optional<v8::Local<v8::Value>> thisArg,
      const jsg::TypeHandler<jsg::Ref<AsyncResource>>& handler);

  // Calls the given function within this async context.
  v8::Local<v8::Value> runInAsyncScope(jsg::Lock& js,
      jsg::Function<v8::Local<v8::Value>(jsg::Arguments<jsg::Value>)> fn,
      jsg::Optional<v8::Local<v8::Value>> thisArg,
      jsg::Arguments<jsg::Value>);

  // The Node.js API uses numeric identifiers for all async resources. We do not
  // implement that part of their API. Always returns 0.
  inline int asyncId() {
    return 0;
  }

  // The Node.js API uses numeric identifiers for all async resources. We do not
  // implement that part of their API. Always returns 0.
  inline int triggerAsyncId() {
    return 0;
  }

  // No-op. We do not track resource lifetimes. This is provided only for API compatibility.
  void emitDestroy(jsg::Lock&) {};

  // Clonable only when created in the root frame: a captured AsyncContextFrame is a jsg::Ref,
  // which the clone contract forbids, and would need the frame restored alongside; kj::none
  // otherwise.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    if (frame != kj::none) return kj::none;
    return ownAsWrappable(kj::refcounted<AsyncResource>());
  }

  JSG_RESOURCE_TYPE(AsyncResource) {
    JSG_STATIC_METHOD_NAMED(bind, staticBind);
    JSG_METHOD(asyncId);
    JSG_METHOD(triggerAsyncId);
    JSG_METHOD(bind);
    JSG_METHOD(runInAsyncScope);
    JSG_METHOD(emitDestroy);

    JSG_TS_OVERRIDE(AsyncResource {
      constructor(type: string, options?: AsyncResourceOptions);
      static bind<Func extends (this: ThisArg, ...args: any[]) => any, ThisArg>(fn: Func, type?: string, thisArg?: ThisArg): Func;
      bind<Func extends (...args: any[]) => any>(fn: Func): Func;
      runInAsyncScope<This, Result>(fn: (this: This, ...args: any[]) => Result, thisArg?: This, ...args: any[]): Result;
      asyncId(): number;
      triggerAsyncId(): number;
      emitDestroy(): void;
    });
  }

  // Returns the jsg::AsyncContextFrame captured when the AsyncResource was created, if any.
  kj::Maybe<jsg::AsyncContextFrame&> getFrame();

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("frame", frame);
  }

 private:
  kj::Maybe<jsg::Ref<jsg::AsyncContextFrame>> frame;
  kj::Maybe<IoContext::Id> originIoContextId;

  inline void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(frame);
  }
};

// A key that one TypeScript AsyncLocalStorage (src/node/internal/async_local_storage.ts) stores
// its value under in the async context frames. Like the C++ AsyncLocalStorage's, the key dies
// with its instance, and frames then drop the value.
class AsyncContextKey final: public jsg::Object {
 public:
  AsyncContextKey(): key(kj::arc<jsg::AsyncContextFrame::StorageKey>()) {}
  ~AsyncContextKey() noexcept(false) {
    key->reset();
  }

  // The value under this key in the current frame, or `missing` if it holds none.
  jsg::JsValue get(jsg::Lock& js, jsg::JsValue missing);
  // Enters a new frame: the current one with `store` under this key. Returns the prior frame.
  jsg::JsValue enter(jsg::Lock& js, jsg::JsValue store);

  JSG_RESOURCE_TYPE(AsyncContextKey) {
    JSG_METHOD(get);
    JSG_METHOD(enter);
  }

  // A key only identifies its instance, so the clone gets a key of its own.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    return ownAsWrappable(kj::refcounted<AsyncContextKey>());
  }

  kj::Arc<jsg::AsyncContextFrame::StorageKey> key;
};

// The frame current when AsyncLocalStorage.bind(), snapshot() or new AsyncResource() ran, and the
// request it is tied to, for the TypeScript implementation.
class CapturedAsyncContext final: public jsg::Object {
 public:
  CapturedAsyncContext() = default;
  CapturedAsyncContext(
      kj::Maybe<jsg::Ref<jsg::AsyncContextFrame>> frame, kj::Maybe<IoContext::Id> ioContextId)
      : frame(kj::mv(frame)),
        ioContextId(ioContextId) {}

  // Checks the request, then enters the captured frame. Returns the prior frame.
  jsg::JsValue enter(jsg::Lock& js);

  JSG_RESOURCE_TYPE(CapturedAsyncContext) {
    JSG_METHOD(enter);
  }

  // As AsyncResource: only a capture of the root frame is clonable.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    if (frame != kj::none) return kj::none;
    return ownAsWrappable(kj::refcounted<CapturedAsyncContext>());
  }

  kj::Maybe<jsg::Ref<jsg::AsyncContextFrame>> frame;
  kj::Maybe<IoContext::Id> ioContextId;

 private:
  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(frame);
  }
};

// The native side of the TypeScript AsyncLocalStorage and AsyncResource. Each op checks its
// arguments, since nothing guarantees that only that module calls it.
class AsyncContextOps final: public jsg::Object {
 public:
  static bool isEnabled();
  static jsg::Ref<AsyncContextKey> createKey(jsg::Lock& js);
  // Makes current a frame that an enter() returned.
  static void restore(jsg::Lock& js, jsg::JsValue prior);
  // Captures the current frame and, if it isn't the root frame, the current request, as
  // new AsyncResource() does.
  static jsg::Ref<CapturedAsyncContext> capture(jsg::Lock& js);
  // Captures the current frame and the current request, even in the root frame, as
  // AsyncLocalStorage.bind() and snapshot() do.
  static jsg::Ref<CapturedAsyncContext> captureWithRequest(jsg::Lock& js);

  JSG_RESOURCE_TYPE(AsyncContextOps) {
    JSG_STATIC_METHOD(isEnabled);
    JSG_STATIC_METHOD(createKey);
    JSG_STATIC_METHOD(restore);
    JSG_STATIC_METHOD(capture);
    JSG_STATIC_METHOD(captureWithRequest);
  }
};

// We have no intention of fully-implementing the Node.js async_hooks module.
// We provide this because AsyncLocalStorage is exposed via async_hooks in
// Node.js.
class AsyncHooksModule final: public jsg::Object {
 public:
  AsyncHooksModule() = default;
  AsyncHooksModule(jsg::Lock&, const jsg::Url&) {}

  // Stateless module object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  JSG_RESOURCE_TYPE(AsyncHooksModule) {
    JSG_NESTED_TYPE(AsyncLocalStorage);
    JSG_NESTED_TYPE(AsyncResource);
    JSG_NESTED_TYPE(AsyncContextOps);
  }
};

#define EW_NODE_ASYNCHOOKS_ISOLATE_TYPES                                                           \
  api::node::AsyncHooksModule, api::node::AsyncResource, api::node::AsyncResource::Options,        \
      api::node::AsyncLocalStorage, api::node::AsyncLocalStorage::AsyncLocalStorageOptions,        \
      api::node::AsyncContextKey, api::node::CapturedAsyncContext, api::node::AsyncContextOps

}  // namespace workerd::api::node
