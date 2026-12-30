// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "common.h"

#include <workerd/jsg/jsg.h>
#include <workerd/util/autogate.h>
#include <workerd/util/consume.h>
#include <workerd/util/ring-buffer.h>
#include <workerd/util/small-weak-vector.h>
#include <workerd/util/state-machine.h>

namespace workerd::api {

// ============================================================================
// Queues
//
// There are two kinds of queues used internally by the JavaScript-backed
// ReadableStream implementation: value queues and byte queues. Each operate
// in generally the same way but byte queues have a number of unique complexities
// that make them more difficult.
//
// A queue (of either type) has the following general characteristics:
//
//  - Every queue has a high water mark. This is the maximum amount of data
//    that should be stored in the queue pending consumption before backpressure
//    is signaled. Additional data can always be pushed into the queue beyond
//    the high water mark, but it is not advisable to do so.
//
//  - All data stored in the queue is in the form of entries. The
//    specific type of entry depends on the queue type. Every entry has a
//    calculated size, which is dependent on the type of entry.
//
//  - Every queue has one or more consumers. Each consumer maintains its own
//    internal buffer of entries that it has yet to consume. Entries are
//    structured such that there is ever only one copy of any given chunk of
//    data in memory, with each entry in each consumer possessing only a reference
//    to it. Whenever data is pushed into the queue, references are pushed into
//    each of the consumers. As data is consumed from the internal buffer, the
//    entries are freed. The underlying data is freed once the last
//    reference is released.
//
//  - Every consumer has an remaining buffer size, which is the sum of the sizes
//    of all entries remaining to be consumed in its internal buffer.
//
//  - A queue has a total queue size, which is the remaining buffer size of the
//    consumer with the most unconsumed data.
//
//  - A queue has a desired size, which is the amount of additional data that
//    can be pushed into the queue before backpressure is signaled. It is
//    calculated by subtracting the total queue size from the high water mark.
//
//  - Backpressure is signaled when desired size is equal to, or less than zero.
//
// Each type of queue has a specific kind of consumer. These generally operate
// in the same way but Byte Queue consumers have a number of unique details.
//
//  - As mentioned above, every consumer maintains an internal data buffer
//    consisting of references to the data that has been pushed into
//    the queue.
//
//  - Every consumer maintains a list of pending reads. A read is a request to
//    consume some amount of data from the internal data buffer. If there is
//    enough data in the internal buffer to immediately fulfill the read request
//    when it is received, then we do so. Otherwise, the read is moved into the
//    pending reads list and is fulfilled later once there is enough data provided
//    to the consumer to do so.
//
//  - When data is provided to a consumer by the queue, that data is added to
//    the internal buffer only if there are no pending reads capable of
//    immediately consuming the data.
//
//  - When data is added to the internal buffer, the remaining buffer size is
//    incremented. When data is removed from the internal buffer, the remaining
//    buffer size is decremented.
//
//  - Whenever the remaining buffer size for a consumer is modified, the queue
//    is asked to recalculate the desired size.
//
// For value queues, every individual entry is queued and consumed as a whole
// unit. It is not possible to partially consume a single value entry. The
// size of a value entry is calculated by a JavaScript function provided by
// user code (the "size algorithm") if one is provided. If a size algorithm
// is not provided, the default size of a value entry is exactly 1.
//
// The bookkeeping for a value queue is fairly simple:
//
//  - A single value entry is created.
//  - Clones of that single value entry are distributed to each of
//    the value queue consumers.
//  - If a consumer has a pending read, the read is fulfilled immediately
//    and the reference is never added to that consumer's internal buffer.
//  - If the consumer has no pending reads, the reference is added to the
//    consumer's internal buffer and the remaining buffer size is incremented
//    by the calculated size of the value entry.
//  - Once the value entry has been delivered to each of the consumers,
//    the total queue size is updated by setting it equal to the maximum
//    remaining buffer size among the consumers.
//  - Later, when a consumer receives a read that consumes data from the
//    internal buffer, the remaining buffer size is decremented by the calculated
//    size of the value entry, and the queue is notified to re-evaluated the
//    total queue size.
//
// For byte queues, the situation becomes much more complicated for two
// specific reasons: 1) All entries are in the form of arbitrarily long
// byte sequences that can be partially consumed, and 2) read requests
// made to the byte queue can be "BYOB" (bring your own buffer) in which
// the intent is to avoid being forced to copy data between buffers by
// having the reading code allocate and provide a buffer that the stream
// implementation will read data into. When there is only a single consumer
// for a streams data, the BYOB model is fairly straightforward and can be
// implemented to avoid copying entirely. However, when you have multiple
// consumers for a byte queue, all consuming data at different rates, it is
// not possible to avoid copying entirely. Reads that consume byte data can
// specify a range that crosses the boundaries of the individual entries that
// are stored within the internal buffer, further complicating the process of
// consuming data.
//
// To make matters even more complicated, a stream implementation is permitted
// to ignore the allocated buffers provided by the BYOB read request and push
// data into the queue as if the allocated buffer were not provided at all.
// In such cases, the BYOB read request still needs to be fulfilled with the
// provided buffer being written into it. Unfortunately, this is not uncommon.
// React server-side rendering, for instance, will create byte-oriented
// ReadableStreams that support BYOB reads, but will use the controller.enqueue()
// API to push data into the stream rather than paying any attention to the
// BYOB buffers provided by the readers.
//
// The requirement to support BYOB reads makes it critical to properly sequence
// the delivery of BYOB read requests to the stream controller implementation,
// ensuring the proper order of bytes delivered to each consumer while respecting
// backpressure signaling such that backpressure is always determined by the
// consumer that is being consumed at the slowest rate.
//
// On top of everything else, Workers introduces the concept of a minRead,
// that is, a minimum number of bytes that a read request should consume from
// the queue. The read promise should not be fulfilled unless either that
// minimum number of bytes has been provided, or the stream is closed or errored.

template <typename Self>
class ConsumerImpl;

template <typename Self>
class QueueImpl;

class ByteQueue;
class ValueQueue;

// DrainingReadResult is defined in common.h

// Provides the underlying implementation shared by ByteQueue and ValueQueue.
template <typename Self>
class QueueImpl final: public kj::PtrTarget {
 public:
  using ConsumerImpl = ConsumerImpl<Self>;
  using Entry = Self::Entry;
  using State = Self::State;

