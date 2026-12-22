// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "abort-signal-handle.h"

#include "worker-rpc.h"

#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.capnp.h>

#include <capnp/message.h>
#include <kj/async.h>

namespace workerd::api {

// A wrapper for the AbortTrigger jsrpc client.
class AbortTriggerRpcClient final {
 public:
  AbortTriggerRpcClient(rpc::AbortTrigger::Client&& client): client(kj::mv(client)) {}

  kj::Promise<void> abort(kj::ArrayPtr<const kj::byte> reason) {
    auto req = client.abortRequest(capnp::MessageSize{reason.size() / sizeof(capnp::word) + 8, 0});
    auto field = req.initReason();
    field.setV8Serialized(reason);
    return req.sendIgnoringResult();
  }

 private:
  rpc::AbortTrigger::Client client;
};

namespace {

// Data released by a jsg::Serializer. Its buffer's capacity can exceed data.size().
struct SerializedBytes {
  kj::Array<kj::byte> data;
  size_t capacity;
};

size_t getOwnedBytes(const SerializedBytes& bytes) {
  return bytes.capacity;
}

// An exception derived from a JavaScript value carries the value twice, stringified in its
// description and serialized in a detail.
size_t getOwnedBytes(const kj::Exception& exception) {
  size_t size = exception.getDescription().size() + exception.getRemoteTrace().size();
  for (auto& detail: exception.getDetails()) {
    size += detail.value.size();
  }
  return size;
}

// One copy of an abort's payload, shared by its deliveries. Deliveries to an idle actor wait in its
// queue for its next request (see DeleteQueue::scheduleAction()), so the copy counts as external
// memory.
template <typename T>
class SharedAbortPayload final: public kj::AtomicRefcounted {
 public:
  SharedAbortPayload(jsg::Lock& js, T value)
      : value(kj::mv(value)),
        externalMemory(js.getExternalMemoryAdjustment(getOwnedBytes(this->value))) {}

  const T value;

