#include "event-loop-threads.h"
#include "kj-rs-demo/lib.rs.h"

#include <signal.h>

#include <kj/async.h>
#include <kj/test.h>

namespace kj_rs_demo {
namespace {

KJ_TEST("a WeakOwner's handles reach its value until it is dropped") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto owner = new_weak_owner(7);
  auto weak = weak_owner_add_weak(*owner);
  KJ_EXPECT(weak_owner_get(*owner) == 7);
  KJ_EXPECT(weak_ref_try_get(*weak) == 7);

  auto drops = weak_owner_drops();
  { auto dropped = kj::mv(owner); }
  KJ_EXPECT(weak_owner_drops() == drops + 1);
  KJ_EXPECT(weak_ref_try_get(*weak) == -1);
}

KJ_TEST("a WeakOwner's handles have expired when its value's destructor runs") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  // The value holds a handle to itself, which its destructor tries.
  auto owner = new_weak_owner(7);
  { auto dropped = kj::mv(owner); }
  KJ_EXPECT(weak_owner_drop_seen_expired());
}

KJ_TEST("a WeakOwner's handles expire as it is dropped, even while a try_get() keeps its value "
        "alive") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto owner = new_weak_owner(7);
  auto weak = weak_owner_add_weak(*owner);
  auto drops = weak_owner_drops();
  KJ_EXPECT(weak_owner_drop_inside_try_get(kj::mv(owner), *weak) == -1);
  KJ_EXPECT(weak_owner_drops() == drops + 1);
  KJ_EXPECT(weak_ref_try_get(*weak) == -1);
}

KJ_TEST("a WeakOwner and its handles are used only on their event loop") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto owner = new_weak_owner(7);
  auto weak = weak_owner_add_weak(*owner);

  for (auto onOtherThread: {onOtherEventLoop, onThreadWithoutEventLoop}) {
    KJ_EXPECT(exceptionOn(onOtherThread, [&]() {
      weak_owner_get(*owner);
    }).contains("value used off its KJ event loop"));
    KJ_EXPECT(exceptionOn(onOtherThread, [&]() {
      weak_owner_add_weak(*owner);
    }).contains("value used off its KJ event loop"));
    KJ_EXPECT(exceptionOn(onOtherThread, [&]() {
      weak_ref_try_get(*weak);
    }).contains("value used off its KJ event loop"));
  }
  KJ_EXPECT(weak_ref_try_get(*weak) == 7);
}

KJ_TEST("a WeakOwner or a handle dropped off its event loop aborts") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  for (auto onOtherThread: {onOtherEventLoop, onThreadWithoutEventLoop}) {
    auto owner = new_weak_owner(7);
    auto weak = weak_owner_add_weak(*owner);
    KJ_EXPECT_SIGNAL(SIGABRT, { onOtherThread([&]() { auto dropped = kj::mv(weak); }); });
    KJ_EXPECT_SIGNAL(SIGABRT, { onOtherThread([&]() { auto dropped = kj::mv(owner); }); });
  }
}

}  // namespace
}  // namespace kj_rs_demo