  explicit QueueImpl(size_t highWaterMark)
      : highWaterMark(highWaterMark),
        state(QueueState::template create<Ready>()) {}

  KJ_DISALLOW_COPY_AND_MOVE(QueueImpl);

  // Consumer's Weak<QueueImpl> will be nullified automatically.
  ~QueueImpl() noexcept(false) = default;

  // Closes the queue. The close is forwarded on to all consumers.
  // If we are already closed or errored, do nothing here.
  void close(jsg::Lock& js) {
    if (state.isActive()) {
      // The controller has stopped visiting this queue, and settling one consumer's reads can
      // run a GC before the next consumer's reads are taken out.
      makePendingReadsStrong();
      // Keep pending BYOB handles alive through fan-out, but publish the terminal state first.
      auto ready KJ_UNUSED = kj::mv(state.requireActiveUnsafe());
      state.template transitionTo<Closed>();
#ifdef KJ_DEBUG
      isClosingOrErroring = true;
      KJ_DEFER(isClosingOrErroring = false);
#endif
      allConsumers.forEach([&](auto& consumer) { consumer.close(js); });
    }
  }

  // The amount of data the Queue needs until it is considered full.
  // The value can be zero or negative, in which case backpressure is
  // signaled on the queue.
  // If the queue is already closed or errored, return 0.
  inline ssize_t desiredSize() const {
    return state.isActive() ? highWaterMark - size() : 0;
  }

  // Errors the queue. The error is forwarded on to all consumers,
  // which will, in turn, reset their internal buffers and reject
  // all pending consume promises.
  // If we are already closed or errored, do nothing here.
  void error(jsg::Lock& js, jsg::JsValue reason) {
    if (state.isActive()) {
      // See close().
      makePendingReadsStrong();
      auto ready KJ_UNUSED = kj::mv(state.requireActiveUnsafe());
      state.template transitionTo<Errored>(reason.addRef(js));
#ifdef KJ_DEBUG
      isClosingOrErroring = true;
      KJ_DEFER(isClosingOrErroring = false);
#endif
      allConsumers.forEach([&](auto& consumer) { consumer.error(js, reason); });
    }
  }

  // Polls all known consumers to collect their current buffer sizes
  // so that the current queue size can be updated.
  // If we are already closed or errored, set totalQueueSize to zero.
  void maybeUpdateBackpressure() {
    totalQueueSize = 0;
    if (state.isActive()) {
      allConsumers.forEach(
          [&](auto& consumer) { totalQueueSize = kj::max(totalQueueSize, consumer.size()); });
    }
  }

  // Forwards the entry to all consumers (except skipConsumer if given).
  // For each consumer, the entry will be used to fulfill any pending consume operations.
  // If the entry type is byteOriented and has not been fully consumed by pending consume
  // operations, then any left over data will be pushed into the consumer's buffer.
  // Asserts if the queue is closed or errored.
  void push(
      jsg::Lock& js, jsg::IsolateRc<Entry> entry, kj::Weak<ConsumerImpl> skipConsumer = nullptr) {
    state.requireActiveUnsafe("The queue is closed or errored.");

    allConsumers.forEach([&](auto& consumer) {
      KJ_IF_SOME(skip, skipConsumer) {
        if (skip.get() == &consumer) {
          return;
        }
      }
      consumer.push(js, entry.addRef(js));
    });
    if constexpr (kj::isSameType<Self, ByteQueue>()) {
      // Publish to every branch before settlement can enqueue a later chunk.
      allConsumers.forEach([&](auto& consumer) { Self::drain(js, consumer.getWeak()); });
    }
  }

  // The current size of consumer with the most stored data.
  size_t size() const {
    return totalQueueSize;
  }

  size_t getConsumerCount() const {
    return allConsumers.size();
  }

  bool wantsRead() const {
    if (state.isActive()) {
      for (auto& consumer: allConsumers) {
        if (consumer.hasReadRequests()) return true;
      }
    }
    return false;
  }

  // Visits the consumers' pending reads, so a pending read stays alive while the controller that
  // can settle it is reachable, as in the spec, where the controller holds its stream. Every
  // stream holds its controller, so this also covers a reachable stream. The queue is the reads'
  // only visitor, since a handle visited from two parents is strong or traced depending on which
  // visited last. close(), error(), and a controller about to drop the queue call
  // makePendingReadsStrong() before the queue stops being visited.
  //
  // With the VALUE_QUEUE_VISITS_BUFFERED_VALUES autogate, a ValueQueue also visits the values
  // buffered in its consumers. A teed stream's consumers share buffered entries, so the queue is
  // their only visitor too, for the same reason. Every consumer holds the controller that owns
  // the queue, so the queue is visited while any consumer is reachable. makePendingReadsStrong()
  // also makes the buffered values strong, since consumers keep reading them after the queue is
  // gone.
  void visitForGc(jsg::GcVisitor& visitor) {
    allConsumers.forEach([&](auto& consumer) { consumer.visitPendingReads(visitor); });
  }

  // Makes the consumers' pending reads, and with the autogate their buffered values, strong, for a
  // queue about to stop being visited.
  void makePendingReadsStrong() {
    allConsumers.forEach([](auto& consumer) { consumer.makePendingReadsStrong(); });
  }

  // Specific queue implementations may provide additional state that is attached
  // to the Ready struct.
  kj::Maybe<State&> getState() KJ_LIFETIMEBOUND {
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      return ready;
    }
    return kj::none;
  }

  inline kj::StringPtr jsgGetMemoryName() const;
  inline size_t jsgGetMemorySelfSize() const;
  inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  struct Closed {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "closed"_kj;
  };
  struct Errored {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "errored"_kj;
    jsg::JsRef<jsg::JsValue> reason;
  };

  struct Ready final: public State {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "ready"_kj;
  };

  // State machine for QueueImpl:
  //   Ready -> Closed (close() called)
  //   Ready -> Errored (error() called)
  // Closed is terminal, Errored is implicitly terminal via ErrorState.
  using QueueState = StateMachine<TerminalStates<Closed>,
      ErrorState<Errored>,
      ActiveState<Ready>,
      Ready,
      Closed,
      Errored>;

