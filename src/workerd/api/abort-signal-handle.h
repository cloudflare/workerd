// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/js-abort-signal.h>
#include <workerd/io/external-pusher.h>
#include <workerd/io/io-own.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/canceler.h>

#include <kj/function.h>
#include <kj/mutex.h>
#include <kj/vector.h>

namespace workerd::api {

class AbortTriggerRpcClient;
class RpcDeserializerExternalHandler;
class RpcSerializerExternalHandler;

// The native side of an AbortSignal: the native consumers and RPC clones to notify when the signal
// aborts, and, for a signal received over RPC, the subscription through which the abort arrives.
// A signal makes one when it first needs it (a native registration, serialization, or
// deserialization of a live signal), so a signal that only JavaScript uses never has one.
//
// Under the TS_ABORT_SIGNAL autogate, the signal is the TypeScript AbortSignal
// (src/per_isolate/abort/), which keeps the handle's wrapper under a V8-private key, and the
// handle also holds the exception native consumers see once the signal has aborted with a reason.
// Such an abort then makes one, to keep the exception: the exception is derived from the reason
// when the signal aborts, which can run the reason's getters, and AbortSignal.any() adopts it
// rather than deriving it again. An abort without a reason makes none, since its exception is
// always the same.
//
// The handle does not refer to its signal: the methods that need it take it as an argument. An
// armed RPC subscription holds the signal strongly until the abort arrives, as it must, so that
// the abort still reaches the signal's dependents (AbortSignal.any()) when nothing else refers to
// the signal.
//
// See docs/reference/detail/abort-signal.md for the model.
class AbortSignalHandle final: public jsg::Object {
 public:
  using PendingReason = ExternalPusherImpl::PendingAbortReasonBox;

  AbortSignalHandle() = default;

  // Reads a live signal's subscription from the next external slot of an RPC message. Requires the
  // receiving IoContext to be current.
  static jsg::Ref<AbortSignalHandle> receive(
      jsg::Lock& js, RpcDeserializerExternalHandler& externalHandler);

  // Registers a native callback, as AbortSignal::addAbortAction() describes, and arms the RPC
  // subscription. The caller has checked that `signal` can abort and has not aborted.
  kj::Own<void> addAbortAction(jsg::Lock& js,
      JsAbortSignal& signal,
      kj::Function<void(jsg::Lock&, const kj::Exception&)> action);

  // An abort action that cancels `canceler` with the abort exception. The returned registration
  // must be destroyed before the canceler (see AbortSignal::Cancellation).
  kj::Own<void> registerPendingCancellation(
      jsg::Lock& js, JsAbortSignal& signal, ReleasingCanceler& canceler);

  // Pushes a new clone of `signal` to the receiver of the RPC message being written, and keeps its
  // trigger, to abort the clone when `signal` aborts. Arms the RPC subscription, so that a signal
  // received over RPC relays its abort to the new clone. Requires the IoContext that writes the
  // message to be current.
  void addRpcClone(
      jsg::Lock& js, JsAbortSignal& signal, RpcSerializerExternalHandler& externalHandler);

  // The native part of the abort steps, between the abort algorithms and the 'abort' event: runs
  // the native registrations, each in its own IoContext, then sends `reason` to the RPC clones.
  // Takes both lists first, so a registration made while they run is not run.
  void runNativeSteps(
      jsg::Lock& js, const kj::Exception& exception, kj::Maybe<jsg::JsValue> reason);

  // Whether an abort reason has arrived over RPC, readable synchronously. While an RPC delivery is
  // armed, the reason stays hidden until the delivery runs the signal's abort steps.
  bool hasPendingReason();

  // The abort reason that arrived over RPC, deserialized once and then returned again, so repeated
  // reads give the same object. kj::none if none has arrived, or while it is hidden.
  kj::Maybe<jsg::JsValue> deserializePendingReason(jsg::Lock& js);

  // Arms the RPC subscription of a signal received over RPC, if it is not armed yet: once the
  // abort arrives, `signal` aborts with its reason. Only the receiving IoContext can arm it; from
  // any other context, the request is queued on that one, once.
  void subscribeToRpcAbort(jsg::Lock& js, JsAbortSignal& signal);

  // Whether the handle holds anything that a startup snapshot cannot carry: registrations, RPC
  // clones or RPC receiver state.
  bool holdsNativeState() const;

  // The native registration cells (live, or empty and awaiting a sweep) plus the RPC clones.
  int getNativeRegistrationCount() const;

  // Drops the RPC clones' triggers, so the clones never abort.
  void dropRpcTriggers();

  // The exception native consumers see once the signal has aborted, under TS_ABORT_SIGNAL only.
  // Recorded when the signal aborts, or, for an abort that starts natively, just before
  // (JsAbortSignal::triggerAbort()).
  kj::Maybe<const kj::Exception&> getException() const;
  void setException(kj::Exception exception);
  void clearException();

  JSG_RESOURCE_TYPE(AbortSignalHandle) {
    // Never exposed to user code.
    JSG_TS_OVERRIDE(type AbortSignalHandle = never);
  }