 private:
  jsg::ExternalMemoryAdjustment externalMemory;
};

using SerializedAbortReason = SharedAbortPayload<SerializedBytes>;

// Serializes an abort reason for a signal's RPC clones.
//
// Per the DOM spec, signaling abort must never throw. If the reason cannot be structured-cloned
// (e.g. a function, Symbol, RpcTarget, or an object whose getter throws), the remote clones
// receive a fresh DataCloneError instead. We construct a new error rather than re-serializing
// whatever `serialize()` threw, since a user getter can throw an unserializable value too. We
// also pass an explicit stack string so serializing the fallback does not trigger lazy stack
// formatting, which would run any Error.prepareStackTrace hook installed by the worker.
SerializedBytes serializeAbortReason(jsg::Lock& js, kj::Maybe<jsg::JsValue> reason) {
  auto serialize = [&js](kj::Maybe<jsg::JsValue> value) {
    jsg::Serializer ser(js);
    KJ_IF_SOME(v, value) {
      ser.write(js, v);
    }
    auto released = ser.release();
    return SerializedBytes{.data = kj::mv(released.data), .capacity = released.dataCapacity};
  };
  return js.tryCatch([&]() { return serialize(reason); }, [&](jsg::Value) {
    auto message = "The abort reason could not be serialized."_kj;
    return serialize(jsg::JsValue(js.domException(
        kj::str("DataCloneError"), kj::str(message), kj::str("DataCloneError: ", message))));
  });
}

kj::Promise<void> abortRpcClientTask(
    IoContext& ioContext, AbortTriggerRpcClient& client, kj::Arc<SerializedAbortReason> reason) {
  KJ_IF_SOME(outputLocks, ioContext.waitForOutputLocksIfNecessary()) {
    co_await outputLocks;
  }
  co_await client.abort(reason->value.data);
}

// Sends the serialized abort reason to one RPC clone as a task on the current IoContext,
// which must be the context that owns the client.
void sendAbortToRpc(IoOwn<AbortTriggerRpcClient> client, kj::Arc<SerializedAbortReason> reason) {
  auto& ioContext = IoContext::current();
  // Dereference the IoOwn here, while the owning context is known to be current; the task
  // keeps the client alive by holding the IoOwn as an attachment.
  auto& clientRef = *client;
  ioContext.addTask(
      abortRpcClientTask(ioContext, clientRef, kj::mv(reason)).attach(kj::mv(client)));
}

// Takes a cell's slot content, leaving the slot empty. Callers must use the taken value
// only after this returns, i.e. after the cell's mutex has been released.
template <typename T>
kj::Maybe<T> take(const kj::MutexGuarded<kj::Maybe<T>>& slot) {
  auto lock = slot.lockExclusive();
  auto value = kj::mv(*lock);
  *lock = kj::none;
  return value;
}

// Reclaims registration cells whose consumer is gone (slot already cleared) or whose owning
// IoContext has been destroyed (the slot content could never be used anyway; clearing it
// here is safe from any thread because dropping an IoOwn on a defunct context is a no-op and
// abort actions capture nothing needing the owner). Called on registration paths so that
// growth on a long-lived signal is bounded by its live registrations. `slotOf` maps a cell
// to its guarded slot.
template <typename T, typename SlotOf>
void sweepCells(kj::Vector<kj::Arc<T>>& cells, SlotOf slotOf) {
  size_t dst = 0;
  for (size_t i = 0; i < cells.size(); i++) {
    bool dead = [&]() {
      auto lock = slotOf(*cells[i]).lockExclusive();
      if (*lock == kj::none) {
        return true;
      }
      if (cells[i]->executor.isTargetDestroyed()) {
        *lock = kj::none;
        return true;
      }
      return false;
    }();
    if (!dead) {
      if (dst != i) {
        cells[dst] = kj::mv(cells[i]);
      }
      ++dst;
    }
  }
  cells.truncate(dst);
}

}  // namespace

jsg::Ref<AbortSignalHandle> AbortSignalHandle::receive(
    jsg::Lock& js, RpcDeserializerExternalHandler& externalHandler) {
  auto handle = js.alloc<AbortSignalHandle>();

  auto& ioctx = IoContext::current();

  auto reader = externalHandler.read();
  KJ_REQUIRE(reader.isAbortSignal(), "external table slot type does't match serialization tag");

  // The AbortSignalImpl will receive any remote triggerAbort requests and fulfill the promise with
  // the reason for abort.
  auto resolvedSignal = ioctx.getExternalPusher()->unwrapAbortSignal(reader.getAbortSignal());

  handle->rpcReceiverContext = ioctx.getCrossContextExecutor();
  handle->rpcAbortPromise = ioctx.addObject(kj::heap(kj::mv(resolvedSignal.signal)));
  handle->pendingReason = kj::mv(resolvedSignal.reason);

  return handle;
}

kj::Own<void> AbortSignalHandle::addAbortAction(jsg::Lock& js,
    JsAbortSignal& signal,
    kj::Function<void(jsg::Lock&, const kj::Exception&)> action) {
  // The RAII registration handle. Clearing the cell's slot is the only thing it does, which
  // makes it safe to drop from any thread; the emptied cell itself is removed from the
  // handle by a later sweep under the isolate lock.
  class Registration final {
   public:
    Registration(kj::Arc<RegistrationCell> cell): cell(kj::mv(cell)) {}
    ~Registration() noexcept(false) {
      *cell->action.lockExclusive() = kj::none;
    }
    KJ_DISALLOW_COPY_AND_MOVE(Registration);

   private:
    kj::Arc<RegistrationCell> cell;
  };

  // Abort actions observe aborts, including ones arriving over RPC for a deserialized
  // signal; this is the single arming point for every native registration path (wrap(),
  // newCanceler(), and direct callers alike).
  subscribeToRpcAbort(js, signal);

  auto& ioContext = IoContext::current();

  sweepCells(nativeRegistrations, [](auto& cell) -> auto& { return cell.action; });

  auto cell = kj::arc<RegistrationCell>(ioContext.getCrossContextExecutor(), kj::mv(action));
  nativeRegistrations.add(cell.addRef());
  return kj::heap<Registration>(kj::mv(cell));
}

kj::Own<void> AbortSignalHandle::registerPendingCancellation(
    jsg::Lock& js, JsAbortSignal& signal, ReleasingCanceler& canceler) {
  // Capturing by reference is safe: the returned handle guarantees the action never runs
  // once the handle has been destroyed, and holders destroy the handle before the canceler.
  return addAbortAction(js, signal,
      [&canceler](jsg::Lock& js, const kj::Exception& exception) { canceler.cancel(exception); });
}

void AbortSignalHandle::addRpcClone(
    jsg::Lock& js, JsAbortSignal& signal, RpcSerializerExternalHandler& externalHandler) {
  auto triggerCap = [&]() -> rpc::AbortTrigger::Client {
    auto pipeline = externalHandler.getExternalPusher()
                        .pushAbortSignalRequest(capnp::MessageSize{2, 0})
                        .sendForPipeline();

    externalHandler.write(
        [signal = pipeline.getSignal()](rpc::JsValue::External::Builder builder) mutable {
      builder.setAbortSignal(kj::mv(signal));
    });

    return pipeline.getTrigger();
  }();

  auto& ioContext = IoContext::current();

  sweepCells(rpcRegistrations, [](auto& cell) -> auto& { return cell.client; });

  // Keep track of every AbortSignal cloned from this one.
  // If the signal aborts, each clone will be informed.
  rpcRegistrations.add(kj::arc<RpcRegistration>(ioContext.getCrossContextExecutor(),
      ioContext.createObject<AbortTriggerRpcClient>(kj::mv(triggerCap))));

  // If the signal was itself received over RPC, it only starts listening for remote aborts once
  // someone observes it. Forwarding or returning it creates a new clone that depends on the
  // signal to propagate the abort, so start the subscription now just as adding a listener does.
  subscribeToRpcAbort(js, signal);
}

void AbortSignalHandle::runNativeSteps(
    jsg::Lock& js, const kj::Exception& exception, kj::Maybe<jsg::JsValue> reason) {
  // Native cancellations (canceler-wrapped promises and abort actions). Each registration runs in
  // the IoContext that created it: synchronously if that context is the current one, otherwise
  // deferred as addAbortAction() describes -- or dropped, if that context is already gone (in which
  // case everything it wanted to cancel died with it). Taking the vector up front makes this safe
  // against re-entrant registration.
  //
  // A deferred delivery does not take the action with it: it re-takes the cell's slot on arrival
  // in the owning context, so that a consumer (and the references its action captures) that went
  // away in the meantime reliably turns the delivery into a no-op. The deferred deliveries share
  // one copy of the exception.
  auto cells = kj::mv(nativeRegistrations);
  kj::Maybe<kj::Arc<SharedAbortPayload<kj::Exception>>> deferredException;
  for (auto& cell: cells) {
    if (cell->executor.isCurrent()) {
      KJ_IF_SOME(action, take(cell->action)) {
        action(js, exception);
      }
    } else {
      if (deferredException == kj::none) {
        deferredException = kj::arc<SharedAbortPayload<kj::Exception>>(js, exception.clone());
      }
      cell->executor.tryExecute(
          [cell = cell.addRef(), ex = KJ_ASSERT_NONNULL(deferredException).addRef()](
              jsg::Lock& js) mutable {
        KJ_IF_SOME(action, take(cell->action)) {
          action(js, ex->value);
        }
      });
    }
  }

  // Dispatch to RPC clients, with the same per-registration routing and re-take.
  if (!rpcRegistrations.empty()) {
    auto regs = kj::mv(rpcRegistrations);

    // Serialize the reason once, for all the clones to share.
    auto serialized = kj::arc<SerializedAbortReason>(js, serializeAbortReason(js, reason));

    for (auto& reg: regs) {
      if (reg->executor.isCurrent()) {
        KJ_IF_SOME(client, take(reg->client)) {
          sendAbortToRpc(kj::mv(client), serialized.addRef());
        }
      } else {
        reg->executor.tryExecute(
            [reg = reg.addRef(), serialized = serialized.addRef()](jsg::Lock& js) mutable {
          KJ_IF_SOME(client, take(reg->client)) {
            sendAbortToRpc(kj::mv(client), kj::mv(serialized));
          }
        });
      }
    }
  }
}

bool AbortSignalHandle::isRpcReceiverContextCurrent() {
  KJ_IF_SOME(executor, rpcReceiverContext) {
    return executor.isCurrent();
  }
  return false;
}

bool AbortSignalHandle::hasPendingReason() {
  KJ_IF_SOME(pr, pendingReason) {
    if (pr->deliveryPending.load(std::memory_order_acquire)) {
      return false;
    }
    return *pr->value.lockShared() != nullptr;
  }

  return false;
}

kj::Maybe<jsg::JsValue> AbortSignalHandle::deserializePendingReason(jsg::Lock& js) {
  KJ_IF_SOME(pr, pendingReason) {
    if (pr->deliveryPending.load(std::memory_order_acquire)) {
      return kj::none;
    }

    KJ_IF_SOME(r, deserializedReason) {
      return r.getHandle(js);
    }

    // Copy the pending state out under the mutex; the JS work below then runs without
    // holding it. (The box is written at most once, by the receiving request; it may be read
    // from any context.)
    auto pending = [&]() -> kj::Maybe<ExternalPusherImpl::PendingAbortReason> {
      auto lock = pr->value.lockShared();
      if (*lock == nullptr) {
        // pendingReason not initialized. This means abort wasn't yet triggered.
        return kj::none;
      }
      KJ_SWITCH_ONEOF(*lock) {
        KJ_CASE_ONEOF(v8Serialized, kj::Array<kj::byte>) {
          return ExternalPusherImpl::PendingAbortReason(kj::heapArray<kj::byte>(v8Serialized));
        }
        KJ_CASE_ONEOF(exception, kj::Exception) {
          return ExternalPusherImpl::PendingAbortReason(exception.clone());
        }
      }
      KJ_UNREACHABLE;
    }();

    KJ_IF_SOME(p, pending) {
      auto value = [&]() -> jsg::JsValue {
        KJ_SWITCH_ONEOF(p) {
          KJ_CASE_ONEOF(v8Serialized, kj::Array<kj::byte>) {
            jsg::Deserializer des(js, v8Serialized);
            return des.readValue(js);
          }
          KJ_CASE_ONEOF(exception, kj::Exception) {
            return js.exceptionToJsValue(kj::mv(exception)).getHandle(js);
          }
        }
        KJ_UNREACHABLE;
      }();
      deserializedReason = value.addRef(js);
      return kj::mv(value);
    }
  }

  return kj::none;
}

void AbortSignalHandle::subscribeToRpcAbort(jsg::Lock& js, JsAbortSignal& signal) {
  // For an AbortSignal received over RPC, the first time someone registers an event on the signal,
  // we want to arrange to awaitIo() for the underlying RPC signal. If no one is actually listening,
  // though, we don't want to awaitIo() since it blocks hibernation in actors.

  if (rpcAbortPromise == kj::none) {
    // Not an RPC-received signal, or the subscription is already armed.
    return;
  }

  if (!isRpcReceiverContextCurrent()) {
    // Only the context that deserialized the signal can arm the subscription -- it owns the
    // underlying promise -- but a signal retained across requests may see registrations from
    // other contexts. Ask the receiving context to arm on its next turn. The queued action
    // captures only weak references, which are safe to destroy from any thread should that
    // context be torn down without draining its queue. If the context is already gone, the
    // request is dropped: no delivery is possible anymore, though the abort itself stays
    // observable through the pending-reason box (see docs/reference/detail/abort-signal.md).
    if (!rpcSubscriptionRequested) {
      KJ_IF_SOME(executor, rpcReceiverContext) {
        rpcSubscriptionRequested =
            executor.tryExecute([weakSignal = signal.getWeakRef(js), weakSelf = JSG_THIS_WEAK(js)](
                                    jsg::Lock& js) mutable {
          // The signal holds its handle, so the handle is alive whenever the signal is.
          KJ_IF_SOME(s, weakSignal.tryAddRef(js)) {
            KJ_IF_SOME(self, weakSelf.tryAddRef(js)) {
              self->subscribeToRpcAbort(js, s);
            }
          }
        });
      }
    }
    return;
  }

  KJ_IF_SOME(promise, rpcAbortPromise) {
    // Only suppress synchronous reads of pendingReason if no remote abort has already arrived;
    // otherwise signal.aborted would briefly flip from true back to false until awaitIo() runs.
    kj::Maybe<PendingReason::DeliveryGuard> deliveryGuard;
    if (!hasPendingReason()) {
      KJ_IF_SOME(pr, pendingReason) {
        deliveryGuard = PendingReason::DeliveryGuard(pr.addRef());
      }
    }

    IoContext::current().awaitIo(js, kj::mv(*promise),
        [self = JSG_THIS, signal = signal.addRef(js), guard = kj::mv(deliveryGuard)](
            jsg::Lock& js) mutable {
      guard = kj::none;
      KJ_IF_SOME(r, self->deserializePendingReason(js)) {
        signal.triggerAbort(js, r);
      }
      self->pendingReason = kj::none;
      self->deserializedReason = kj::none;
    });

    rpcAbortPromise = kj::none;
  }
}

bool AbortSignalHandle::holdsNativeState() const {
  return !nativeRegistrations.empty() || !rpcRegistrations.empty() ||
      rpcReceiverContext != kj::none || rpcSubscriptionRequested || rpcAbortPromise != kj::none ||
      pendingReason != kj::none;
}

int AbortSignalHandle::getNativeRegistrationCount() const {
  return static_cast<int>(nativeRegistrations.size() + rpcRegistrations.size());
}

void AbortSignalHandle::dropRpcTriggers() {
  rpcRegistrations.clear();
}

kj::Maybe<const kj::Exception&> AbortSignalHandle::getException() const {
  return exception;
}

void AbortSignalHandle::setException(kj::Exception value) {
  exception = kj::mv(value);
}

void AbortSignalHandle::clearException() {
  exception = kj::none;
}

kj::Maybe<kj::Own<jsg::Wrappable>> AbortSignalHandle::snapshotClone() const {
  if (holdsNativeState()) {
    return kj::none;
  }
  auto clone = kj::refcounted<AbortSignalHandle>();
  KJ_IF_SOME(e, exception) {
    clone->exception = e.clone();
  }
  return ownAsWrappable(kj::mv(clone));
}

void AbortSignalHandle::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("deserializedReason", deserializedReason);
  tracker.trackFieldWithSize(
      "nativeRegistrations", nativeRegistrations.size() * sizeof(kj::Arc<RegistrationCell>));
}

void AbortSignalHandle::visitForGc(jsg::GcVisitor& visitor) {
  visitor.visit(deserializedReason);
}

}  // namespace workerd::api