  size_t highWaterMark;
  size_t totalQueueSize = 0;
  QueueState state;
  // The set of consumers attached to this queue. In the typical case this
  // will be a very small number (often just one or two), so we use SmallWeakVector to
  // optimize for that. This persists across state transitions so we can detach
  // consumers even after close()/error() transitions the queue to a terminal state.
  //
  // We store weak references to consumers to safely handle the case where a consumer is destroyed
  // during iteration (e.g., resolving a read request triggers JS that destroys another consumer in
  // the same queue). When iterating, we check if the weak reference is still valid.
  SmallWeakVector<ConsumerImpl> allConsumers;

#ifdef KJ_DEBUG
  // Debug flag to detect if addConsumer is called during close/error iteration.
  // This should never happen - it would indicate a bug in the streams implementation.
  bool isClosingOrErroring = false;
#endif

  void addConsumer(kj::Weak<ConsumerImpl> weakRef) {
    KJ_DASSERT(
        !isClosingOrErroring, "Cannot add a consumer while the queue is being closed or errored");
    allConsumers.add(kj::mv(weakRef));
  }

  void removeConsumer(ConsumerImpl& consumer) {
    allConsumers.removeAll([&consumer](auto& c) { return &c == &consumer; });
    maybeUpdateBackpressure();
  }

  friend Self;
  friend ConsumerImpl;
};

// Provides the underlying implementation shared by ByteQueue::Consumer and ValueQueue::Consumer
template <typename Self>
class ConsumerImpl final: public kj::PtrTarget {
 public:
  struct StateListener {
    virtual void onConsumerClose(jsg::Lock& js) WD_CONSUME = 0;
    virtual void onConsumerError(jsg::Lock& js, jsg::JsValue reason) WD_CONSUME = 0;
    // Called when the consumer has a pending read and needs data.
    // Returns true if the pull algorithm completed synchronously (meaning
    // more pumping might yield additional synchronous data), false if the
    // pull is async (promise pending) or no pull was needed.
    virtual bool onConsumerWantsData(jsg::Lock& js) WD_CONSUME = 0;
  };

  using QueueImpl = QueueImpl<Self>;

  // A simple utility to be allocated on any stack where consumer buffer data maybe consumed
  // or expanded. When the stack is unwound, it ensures the backpressure is appropriately
  // updated. Captures a weak ref to the consumer as there's a chance it'll be destroyed
  // while the scope is pending.
  struct UpdateBackpressureScope final {
    kj::Weak<ConsumerImpl<Self>> consumer;
    UpdateBackpressureScope(kj::Weak<ConsumerImpl> consumerRef): consumer(kj::mv(consumerRef)) {}
    ~UpdateBackpressureScope() noexcept(false) {
      KJ_IF_SOME(liveConsumer, consumer) {
        KJ_IF_SOME(q, liveConsumer->queue) {
          q->maybeUpdateBackpressure();
        }
      }
    }
    KJ_DISALLOW_COPY_AND_MOVE(UpdateBackpressureScope);
  };

  using ReadRequest = Self::ReadRequest;
  using Entry = Self::Entry;
  using QueueEntry = Self::QueueEntry;

  ConsumerImpl(
      kj::Weak<QueueImpl> queue, kj::Weak<ConsumerImpl::StateListener> stateListener = kj::none)
      : queue(kj::mv(queue)),
        state(ConsumerState::template create<Ready>()),
        stateListener(kj::mv(stateListener)) {
    KJ_IF_SOME(q, this->queue) {
      q->addConsumer(addWeakToThis());
    }
  }

  KJ_DISALLOW_COPY_AND_MOVE(ConsumerImpl);

  kj::Weak<ConsumerImpl> getWeak() {
    return addWeakToThis();
  }

  ~ConsumerImpl() noexcept(false) {
    // queue may be null if the queue was destroyed before this consumer
    // (e.g., during isolate teardown) or if cloned from a closed stream.
    // Remove ourselves while this PtrTarget is still live so removeConsumer can match us.
    KJ_IF_SOME(q, queue) {
      q->removeConsumer(*this);
    }
  }

