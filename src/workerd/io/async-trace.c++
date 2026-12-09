// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "async-trace.h"

#include <workerd/rust/async-trace/ffi.rs.h>

#include <kj/debug.h>

#if KJ_HAS_COMPILER_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
#include <sanitizer/lsan_interface.h>
#endif

namespace workerd {

namespace _ {
thread_local const AsyncTracker* trackerInTurn = nullptr;
}  // namespace _

namespace {

// Strings cross to Rust as bytes; Rust decodes them lossily, so this cannot throw.
::rust::Slice<const uint8_t> toRust(kj::StringPtr str) {
  return ::rust::Slice<const uint8_t>(str.asBytes().begin(), str.size());
}

}  // namespace

// =======================================================================================
// AsyncTraceIsolate

void AsyncStackBuilder::addFrame(kj::ArrayPtr<const char> function,
    kj::ArrayPtr<const char> script,
    int32_t scriptId,
    uint32_t line,
    uint32_t column) {
  tracker.push_frame(::rust::Slice<const uint8_t>(function.asBytes().begin(), function.size()),
      ::rust::Slice<const uint8_t>(script.asBytes().begin(), script.size()), scriptId, line,
      column);
}

void AsyncStackBuilder::addFramePosition(int32_t scriptId, uint32_t line, uint32_t column) {
  tracker.push_frame_position(scriptId, line, column);
}

bool AsyncStackBuilder::isKnown() {
  return tracker.find_stack();
}

AsyncTraceIsolate::AsyncTraceIsolate(kj::Maybe<kj::Arc<const AsyncStackCapturer>> stackCapturer)
    : impl(rust::async_trace::new_isolate()),
      stackCapturer(kj::mv(stackCapturer)) {}
AsyncTraceIsolate::~AsyncTraceIsolate() noexcept(false) {}

// =======================================================================================
// AsyncTraceWriter

kj::Own<AsyncTraceWriter> AsyncTraceWriter::open(
    kj::StringPtr path, kj::StringPtr producerVersion) {
  return kj::heap<AsyncTraceWriter>(
      rust::async_trace::open_ndjson_writer(toRust(path), toRust(producerVersion)));
}

AsyncTraceWriter::AsyncTraceWriter(::rust::Box<rust::async_trace::Writer> impl)
    : impl(kj::mv(impl)) {}
AsyncTraceWriter::~AsyncTraceWriter() noexcept(false) {}

bool AsyncTraceWriter::failed() const {
  return impl->failed();
}

void AsyncTraceWriter::flush() const {
  impl->flush();
}

void AsyncTraceWriter::finish() const {
  impl->finish();
}

// =======================================================================================
// AsyncTraceSinks

void AsyncTraceSinks::add(kj::Own<AsyncTraceListener> listener) {
  listeners.add(kj::mv(listener));
}

void AsyncTraceSinks::addNdjson(const AsyncTraceWriter& writer) {
  writers.add(&writer);
}

// =======================================================================================
// AsyncTracker

kj::Maybe<kj::Arc<AsyncTracker>> AsyncTracker::tryCreate(const AsyncTraceIsolate& isolate,
    AsyncTraceSinks&& sinks,
    kj::StringPtr worker,
    kj::Maybe<kj::StringPtr> actor) {
  if (sinks.empty()) return kj::none;

  auto ownerLoop = kj::EventLoop::Id::current();
  auto impl =
      rust::async_trace::new_tracker(*isolate.impl, toRust(worker), toRust(actor.orDefault(""_kj)));
  for (auto& listener: sinks.listeners) {
    impl->add_cpp_sink(kj::mv(listener));
  }
  for (auto writer: sinks.writers) {
    impl->add_ndjson_sink(*writer->impl);
  }
  return kj::arc<AsyncTracker>(kj::mv(impl),
      isolate.stackCapturer.map(
          [](const kj::Arc<const AsyncStackCapturer>& c) { return c.addRef(); }),
      ownerLoop);
}

AsyncTracker::AsyncTracker(::rust::Box<rust::async_trace::Tracker> impl,
    kj::Maybe<kj::Arc<const AsyncStackCapturer>> stackCapturer,
    kj::EventLoop::Id ownerLoop)
    : impl(kj::mv(impl)),
      stackCapturer(kj::mv(stackCapturer)),
      ownerLoop(ownerLoop) {}

AsyncTracker::~AsyncTracker() noexcept(false) {
  switch (state.load(std::memory_order_acquire)) {
    case State::CLOSED:
      return;
    case State::OPEN:
      if (isOwnerLoopCurrent()) {
        close();
        return;
      }
      KJ_LOG(ERROR, "AsyncTracker destroyed unclosed off its event loop; leaking tracker");
      break;
    case State::ABANDONED:
      break;
  }
  // Not closed on the owning event loop: dropping `impl` would run its sinks' `context_end` and
  // destructors off-loop (or after the context's isolate is gone). Leak it instead.
  auto* leaked = impl.into_raw();
#if KJ_HAS_COMPILER_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
  __lsan_ignore_object(leaked);
#else
  (void)leaked;
#endif
}

bool AsyncTracker::isOwnerLoopCurrent() const {
  KJ_IF_SOME(current, kj::EventLoop::Id::tryCurrent()) {
    return current == ownerLoop;
  }
  return false;
}

bool AsyncTracker::onOwnerLoop() const {
  if (state.load(std::memory_order_acquire) != State::OPEN) return false;
  if (isOwnerLoopCurrent()) return true;
  foreignThreadCalls.fetch_add(1, std::memory_order_relaxed);
  return false;
}

AsyncResource AsyncTracker::create(AsyncKind kind, kj::StringPtr name, AsyncId trigger) const {
  return createImpl(kind, name, trigger, 0);
}

AsyncResource AsyncTracker::createChild(AsyncKind kind, kj::StringPtr name, AsyncId parent) const {
  return createImpl(kind, name, 0, parent);
}

AsyncResource AsyncTracker::createImpl(
    AsyncKind kind, kj::StringPtr name, AsyncId trigger, AsyncId parent) const {
  if (!onOwnerLoop()) return {};
  uint32_t stack = 0;
  KJ_IF_SOME(capturer, stackCapturer) {
    // Capturing is the expensive part; skip it for a resource that would be dropped.
    if (impl->accepts_resources()) {
      impl->begin_stack();
      AsyncStackBuilder builder(*impl);
      capturer->capture(builder);
      stack = impl->end_stack();
    }
  }
  AsyncId id = impl->create(static_cast<uint8_t>(kind), toRust(name), trigger, stack, parent);
  if (id == 0) return {};
  return AsyncResource(addRefToThis(), id);
}

AsyncId AsyncTracker::current() const {
  if (!onOwnerLoop()) return 0;
  return impl->current();
}

AsyncResource AsyncTracker::adoptOrCreate(AsyncKind kind, kj::StringPtr name) const {
  if (!onOwnerLoop()) return {};
  AsyncId id = impl->adopt_operation();
  if (id == 0) return create(kind, name);
  return AsyncResource(addRefToThis(), id);
}

AsyncId AsyncTracker::createPromise(AsyncId parent) const {
  if (!onOwnerLoop()) return 0;
  return impl->create_unowned(
      static_cast<uint8_t>(AsyncKind::JS_PROMISE), toRust("Promise"_kj), parent);
}

bool AsyncTracker::knows(AsyncId id) const {
  if (!onOwnerLoop()) return false;
  return impl->knows(id);
}

void AsyncTracker::linkFromCallerTurn(AsyncId id) const {
  if (id == 0 || !onOwnerLoop()) return;
  KJ_IF_SOME(caller, inTurn()) {
    if (&caller == this || caller.state.load(std::memory_order_acquire) != State::OPEN ||
        !caller.isOwnerLoopCurrent()) {
      return;
    }
    AsyncId from = caller.impl->link_source();
    if (from == 0) return;
    impl->link(id, caller.impl->isolate_id(), caller.impl->context_id(), from);
  }
}

void AsyncTracker::markBound(AsyncId id) const {
  if (!onOwnerLoop()) return;
  impl->mark_bound(id);
}

void AsyncTracker::countUnusedOperationName() const {
  if (!onOwnerLoop()) return;
  impl->count_unused_operation_name();
}

void AsyncTracker::close() const {
  if (state.load(std::memory_order_acquire) != State::OPEN) return;
  if (isOwnerLoopCurrent()) {
    State expected = State::OPEN;
    if (!state.compare_exchange_strong(expected, State::CLOSED, std::memory_order_acq_rel)) {
      return;
    }
    impl->count_foreign_thread(foreignThreadCalls.exchange(0, std::memory_order_relaxed));
    impl->close();
    return;
  }
  foreignThreadCalls.fetch_add(1, std::memory_order_relaxed);
  State expected = State::OPEN;
  if (state.compare_exchange_strong(expected, State::ABANDONED, std::memory_order_acq_rel)) {
    KJ_LOG(ERROR, "AsyncTracker closed off its event loop; leaking tracker");
  }
}

void AsyncTracker::settle(AsyncId id, AsyncOutcome outcome) const {
  if (!onOwnerLoop()) return;
  impl->settle(id, static_cast<uint8_t>(outcome));
}

void AsyncTracker::annotate(AsyncId id, kj::StringPtr key, kj::StringPtr value) const {
  if (!onOwnerLoop()) return;
  impl->annotate(id, toRust(key), toRust(value));
}

void AsyncTracker::destroy(AsyncId id) const {
  if (!onOwnerLoop()) return;
  impl->destroy(id);
}

void AsyncTracker::enter(AsyncId id) const {
  if (!onOwnerLoop()) return;
  impl->enter(id);
}

void AsyncTracker::exit(AsyncId id) const {
  if (!onOwnerLoop()) return;
  impl->exit(id);
}

void AsyncTracker::setTurnCause(AsyncId id) const {
  if (!onOwnerLoop()) return;
  impl->set_turn_cause(id);
}

bool AsyncTracker::turnBegin(AsyncId defaultCause) const {
  if (!onOwnerLoop()) return false;
  impl->turn_begin(defaultCause);
  return true;
}

void AsyncTracker::turnLocked() const {
  if (!onOwnerLoop()) return;
  impl->turn_locked();
}

void AsyncTracker::turnEnd() const {
  if (!onOwnerLoop()) return;
  impl->turn_end();
}

// =======================================================================================
// OwnedAsyncTracker

OwnedAsyncTracker::OwnedAsyncTracker(kj::Maybe<kj::Arc<AsyncTracker>> maybeTracker) {
  KJ_IF_SOME(t, maybeTracker) {
    tracker = kj::mv(t);
  }
}

OwnedAsyncTracker::~OwnedAsyncTracker() noexcept(false) {
  if (tracker != nullptr) tracker->close();
}

}  // namespace workerd
