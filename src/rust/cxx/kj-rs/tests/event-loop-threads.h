#pragma once

#include <kj/async.h>
#include <kj/debug.h>
#include <kj/exception.h>
#include <kj/function.h>
#include <kj/string.h>
#include <kj/thread.h>

namespace kj_rs_demo {

// Helpers for tests that check what happens when an event loop's values are used on another OS
// thread.

inline void onOtherEventLoop(kj::Function<void()> func) {
  kj::Thread thread([&]() {
    kj::EventLoop loop;
    kj::WaitScope waitScope(loop);
    func();
  });
}

inline void onThreadWithoutEventLoop(kj::Function<void()> func) {
  kj::Thread thread([&]() { func(); });
}

// The description of the exception that `func` throws on a thread that `onOtherThread` runs.
inline kj::String exceptionOn(
    void (*onOtherThread)(kj::Function<void()>), kj::Function<void()> func) {
  kj::Maybe<kj::Exception> exception;
  onOtherThread([&]() { exception = kj::runCatchingExceptions([&]() { func(); }); });
  return kj::str(KJ_ASSERT_NONNULL(exception).getDescription());
}

}  // namespace kj_rs_demo