  void cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue>) {
    // Already closed or errored - nothing to do.
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      // Settlement can release the reader and destroy this consumer.
      auto requests = extractPendingReads(ready);
      state.template transitionTo<Closed>();
      for (auto& request: requests) {
        request->resolveAsDone(js);
      }
    }
  }

  void close(jsg::Lock& js) {
    // If we are already closed or errored, then we do nothing here.
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      // If we are not already closing, enqueue a Close sentinel.
      if (!isClosing()) {
        ready.buffer.push_back(Close{});
      }

      // Then check to see if we need to drain pending reads and
      // update the state to Closed.
      return maybeDrainAndSetState(js);
    }
  }

  inline bool empty() const {
    return size() == 0;
  }

  void error(jsg::Lock& js, jsg::JsValue reason) {
    // If we are already closed or errored, then we do nothing here.
    // The new error doesn't matter.
    if (state.isActive()) {
      maybeDrainAndSetState(js, reason);
    }
  }

  void push(jsg::Lock& js, jsg::IsolateRc<Entry> entry) WD_CONSUME {
    // If the consumer is already closed or errored, then we do nothing here.
    // This can happen during iteration over consumers in QueueImpl::push() when
    // resolving a read request on one consumer triggers JavaScript code that
    // closes or errors another consumer in the same queue.
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      // If the consumer is already closing or the entry is empty, do nothing.
      // Also skip if queue is null (consumer cloned from closed stream).
      if (isClosing() || entry->getSize() == 0 || queue == nullptr) {
        return;
      }

      auto weak = addWeakToThis();
      UpdateBackpressureScope scope(weak);
      Self::handlePush(js, ready, weak, kj::mv(entry));
    }
  }

  void read(jsg::Lock& js, kj::Own<ReadRequest> request) {
    if (state.template is<Closed>()) {
      return request->resolveAsDone(js);
    }
    KJ_IF_SOME(errored, state.tryGetErrorUnsafe()) {
      return request->reject(js, errored.reason.getHandle(js));
    }
    auto& ready = state.requireActiveUnsafe();
    // Mutual exclusion with draining reads.
    if (ready.hasPendingDrainingRead) {
      auto err = js.typeError("Cannot call read while there is a pending draining read"_kj);
      return request->reject(js, err);
    }
    // handleRead may trigger the pull callback (via onConsumerWantsData), which
    // may synchronously call reader.cancel(). Cancel can destroy this ConsumerImpl
    // (ByteReadable::cancel sets state = kj::none). We must guard the subsequent
    // maybeDrainAndSetState call against use-after-free by taking a weak ref before
    // handleRead and checking if we're still alive after it returns.
    auto weak = addWeakToThis();
    Self::handleRead(js, ready, weak, queue, kj::mv(request));
    // Both read() and maybeDrainAndSetState() are void — no return value is lost.
    KJ_IF_SOME(self, weak) {
      consume(kj::mv(self))->maybeDrainAndSetState(js);
    }
  }

  void reset() {
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      UpdateBackpressureScope scope(addWeakToThis());
      ready.buffer.clear();
      ready.queueTotalSize = 0;
    }
  }

  // The current total calculated size of the consumer's internal buffer.
  size_t size() const {
    return state.whenActiveOr([](const Ready& ready) { return ready.queueTotalSize; }, 0ul);
  }

  void resolveRead(jsg::Lock& js, ReadRequest& req) {
    auto& ready = state.requireActiveUnsafe();
    KJ_REQUIRE(!ready.readRequests.empty());
    KJ_REQUIRE(&req == ready.readRequests.front().get());
    // Pop the request before resolving to ensure the request is fully owned locally.
    auto request = kj::mv(ready.readRequests.front());
    ready.readRequests.pop_front();
    request->resolve(js);
  }

  void resolveReadAsDone(jsg::Lock& js, ReadRequest& req) {
    auto& ready = state.requireActiveUnsafe();
    KJ_REQUIRE(!ready.readRequests.empty());
    KJ_REQUIRE(&req == ready.readRequests.front().get());
    // Pop the request before resolving to ensure the request is fully owned locally.
    auto request = kj::mv(ready.readRequests.front());
    ready.readRequests.pop_front();
    request->resolveAsDone(js);
  }

  void cloneTo(jsg::Lock& js, ConsumerImpl& other) {
    if (state.template is<Closed>()) {
      other.state.template transitionTo<Closed>();
      return;
    }
    KJ_IF_SOME(errored, state.tryGetErrorUnsafe()) {
      other.state.template transitionTo<Errored>(errored.reason.addRef(js));
      return;
    }
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      // We copy the buffered state but not the readRequests.
      auto& otherReady = KJ_REQUIRE_NONNULL(
          other.state.tryGetActiveUnsafe(), "The new consumer should not be closed or errored.");
      otherReady.queueTotalSize = ready.queueTotalSize;
      for (auto& item: ready.buffer) {
        KJ_SWITCH_ONEOF(item) {
          KJ_CASE_ONEOF(c, Close) {
            otherReady.buffer.push_back(Close{});
          }
          KJ_CASE_ONEOF(entry, QueueEntry) {
            otherReady.buffer.push_back(entry.clone(js));
          }
        }
      }
    }
  }

  bool hasReadRequests() const {
    return state.whenActiveOr(
        [](const Ready& ready) { return !ready.readRequests.empty(); }, false);
  }

  void cancelPendingReads(jsg::Lock& js, jsg::JsValue reason) {
    // Already closed or errored - nothing to do.
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      // Leave the live ring reusable if a callback acquires another reader.
      auto requests = extractPendingReads(ready);
      for (auto& request: requests) {
        request->reject(js, reason);
      }
    }
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    // Technically we shouldn't really have to GC visit the stored error here but there
    // should not be any harm in doing so.
    KJ_IF_SOME(errored, state.tryGetErrorUnsafe()) {
      visitor.visit(errored.reason);
    }
    // The buffer isn't visited here, because its entries can be shared with other consumers. The
    // pending reads, and with the autogate the buffered values, are visited by the queue; see
    // QueueImpl::visitForGc().
  }

  // True if the queue visits the values buffered in its consumers. Autogates are set once at
  // startup, so a buffered value is never left traced by a queue that stopped visiting it.
  static bool visitsBufferedValues() {
    if constexpr (kj::isSameType<Self, ValueQueue>()) {
      return util::Autogate::isEnabled(util::AutogateKey::VALUE_QUEUE_VISITS_BUFFERED_VALUES);
    } else {
      // A ByteQueue buffers bytes, not JavaScript values.
      return false;
    }
  }

  // A read promise reaches the reader that made it, and through it the stream, so a pending read
  // must be visited for a stream whose read never settles to be collected.
  // With the autogate, a buffered value that reaches its own stream must be visited too, or the
  // stream leaks. Only the queue calls this, so each entry has one visitor.
  void visitPendingReads(jsg::GcVisitor& visitor) {
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      visitor.visitAll(ready.readRequests);
      if (visitsBufferedValues()) {
        for (auto& item: ready.buffer) {
          KJ_IF_SOME(entry, item.template tryGet<QueueEntry>()) {
            // NOLINTNEXTLINE(jsg-shared-visit): only the queue visits entries, for all consumers.
            visitor.visit(*entry.entry);
          }
        }
      }
    }
  }

  void makePendingReadsStrong() {
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      for (auto& request: ready.readRequests) {
        request.makeStrong();
      }
      if (visitsBufferedValues()) {
        auto isolate = jsg::Lock::current().v8Isolate;
        for (auto& item: ready.buffer) {
          KJ_IF_SOME(entry, item.template tryGet<QueueEntry>()) {
            jsg::GcVisitor::makeStrong(isolate, *entry.entry);
          }
        }
      }
    }
  }

  inline kj::StringPtr jsgGetMemoryName() const;
  inline size_t jsgGetMemorySelfSize() const;
  inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  // A sentinel used in the buffer to signal that close() has been called.
  struct Close {};

  struct Closed {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "closed"_kj;
  };
  struct Errored {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "errored"_kj;
    jsg::JsRef<jsg::JsValue> reason;
  };
  struct Ready {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "ready"_kj;
    workerd::RingBuffer<kj::OneOf<QueueEntry, Close>, 16> buffer;
    // Each ReadRequest is heap-allocated because ByobRequest holds a reference to its associated
    // ReadRequest. Using RingBuffer directly would invalidate those references when the buffer
    // grows. By heap-allocating each ReadRequest, we ensure reference stability.
    workerd::RingBuffer<jsg::TracedOwn<ReadRequest>, 8> readRequests;
    size_t queueTotalSize = 0;
    // True if there is a pending draining read operation. Draining reads are mutually
    // exclusive with regular reads - read() will reject if this is true, and drainingRead()
    // will reject if there are pending readRequests.
    bool hasPendingDrainingRead = false;

    inline kj::StringPtr jsgGetMemoryName() const;
    inline size_t jsgGetMemorySelfSize() const;
    inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;
  };

  // State machine for ConsumerImpl:
  //   Ready -> Closed (close() called and drained)
  //   Ready -> Errored (error() called)
  // Closed is terminal, Errored is implicitly terminal via ErrorState.
  using ConsumerState = StateMachine<TerminalStates<Closed>,
      ErrorState<Errored>,
      ActiveState<Ready>,
      Ready,
      Closed,
      Errored>;

  kj::Weak<QueueImpl> queue;
  ConsumerState state;
  // StateListener callbacks may synchronously destroy the listener by transitioning the owning
  // stream. Always invoke callbacks by upgrading this weak pointer and immediately wrapping the
  // result in consume(kj::mv(listener)); do not call through the kj::Ptr directly.
  kj::Weak<ConsumerImpl::StateListener> stateListener;
  bool isClosing() {
    // Closing state is determined by whether there is a Close sentinel that has been
    // pushed into the end of Ready state buffer.
    return state.whenActiveOr([](Ready& ready) {
      return !ready.buffer.empty() && ready.buffer.back().template is<Close>();
    }, false);
  }

  // Extract all pending read requests from the ready state into a locally-owned vector.
  // This is used by maybeDrainAndSetState to take ownership of pending reads before
  // performing operations that may trigger V8 GC (resolve/reject calls use wrapOpaque
  // which does V8 allocations). Without this, GC could collect the ReadableStream that
  // owns this ConsumerImpl (through the ownership gap: QueueImpl only holds weak refs),
  // destroying the readRequests ring buffer while we're iterating it.
  static kj::Vector<jsg::TracedOwn<ReadRequest>> extractPendingReads(Ready& ready) {
    kj::Vector<jsg::TracedOwn<ReadRequest>> result(ready.readRequests.size());
    while (!ready.readRequests.empty()) {
      result.add(kj::mv(ready.readRequests.front()));
      ready.readRequests.pop_front();
    }
    return result;
  }

  void maybeDrainAndSetState(
      jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeReason = kj::none) WD_CONSUME {
    // If the state is already errored or closed then there is nothing to drain.
    KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
      UpdateBackpressureScope scope(addWeakToThis());
      KJ_IF_SOME(reason, maybeReason) {
        // If maybeReason != nullptr, then we are draining because of an error.
        // In that case, we want to reset/clear the buffer and reject any remaining
        // pending read requests using the given reason.

        auto pendingReads = extractPendingReads(ready);
        auto weak = addWeakToThis();
        state.template transitionTo<Errored>(reason.addRef(js));
        for (auto& request: pendingReads) {
          request->reject(js, reason);
        }
        // After the reject calls, `this` may have been destroyed by GC.
        // Use the weak ref to safely access members only if still alive.
        KJ_IF_SOME(self, weak) {
          KJ_IF_SOME(listener, consume(kj::mv(self))->stateListener) {
            consume(kj::mv(listener))->onConsumerError(js, reason);
            // After this point, we should not assume that this consumer can
            // be safely used at all. It's most likely the stateListener has
            // released it.
          }
        }
      } else {
        // Otherwise, if isClosing() is true...
        if (isClosing()) {
          // handleMaybeClose calls request->resolve(js), which performs V8 allocations
          // (wrapOpaque) that can trigger GC. GC can collect the ReadableStream that owns
          // *this (the ConsumerImpl) via the ownership gap (QueueImpl only holds weak refs to
          // consumers), freeing it while handleMaybeClose / this frame still hold raw Ready& /
          // ConsumerImpl& references. We must take a weak ref before calling handleMaybeClose
          // and check liveness after it returns.
          auto weak = addWeakToThis();
          if (!Self::handleMaybeClose(js, ready, weak)) {
            // handleMaybeClose may have freed *this via GC during resolve.
            if (weak == nullptr) return;
            // Buffered data or a reserved response still prevents the terminal transition.
            return;
          }

          // handleMaybeClose may have freed *this via GC during request->resolve(js)
          // (its V8 allocations can trigger collection). Re-check before touching any members.
          if (weak == nullptr) return;

          // Re-entry may have canceled or errored the consumer without destroying it.
          auto& self = weak.assertLive();
          if (!self.state.isActive()) return;
          auto& current = self.state.requireActiveUnsafe();
          KJ_ASSERT(self.empty());
          KJ_REQUIRE(current.buffer.size() == 1);  // Only the close sentinel remains.

          // Own the requests and publish Closed before settlement can enter JS.
          auto pendingReads = extractPendingReads(current);
          self.state.template transitionTo<Closed>();
          for (auto& request: pendingReads) {
            request->resolveAsDone(js);
          }
          // After the resolve calls, `this` may have been destroyed by GC.
          KJ_IF_SOME(self, weak) {
            KJ_IF_SOME(listener, consume(kj::mv(self))->stateListener) {
              consume(kj::mv(listener))->onConsumerClose(js);
              // After this point, we should not assume that this consumer can
              // be safely used at all. It's most likely the stateListener has
              // released it.
            }
          }
        }
      }
    }
  }

  friend Self::Consumer;
  friend Self;
};

