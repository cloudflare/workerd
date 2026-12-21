// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "kj-rs-demo/lib.rs.h"

#include <kj/async.h>
#include <kj/function.h>
#include <kj/test.h>

namespace kj_rs_demo {
namespace {

// How far a future that yields once has got, counted by how many times it has resumed after its
// yield: when the call that starts it returns, when an event queued before it runs, and once the
// loop is idle.
struct Resumed {
  uint32_t onStart;
  uint32_t beforeQueuedEvent;
  uint32_t whenIdle;

  bool operator==(const Resumed&) const = default;
};

kj::String KJ_STRINGIFY(const Resumed& resumed) {
  return kj::str("{onStart: ", resumed.onStart, ", beforeQueuedEvent: ", resumed.beforeQueuedEvent,
      ", whenIdle: ", resumed.whenIdle, "}");
}

// Starts the promise `start` returns and awaits it at once, as capnp awaits a server's call, after
// queuing an event. `count` is how many times such futures have resumed.
Resumed observe(kj::WaitScope& waitScope,
    kj::FunctionParam<kj::Promise<void>()> start,
    kj::FunctionParam<uint32_t()> count) {
  auto base = count();
  uint32_t beforeQueuedEvent = UINT32_MAX;
  auto queued =
      kj::evalLater([&]() { beforeQueuedEvent = count() - base; }).eagerlyEvaluate(nullptr);
  auto promise = start().eagerlyEvaluate(nullptr);
  auto onStart = count() - base;
  promise.wait(waitScope);
  queued.wait(waitScope);
  return {onStart, beforeQueuedEvent, count() - base};
}

// What `co_await kj::yield()` does in C++: the coroutine resumes in a later turn, after the event
// queued before it.
constexpr Resumed YIELDED{0, 0, 1};

KJ_TEST("co_await kj::yield() resumes after the events queued before it") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  uint32_t resumed = 0;
  auto coroutine = [&]() -> kj::Promise<void> {
    co_await kj::yield();
    ++resumed;
  };
  KJ_EXPECT(observe(waitScope, coroutine, [&]() { return resumed; }) == YIELDED);
}

KJ_TEST("kj_rs::yield_now() yields as kj::yield() does") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  KJ_EXPECT(observe(waitScope, new_kj_yield_future, yield_futures_resumed) == YIELDED);
}

KJ_TEST("kj_rs::yield_now() yields in a future polled before C++ awaits it") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  KJ_EXPECT(observe(waitScope, new_polled_kj_yield_future, yield_futures_resumed) == YIELDED);
}

KJ_TEST("tokio's yield_now() yields in a future that kj-rs polls first") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  KJ_EXPECT(observe(waitScope, new_tokio_yield_future, yield_futures_resumed) == YIELDED);
}

// capnp-kj polls a Rust server's call once, with a waker that does nothing, before C++ awaits it.
// tokio's yield wakes that waker, which is lost, and kj-rs polls the future again when C++ awaits
// it, so the future runs on in the turn that started it.
KJ_TEST("tokio's yield_now() does not yield in a future polled before C++ awaits it") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  KJ_EXPECT(observe(waitScope, new_polled_tokio_yield_future, yield_futures_resumed) ==
      (Resumed{1, 1, 1}));
}

}  // namespace
}  // namespace kj_rs_demo
