// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>
#include <workerd/jsg/script.h>
#include <workerd/util/thread-scopes.h>

#include <v8-microtask-queue.h>

#include <atomic>

namespace workerd {

// Runs a full V8 garbage collection under DISALLOW_KJ_IO_DESTRUCTORS_SCOPE to verify that no raw
// KJ I/O objects remain stranded on the V8 heap. Caller must hold the isolate lock.
inline void expectNoKjIoOnV8Heap(v8::Isolate* isolate) {
  DISALLOW_KJ_IO_DESTRUCTORS_SCOPE;
  isolate->LowMemoryNotification();
}

// Installs globalThis.triggerTerminate() and optionally compiles/enqueues a terminating JS
// microtask so tests can verify that termination actually ran before tearing down an IoContext.
class TerminationTrigger {
 public:
  void install(jsg::Lock& js) {
    auto trigger = js.wrapSimpleFunction(js.v8Context(),
        [state = state.addRef()](jsg::Lock&, const v8::FunctionCallbackInfo<v8::Value>& info) {
      state->called.store(true);
      info.GetIsolate()->TerminateExecution();
    });
    js.global().set(js, "triggerTerminate"_kj, jsg::JsValue(trigger));
  }

  // Installs triggerTerminate(), compiles a JS function that triggers termination and spins until
  // V8 unwinds, and enqueues it on the current context's microtask queue immediately.
  void enqueueTerminatingMicrotask(jsg::Lock& js) {
    install(js);
    auto fn = compileTerminatingFunction(js);
    js.v8Context()->GetMicrotaskQueue()->EnqueueMicrotask(js.v8Isolate, fn);
  }

  // Installs triggerTerminate() and saves the compiled terminating function and context so
  // enqueuePreparedMicrotask() can enqueue it later from outside enterContext(). Call reset()
  // under the isolate lock before tearing down the isolate.
  void prepareTerminatingMicrotask(jsg::Lock& js) {
    install(js);
    savedIsolate = js.v8Isolate;
    savedContext.Reset(savedIsolate, js.v8Context());
    savedTerminate.Reset(savedIsolate, compileTerminatingFunction(js));
  }

  void enqueuePreparedMicrotask() {
    KJ_REQUIRE(savedIsolate != nullptr);
    jsg::runInV8Stack([&](jsg::V8StackScope&) {
      v8::Locker locker(savedIsolate);
      v8::Isolate::Scope isolateScope(savedIsolate);
      v8::HandleScope handleScope(savedIsolate);
      auto ctx = savedContext.Get(savedIsolate);
      v8::Context::Scope contextScope(ctx);
      ctx->GetMicrotaskQueue()->EnqueueMicrotask(savedIsolate, savedTerminate.Get(savedIsolate));
    });
  }

  void reset() {
    savedTerminate.Reset();
    savedContext.Reset();
    savedIsolate = nullptr;
  }

  bool wasCalled() const {
    return state->called.load();
  }

 private:
  struct State {
    mutable std::atomic<bool> called{false};
  };

  static v8::Local<v8::Function> compileTerminatingFunction(jsg::Lock& js) {
    auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(
        js, "() => { triggerTerminate(); for (;;) {} }"_kj, "term.js"_kj)
                                    .runAndReturn(js)
                                    .tryCast<jsg::JsFunction>());
    return v8::Local<v8::Function>(fn);
  }

  kj::Arc<State> state = kj::arc<State>();
  v8::Isolate* savedIsolate = nullptr;
  v8::Global<v8::Context> savedContext;
  v8::Global<v8::Function> savedTerminate;
};

}  // namespace workerd