// ============================================================================
// Value queue

class ValueQueue final {
 public:
  using ConsumerImpl = ConsumerImpl<ValueQueue>;
  using QueueImpl = QueueImpl<ValueQueue>;

  struct State {
    JSG_MEMORY_INFO(ValueQueue::State) {}
  };

  struct ReadRequest {
    jsg::Promise<ReadResult>::Resolver resolver;

    void resolveAsDone(jsg::Lock& js);
    void resolve(jsg::Lock& js, jsg::JsRef<jsg::JsValue> value);
    void reject(jsg::Lock& js, jsg::JsValue value);

    void visitForGc(jsg::GcVisitor& visitor) {
      visitor.visit(resolver);
    }

    JSG_MEMORY_INFO(ValueQueue::ReadRequest) {
      tracker.trackField("resolver", resolver);
    }
  };

  // A value queue entry consists of an arbitrary JavaScript value and a size that is
  // calculated by the size algorithm function provided in the stream constructor.
  class Entry: public kj::Refcounted {
   public:
    explicit Entry(jsg::JsRef<jsg::JsValue> value, size_t size);
    KJ_DISALLOW_COPY_AND_MOVE(Entry);

    JSG_NO_JS jsg::JsRef<jsg::JsValue> getValue(jsg::Lock& js);