  // A startup snapshot carries a handle that holds nothing but the exception. Registrations, RPC
  // clones and RPC receiver state belong to the process, so a handle that holds any of them is
  // not cloned.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override;

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  // One native abort action, shared between the signal and one consumer. The action is invoked at
  // most once, only ever in its owning IoContext (synchronously if the abort is triggered there;
  // otherwise as addAbortAction() describes), always under the isolate lock, and never again after
  // the consumer's RAII handle clears the slot. Because the handle is held by (or attached to)
  // objects the owning request destroys, an IoContext teardown reclaims the action without ever
  // touching the signal; the signal side retains only this trivial shell until swept.
  //
  // The action slot is taken under the mutex and invoked after unlocking. A cross-context abort
  // does not take the slot; it schedules a task in the owning context that re-takes it on arrival
  // -- so a consumer that goes away in the meantime reliably turns the delivery into a no-op.
  struct RegistrationCell final: public kj::AtomicRefcounted {
    RegistrationCell(
        IoCrossContextExecutor executor, kj::Function<void(jsg::Lock&, const kj::Exception&)> fn)
        : executor(kj::mv(executor)) {
      *action.lockExclusive() = kj::mv(fn);
    }

    // Routes the action into the owning IoContext and answers "is that context current / still
    // alive?". Immutable, so it is also usable for sweeping after the slot is cleared.
    const IoCrossContextExecutor executor;

    kj::MutexGuarded<kj::Maybe<kj::Function<void(jsg::Lock&, const kj::Exception&)>>> action;
  };

  // Cells are appended on registration and taken wholesale when the signal aborts. Cells whose
  // action has been cleared (consumer done, or its IoContext torn down) or whose owning context is
  // gone are swept on the next registration; this bounds growth for long-lived signals used across
  // many requests. Holds no JS heap references (weak refs at most), so no GC visitation is needed.
  kj::Vector<kj::Arc<RegistrationCell>> nativeRegistrations;

  // -------------------------------------------------------------
  // RPC client functionality. Used if the signal was serialized.

  // One serialized clone of the signal, to be notified when the signal is triggered. The client is
  // owned by the IoContext in which the signal was serialized -- a signal shared across requests
  // may hold registrations from several -- and abort delivery is routed into that context like a
  // native registration, re-taking the slot on arrival. There is no consumer-side RAII handle: the
  // slot is reclaimed when the signal aborts, when a sweep finds the owning context destroyed, or
  // when the signal itself is destroyed. Dropping the client without calling abort() leaves the
  // clone unaborted forever.
  struct RpcRegistration final: public kj::AtomicRefcounted {
    RpcRegistration(IoCrossContextExecutor executor, IoOwn<AbortTriggerRpcClient> client)
        : executor(kj::mv(executor)) {
      *this->client.lockExclusive() = kj::mv(client);
    }

    const IoCrossContextExecutor executor;
    kj::MutexGuarded<kj::Maybe<IoOwn<AbortTriggerRpcClient>>> client;
  };
  kj::Vector<kj::Arc<RpcRegistration>> rpcRegistrations;

  // ---------------------------------------------------------------
  // RPC server functionality. Used if the signal was deserialized.

  // Identifies the IoContext that deserialized the signal, which owns rpcAbortPromise below. Only
  // that context can arm the RPC subscription (subscribeToRpcAbort); arming requested from any
  // other context is routed here via tryExecute(), or dropped if the receiving context is already
  // gone.
  kj::Maybe<IoCrossContextExecutor> rpcReceiverContext;
  bool isRpcReceiverContextCurrent();

  // Whether a request to arm the RPC subscription has been queued on rpcReceiverContext. Queued
  // only once, so registrations can't pile requests up on an idle actor; it arms the subscription
  // unless the context is aborted or destroyed, or its idle actor's onHibernate event drops it,
  // first.
  bool rpcSubscriptionRequested = false;

  // A promise that is fulfilled if an abort() message is received over RPC.
  kj::Maybe<IoOwn<kj::Promise<void>>> rpcAbortPromise;

  // The box through which a serialized abort reason arrives. The abort reason is required in
  // asynchronous event handlers as well as synchronous methods like getReason(), so both sync and
  // async paths check this value. It is written by the receiving request's RPC machinery and
  // readable -- under its mutex -- from any context, except while an awaitIo() delivery is armed on
  // an unaborted signal (`PendingReason::deliveryPending`), during which synchronous reads wait for
  // the delivery callback to run the signal's abort (or clear automatically on IoContext teardown).
  kj::Maybe<kj::Arc<PendingReason>> pendingReason;

  // The reason from `pendingReason`, once deserialized. Cleared with it.
  kj::Maybe<jsg::JsRef<jsg::JsValue>> deserializedReason;

  // See getException().
  kj::Maybe<kj::Exception> exception;

  void visitForGc(jsg::GcVisitor& visitor);
};

}  // namespace workerd::api

// The handle is a resource type under TS_ABORT_SIGNAL, whose signals hold its wrapper.
#define EW_ABORT_SIGNAL_HANDLE_ISOLATE_TYPES api::AbortSignalHandle