    size_t getSize() const;

    void visitForGc(jsg::GcVisitor& visitor);

    JSG_MEMORY_INFO(ValueQueue::Entry) {
      tracker.trackField("value", value);
    }

   private:
    jsg::JsRef<jsg::JsValue> value;
    size_t size;
  };

  struct QueueEntry {
    jsg::IsolateRc<Entry> entry;
    JSG_NO_JS QueueEntry clone(jsg::Lock& js);

    JSG_MEMORY_INFO(ValueQueue::QueueEntry) {
      tracker.trackFieldWithSize("entry", entry->getSize());
    }
  };

  class Consumer final: public kj::PtrTarget {
   public:
    Consumer(ValueQueue& queue, kj::Weak<ConsumerImpl::StateListener> stateListener = nullptr);
    Consumer(
        kj::Weak<QueueImpl> queue, kj::Weak<ConsumerImpl::StateListener> stateListener = nullptr);
    Consumer(Consumer&&) = delete;
    Consumer(Consumer&) = delete;
    Consumer& operator=(Consumer&&) = delete;
    Consumer& operator=(Consumer&) = delete;

    void cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason);

    void close(jsg::Lock& js);

    bool empty();

    void error(jsg::Lock& js, jsg::JsValue reason);

    void read(jsg::Lock& js, kj::Own<ReadRequest> request);

    // Draining read for optimized pipe-to operations. Drains all currently buffered
    // data, pumps the controller for synchronously available data, and converts
    // all values to bytes. Values must be ArrayBuffer, ArrayBufferView, or string;
    // other types will error the stream.
    // Rejects if there are pending regular reads (mutual exclusion).
    // Regular read() will reject if there is a pending draining read.
    // The maxRead parameter is a soft limit - see ReadableStreamController::drainingRead.
    jsg::Promise<DrainingReadResult> drainingRead(jsg::Lock& js, size_t maxRead = kj::maxValue);

    void push(jsg::Lock& js, jsg::IsolateRc<Entry> entry);

    void reset();

    size_t size();

    kj::Own<Consumer> clone(
        jsg::Lock& js, kj::Weak<ConsumerImpl::StateListener> stateListener = nullptr);

    bool hasReadRequests();
    bool hasPendingDrainingRead();
    void cancelPendingReads(jsg::Lock& js, jsg::JsValue reason);

    void visitForGc(jsg::GcVisitor& visitor);

    inline kj::StringPtr jsgGetMemoryName() const;
    inline size_t jsgGetMemorySelfSize() const;
    inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

   private:
    ConsumerImpl impl;

    friend class ValueQueue;
  };

  explicit ValueQueue(size_t highWaterMark);

  void close(jsg::Lock& js);

  ssize_t desiredSize() const;

  void error(jsg::Lock& js, jsg::JsValue reason);

  void maybeUpdateBackpressure();

  void push(jsg::Lock& js, jsg::IsolateRc<Entry> entry);

  size_t size() const;

  size_t getConsumerCount();

  bool wantsRead() const;

  bool hasPartiallyFulfilledRead();

  void visitForGc(jsg::GcVisitor& visitor);

  // Makes pending reads strong, for a queue about to stop being visited.
  void makePendingReadsStrong();

  inline kj::StringPtr jsgGetMemoryName() const;
  inline size_t jsgGetMemorySelfSize() const;
  inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  jsg::IsolateRc<QueueImpl> impl;

  static void handlePush(jsg::Lock& js,
      ConsumerImpl::Ready& state,
      kj::Weak<ConsumerImpl> consumer,
      jsg::IsolateRc<Entry> entry);
  static void handleRead(jsg::Lock& js,
      ConsumerImpl::Ready& state,
      kj::Weak<ConsumerImpl> consumer,
      kj::Weak<QueueImpl> queue,
      kj::Own<ReadRequest> request);
  static bool handleMaybeClose(
      jsg::Lock& js, ConsumerImpl::Ready& state, kj::Weak<ConsumerImpl> consumer);

  friend ConsumerImpl;
};

// ============================================================================
// Byte queue

class ByteQueue final {
 public:
  using ConsumerImpl = ConsumerImpl<ByteQueue>;
  using QueueImpl = QueueImpl<ByteQueue>;

  class ByobRequest;

  struct ReadRequest final: public kj::PtrTarget {
    enum class Type { DEFAULT, BYOB };
    jsg::Promise<ReadResult>::Resolver resolver;
    // The reference here should be cleared when the ByobRequest is invalidated,
    // which happens either when respond(), respondWithNewView(), or invalidate()
    // is called, or when the ByobRequest is destroyed, whichever comes first.
    kj::Weak<ByobRequest> byobReadRequest;
    // Revocation must not expose another handle for the same read.
    bool nativeHandleIssued = false;
    // Enqueue may revoke the BYOB handle while its accepted response is being distributed.
    bool responseInProgress = false;

    struct PullInto {
      jsg::JsRef<jsg::JsArrayBufferView> view;
      size_t elementSize;
      size_t originalOffset;
      size_t filled = 0;
      // Remaining bytes needed; zero means a response is ready to settle.
      size_t atLeast = 1;
      Type type = Type::DEFAULT;

      JSG_MEMORY_INFO(ByteQueue::ReadRequest::PullInto) {
        tracker.trackField("view", view);
      }
    } pullInto;

    ReadRequest(jsg::Promise<ReadResult>::Resolver resolver, PullInto pullInto);
    ~ReadRequest() noexcept(false);
    kj::Weak<ReadRequest> getWeak() {
      return addWeakToThis();
    }

    void resolveAsDone(jsg::Lock& js);
    void resolve(jsg::Lock& js);
    void reject(jsg::Lock& js, jsg::JsValue value);

    kj::Own<ByobRequest> makeByobReadRequest(
        kj::Weak<ConsumerImpl> consumer, kj::Weak<QueueImpl> queue);

    void visitForGc(jsg::GcVisitor& visitor) {
      visitor.visit(resolver, pullInto.view);
    }

    JSG_MEMORY_INFO(ByteQueue::ReadRequest) {
      tracker.trackField("resolver", resolver);
      tracker.trackField("pullInto", pullInto);
    }
  };

  // The ByobRequest is essentially a handle to the ByteQueue::ReadRequest that can be given to a
  // ReadableStreamBYOBRequest object to fulfill the request using the BYOB API pattern.
  //
  // When isInvalidated() is false, respond() or respondWithNewView() can be called to fulfill
  // the BYOB read request. Once either of those are called, or once invalidate() is called,
  // the ByobRequest is no longer usable and should be discarded.
  class ByobRequest final: public kj::PtrTarget {
   public:
    ByobRequest(
        kj::Weak<ReadRequest> request, kj::Weak<ConsumerImpl> consumer, kj::Weak<QueueImpl> queue)
        : request(kj::mv(request)),
          consumer(kj::mv(consumer)),
          queue(kj::mv(queue)) {}

    KJ_DISALLOW_COPY_AND_MOVE(ByobRequest);

    ~ByobRequest() noexcept(false);

    inline ReadRequest& getRequest() {
      return request.assertLive();
    }

    bool respond(jsg::Lock& js, size_t amount);

    bool respondWithNewView(jsg::Lock& js, jsg::JsBufferSource view);

    // Disconnects this ByobRequest instance from the associated ByteQueue::ReadRequest.
    // The term "invalidate" is adopted from the streams spec for handling BYOB requests.
    void invalidate() WD_CONSUME;

    inline bool isInvalidated() const {
      return request == nullptr;
    }

    bool isResponding() const {
      return responding;
    }

    bool isPartiallyFulfilled();

    bool prepareView(jsg::Lock& js);

    size_t getAtLeast() const;

    kj::Maybe<jsg::JsUint8Array> getView(jsg::Lock& js);

    // Returns the byte length of the original underlying ArrayBuffer.
    size_t getOriginalBufferByteLength(jsg::Lock& js) const;

    // Returns the byte offset of the original view plus bytes filled.
    size_t getOriginalByteOffsetPlusBytesFilled() const;

    kj::Weak<ByobRequest> addWeakRef() {
      return addWeakToThis();
    }

    JSG_MEMORY_INFO(ByteQueue::ByobRequest) {}

   private:
    kj::Weak<ReadRequest> request;
    kj::Weak<ConsumerImpl> consumer;
    kj::Weak<QueueImpl> queue;
    bool responding = false;
  };

  struct State {
    // We use a ring buffer for pending BYOB read requests. Since we store kj::Own<ByobRequest>,
    // the actual ByobRequest objects are heap-allocated and won't be invalidated by buffer growth.
    workerd::RingBuffer<kj::Own<ByobRequest>, 8> pendingByobReadRequests;

    JSG_MEMORY_INFO(ByteQueue::State) {
      for (auto& request: pendingByobReadRequests) {
        tracker.trackField("pendingByobReadRequest", request);
      }
    }
  };

  // A byte queue entry consists of a jsg::JsBufferSource containing a non-zero-length
  // sequence of bytes. The size is determined by the number of bytes in the entry.
  class Entry: public kj::Refcounted {
   public:
    explicit Entry(jsg::Lock& js, jsg::JsBufferSource store);

    JSG_NO_JS kj::ArrayPtr<kj::byte> toArrayPtr(jsg::Lock& js);

    size_t getSize() const;

    void visitForGc(jsg::GcVisitor& visitor);

    JSG_MEMORY_INFO(ByteQueue::Entry) {
      tracker.trackField("store", store);
    }

   private:
    // Intentionally not visited by visitForGc: Entry is not reachable from JS;
    jsg::JsRef<jsg::JsBufferSource> store;  // NOLINT(jsg-visit-for-gc)

    // We can safely cache the size of the entry because the store is either
    // created by us or detached from JS. It cannot change size after the
    // entry is created. We will assert that as such in toArrayPtr().
    // We cache the offset also for assertion.
    size_t size;
    size_t offset;
  };

  struct QueueEntry {
    jsg::IsolateRc<Entry> entry;
    size_t offset;

    JSG_NO_JS QueueEntry clone(jsg::Lock& js);

    JSG_MEMORY_INFO(ByteQueue::QueueEntry) {
      tracker.trackFieldWithSize("entry", entry->getSize());
    }
  };

  class Consumer: public kj::PtrTarget {
   public:
    Consumer(ByteQueue& queue, kj::Weak<ConsumerImpl::StateListener> stateListener = nullptr);
    Consumer(
        kj::Weak<QueueImpl> queue, kj::Weak<ConsumerImpl::StateListener> stateListener = nullptr);
    Consumer(Consumer&&) = delete;
    Consumer(Consumer&) = delete;
    Consumer& operator=(Consumer&&) = delete;
    Consumer& operator=(Consumer&) = delete;

    void cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason);

    void close(jsg::Lock& js);

    bool empty() const;

    void error(jsg::Lock& js, jsg::JsValue reason);

    void read(jsg::Lock& js, kj::Own<ReadRequest> request);

    // Draining read for optimized pipe-to operations. Drains all currently buffered
    // data and pumps the controller for synchronously available data.
    // Returns bytes directly without conversion (data is already bytes).
    // Rejects if there are pending regular reads (mutual exclusion).
    // Regular read() will reject if there is a pending draining read.
    // The maxRead parameter is a soft limit - see ReadableStreamController::drainingRead.
    jsg::Promise<DrainingReadResult> drainingRead(jsg::Lock& js, size_t maxRead = kj::maxValue);

    void push(jsg::Lock& js, jsg::IsolateRc<Entry> entry);

    void reset();

    size_t size() const;

    kj::Own<Consumer> clone(
        jsg::Lock& js, kj::Weak<ConsumerImpl::StateListener> stateListener = nullptr);
    bool hasReadRequests();
    bool hasPendingDrainingRead();
    void cancelPendingReads(jsg::Lock& js, jsg::JsValue reason);

    void visitForGc(jsg::GcVisitor& visitor);

    inline kj::StringPtr jsgGetMemoryName() const;
    inline size_t jsgGetMemorySelfSize() const;
    inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

   private:
    ConsumerImpl impl;
  };

  explicit ByteQueue(size_t highWaterMark);

  void close(jsg::Lock& js);

  ssize_t desiredSize() const;

  void error(jsg::Lock& js, jsg::JsValue reason);

  void maybeUpdateBackpressure();

  void push(jsg::Lock& js, jsg::IsolateRc<Entry> entry);

  size_t size() const;

  size_t getConsumerCount();

  bool wantsRead() const;

  bool hasPartiallyFulfilledRead();

  // nextPendingByobReadRequest will be used to support the ReadableStreamBYOBRequest interface
  // that is part of ReadableByteStreamController. When user code calls the `controller.byobRequest`
  // API on a ReadableByteStreamController, they are going to get an instance of a
  // ReadableStreamBYOBRequest object. That object will own the `kj::Own<ByobReadRequest>` that
  // is returned here. User code could end up doing something silly like holding a reference to
  // that byobRequest long after it has been invalidated. We heap-allocate these just to allow
  // their lifespan to be attached to the ReadableStreamBYOBRequest object but internally they
  // will be disconnected as appropriate.
  kj::Maybe<kj::Own<ByobRequest>> nextPendingByobReadRequest(jsg::Lock& js);

  void visitForGc(jsg::GcVisitor& visitor);

  // Makes pending reads strong, for a queue about to stop being visited.
  void makePendingReadsStrong();

  inline kj::StringPtr jsgGetMemoryName() const;
  inline size_t jsgGetMemorySelfSize() const;
  inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  jsg::IsolateRc<QueueImpl> impl;

  static void handlePush(jsg::Lock& js,
      ConsumerImpl::Ready& state,
      kj::Weak<ConsumerImpl> consumer,
      jsg::IsolateRc<Entry> entry);
  enum class DrainMode { OPEN, CLOSING };

  static void drain(jsg::Lock& js,
      kj::Weak<ConsumerImpl> consumer,
      kj::Weak<ReadRequest> partialRead = nullptr,
      DrainMode mode = DrainMode::OPEN);
  static void invalidateReadRequests(ConsumerImpl& consumer);
  static void handleRead(jsg::Lock& js,
      ConsumerImpl::Ready& state,
      kj::Weak<ConsumerImpl> consumer,
      kj::Weak<QueueImpl> queue,
      kj::Own<ReadRequest> request);
  static bool handleMaybeClose(
      jsg::Lock& js, ConsumerImpl::Ready& state, kj::Weak<ConsumerImpl> consumer);

  friend ConsumerImpl;
  friend class Consumer;
  friend QueueImpl;
};

template <typename Self>
kj::StringPtr QueueImpl<Self>::jsgGetMemoryName() const {
  return "QueueImpl"_kjc;
}

template <typename Self>
size_t QueueImpl<Self>::jsgGetMemorySelfSize() const {
  return sizeof(QueueImpl<Self>);
}

template <typename Self>
void QueueImpl<Self>::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  KJ_IF_SOME(errored, state.tryGetErrorUnsafe()) {
    tracker.trackField("error", errored.reason);
  }
}

template <typename Self>
kj::StringPtr ConsumerImpl<Self>::jsgGetMemoryName() const {
  return "ConsumerImpl"_kjc;
}

template <typename Self>
size_t ConsumerImpl<Self>::jsgGetMemorySelfSize() const {
  return sizeof(ConsumerImpl<Self>);
}

template <typename Self>
void ConsumerImpl<Self>::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  KJ_IF_SOME(errored, state.tryGetErrorUnsafe()) {
    tracker.trackField("error", errored.reason);
  } else KJ_IF_SOME(ready, state.tryGetActiveUnsafe()) {
    tracker.trackField("inner", ready);
  }
}

template <typename Self>
kj::StringPtr ConsumerImpl<Self>::Ready::jsgGetMemoryName() const {
  return "ConsumerImpl::Ready"_kjc;
}

template <typename Self>
size_t ConsumerImpl<Self>::Ready::jsgGetMemorySelfSize() const {
  return sizeof(Ready);
}

template <typename Self>
void ConsumerImpl<Self>::Ready::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  for (auto& entry: buffer) {
    KJ_SWITCH_ONEOF(entry) {
      KJ_CASE_ONEOF(c, Close) {
        tracker.trackFieldWithSize("pendingClose", sizeof(Close));
      }
      KJ_CASE_ONEOF(e, QueueEntry) {
        tracker.trackField("entry", e);
      }
    }
  }

  for (auto& request: readRequests) {
    tracker.trackField("pendingRead", *request);
  }
}

kj::StringPtr ValueQueue::Consumer::jsgGetMemoryName() const {
  return "ValueQueue::Consumer"_kjc;
}

size_t ValueQueue::Consumer::jsgGetMemorySelfSize() const {
  return sizeof(ValueQueue::Consumer);
}

void ValueQueue::Consumer::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("impl", impl);
}

kj::StringPtr ValueQueue::jsgGetMemoryName() const {
  return "ValueQueue"_kjc;
}

size_t ValueQueue::jsgGetMemorySelfSize() const {
  return sizeof(ValueQueue);
}

void ValueQueue::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("impl", impl.get());
}

kj::StringPtr ByteQueue::Consumer::jsgGetMemoryName() const {
  return "ByteQueue::Consumer"_kjc;
}

size_t ByteQueue::Consumer::jsgGetMemorySelfSize() const {
  return sizeof(ByteQueue::Consumer);
}

void ByteQueue::Consumer::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("impl", impl);
}

kj::StringPtr ByteQueue::jsgGetMemoryName() const {
  return "ByteQueue"_kjc;
}

size_t ByteQueue::jsgGetMemorySelfSize() const {
  return sizeof(ByteQueue);
}

void ByteQueue::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("impl", impl.get());
}

}  // namespace workerd::api
