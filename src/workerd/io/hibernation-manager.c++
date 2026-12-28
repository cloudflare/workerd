// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "hibernation-manager.h"

#include "io-channels.h"
#include "io-context.h"

#include <workerd/util/uuid.h>

#include <kj/common.h>

namespace workerd {

HibernationManagerImpl::EventRegistry& HibernationManagerImpl::getEventRegistry() {
  static const kj::EventLoopLocal<EventRegistry> registry;
  return *registry;
}

HibernationManagerImpl::LegacyConnection::LegacyConnection(
    jsg::Ref<api::WebSocket> websocket, kj::Array<kj::String> tags)
    : activeOrPackage(kj::mv(websocket)),
      ws(activeOrPackage.get<jsg::Ref<api::WebSocket>>()->acceptAsHibernatable(kj::mv(tags))) {}

void HibernationManagerImpl::LegacyConnection::hibernate() {
  KJ_IF_SOME(active, activeOrPackage.tryGet<jsg::Ref<api::WebSocket>>()) {
    auto package = active->buildPackageForHibernation();
    KJ_IF_SOME(completion, package.maybePumpCompletion) {
      maybeWriteBarrier = kj::mv(completion);
      package.maybePumpCompletion = kj::none;
    }
    activeOrPackage.init<api::WebSocket::HibernationPackage>(kj::mv(package));
  }
}

kj::Promise<void> HibernationManagerImpl::LegacyConnection::branchWriteBarrier() {
  KJ_IF_SOME(promise, maybeWriteBarrier) {
    return promise.addBranch();
  }
  return kj::READY_NOW;
}

jsg::Ref<api::WebSocket> HibernationManagerImpl::LegacyConnection::getActiveOrUnhibernate(
    jsg::Lock& js, kj::FunctionParam<kj::Array<kj::String>()> getTags) {
  KJ_IF_SOME(package, activeOrPackage.tryGet<api::WebSocket::HibernationPackage>()) {
    // Recreate our tags array for the api::WebSocket.
    package.maybeTags = getTags();

    // Share the previous send with api::WebSocket while retaining the fork in case the socket
    // hibernates again before it settles.
    activeOrPackage
        .init<jsg::Ref<api::WebSocket>>(
            api::WebSocket::hibernatableFromNative(js, ws.addRef(), kj::mv(package)))
        ->setAutoResponseStatus(autoResponseTimestamp, branchWriteBarrier());
  }
  return activeOrPackage.get<jsg::Ref<api::WebSocket>>().addRef();
}

kj::Maybe<kj::Promise<void>> HibernationManagerImpl::LegacyConnection::sendAutoResponse(
    kj::String response, kj::Date timestamp) {
  autoResponseTimestamp = timestamp;
  auto weakWs = ws.downgrade();
  KJ_SWITCH_ONEOF(activeOrPackage) {
    KJ_CASE_ONEOF(apiWs, jsg::Ref<api::WebSocket>) {
      // The active adapter orders the reply with application writes.
      maybeWriteBarrier =
          writeCanceler
              .wrap(apiWs->sendAutoResponse(kj::mv(response), kj::mv(weakWs), branchWriteBarrier()))
              .fork();
      auto& barrier = KJ_ASSERT_NONNULL(maybeWriteBarrier);
      apiWs->setAutoResponseStatus(autoResponseTimestamp, barrier.addBranch());
      return barrier.addBranch();
    }
    KJ_CASE_ONEOF(package, api::WebSocket::HibernationPackage) {
      if (package.closedOutgoingConnection) return kj::none;

      // A wrapper revived during this send must wait for it before writing to the socket.
      auto send = branchWriteBarrier().then(
          [weakWs = kj::mv(weakWs), response = kj::mv(response)]() mutable {
        return KJ_REQUIRE_NONNULL(weakWs.tryGet(), "WebSocket destroyed before auto-response")
            .send(response.asArray())
            .attach(kj::mv(response));
      });
      maybeWriteBarrier = writeCanceler.wrap(kj::mv(send)).fork();
      return KJ_ASSERT_NONNULL(maybeWriteBarrier).addBranch();
    }
  }
  KJ_UNREACHABLE;
}

void HibernationManagerImpl::HibernatableWebSocket::hibernate() {
  connection.hibernate();
}

jsg::Ref<api::WebSocket> HibernationManagerImpl::HibernatableWebSocket::getActiveOrUnhibernate(
    jsg::Lock& js) {
  return connection.getActiveOrUnhibernate(js, [this]() { return getTags(); });
}

kj::Maybe<kj::Promise<void>> HibernationManagerImpl::HibernatableWebSocket::sendAutoResponse(
    kj::String response, kj::Date timestamp) {
  return connection.sendAutoResponse(kj::mv(response), timestamp);
}

kj::Promise<kj::WebSocket::Message> HibernationManagerImpl::HibernatableWebSocket::receive() {
  return connection.receive();
}

HibernationManagerImpl::HibernatableWebSocket::HibernatableWebSocket(
    jsg::Ref<api::WebSocket> websocket, kj::Array<kj::String> tags, HibernationManagerImpl& manager)
    : tagItems(kj::heapArray<TagListItem>(tags.size())),
      connection(kj::mv(websocket), kj::mv(tags)),
      manager(manager) {}

HibernationManagerImpl::HibernatableWebSocket::~HibernatableWebSocket() noexcept(false) {
  // We expect this dtor to be called when we're removing a HibernatableWebSocket
  // from our `allWs` collection in the HibernationManager.

  // This removal is fast because we have direct access to each kj::List, as well as direct
  // access to each TagListItem we want to remove.
  for (auto& item: tagItems) {
    KJ_IF_SOME(list, item.list) {
      // The list reference is non-null, so we still have a valid reference to this
      // TagListItem in the list, which we will now remove.
      list.remove(item);
      if (list.empty()) {
        // Remove the bucket in tagToWs if the tag has no more websockets. Release this item's
        // non-owning view before erasing the collection that owns the tag.
        auto tag = kj::str(item.tag);
        item.tag = nullptr;
        manager.tagToWs.erase(tag);
      }
    }
    item.hibWS = kj::none;
    item.list = kj::none;
  }
}

class HibernationManagerImpl::LoopbackWaiterAdapter final: public LoopbackWaiter,
                                                           public kj::PtrTarget {
 public:
  LoopbackWaiterAdapter(kj::PromiseFulfiller<kj::Own<WorkerInterface>>& fulfiller,
      LoopbackWaiterList& waiters,
      IoChannelFactory::SubrequestMetadata metadata)
      : LoopbackWaiter{fulfiller, kj::mv(metadata)},
        waiters(waiters) {
    waiters.add(*this);
  }

  ~LoopbackWaiterAdapter() noexcept(false) {
    unlink();
  }

  kj::Weak<LoopbackWaiterAdapter> addWeak() {
    return addWeakToThis();
  }

  void moveTo(LoopbackWaiterList& destination) {
    unlink();
    waiters = destination;
    destination.add(*this);
  }

  void unlink() {
    KJ_IF_SOME(w, waiters) {
      if (link.isLinked()) w.remove(*this);
    }
    waiters = kj::none;
  }

 private:
  kj::Maybe<LoopbackWaiterList&> waiters;
};

kj::Array<kj::String> HibernationManagerImpl::HibernatableWebSocket::getTags() {
  auto tags = kj::heapArray<kj::String>(tagItems.size());
  for (auto i: kj::indices(tagItems)) {
    tags[i] = kj::str(tagItems[i].tag);
  }
  return tags;
}

HibernationManagerImpl::HibernationManagerImpl(
    kj::Own<Worker::Actor::Loopback> loopback, uint16_t hibernationEventType)
    : loopback(kj::mv(loopback)),
      hibernationEventType(hibernationEventType),
      onDisconnect(DisconnectHandler{}),
      readLoopTasks(onDisconnect) {}

HibernationManagerImpl::~HibernationManagerImpl() noexcept(false) {
  // Drop our outstanding tasks, the `readLoopTasks` have weak references to the
  // `HibernatableWebSockets` in `allWs`, and since we're about to drop all of those WebSockets,
  // we can't allow any more events to be delivered.
  clearInboundEventState(
      "hibernation manager destroyed while waiting for its replacement loopback"_kj);

  // Note that the HibernatableWebSocket destructor handles removing any references to itself in
  // `tagToWs`, and even removes the hashmap entry if there are no more entries in the bucket.
  allWs.clear();
  KJ_DTOR_ASSERT(tagToWs.size() == 0, "tagToWs hashmap wasn't cleared.");
}

void HibernationManagerImpl::acceptWebSocket(
    jsg::Ref<api::WebSocket> ws, kj::ArrayPtr<kj::String> tags) {
  JSG_REQUIRE(allWs.size() < ACTIVE_CONNECTION_LIMIT, Error, "only ", ACTIVE_CONNECTION_LIMIT,
      " websockets can be accepted on a single Durable Object instance");

  // Acceptance can throw. Finish it before publishing the entry in either index.
  // Give the connection a copy of the tags so the tag index can take the original strings.
  auto wrapperTags = KJ_MAP(tag, tags) { return kj::str(tag); };
  auto hib = kj::heap<HibernatableWebSocket>(kj::mv(ws), kj::mv(wrapperTags), *this);
  HibernatableWebSocket& refToHibernatable = *hib.get();

  // TODO(mar): Improve accept span context capturing — route snapshotted user span context
  // to serialization point instead of capturing only the invocation root span here.
  auto invCtx = IoContext::current().getInvocationSpanContext();
  refToHibernatable.userSpanContext = tracing::SpanContext(invCtx.getTraceId(), invCtx.getSpanId());

  allWs.push_front(kj::mv(hib));
  refToHibernatable.node = allWs.begin();

  // If the `tags` array is empty (i.e. user did not provide a tag), we skip the population of the
  // `tagToWs` HashMap below and go straight to initiating the readLoop.

  // It is the caller's responsibility to ensure all elements of `tags` are unique.
  // TODO(cleanup): Maybe we could enforce uniqueness by using an immutable type that
  // can only be constructed if the elements in the collection are distinct, ex. "DistinctArray".
  //
  // We need to add the HibernatableWebSocket to each bucket in `tagToWs` corresponding to its tags.
  //  1. Create the entry if it doesn't exist
  //  2. Fill the TagListItem in the HibernatableWebSocket's tagItems array
  size_t position = 0;
  for (auto tag = tags.begin(); tag < tags.end(); tag++, position++) {
    auto& tagCollection = tagToWs.findOrCreate(*tag, [&tag]() {
      auto item = kj::heap<TagCollection>(
          kj::mv(*tag), kj::heap<kj::List<TagListItem, &TagListItem::link>>());
      return decltype(tagToWs)::Entry{kj::str(item->tag), kj::mv(item)};
    });
    // This TagListItem sits in the HibernatableWebSocket's tagItems array.
    auto& tagListItem = refToHibernatable.tagItems[position];
    tagListItem.hibWS = refToHibernatable;
    tagListItem.tag = tagCollection->tag.asPtr();

    auto& list = tagCollection->list;
    list->add(tagListItem);
    // We also give the TagListItem a reference to the list it was added to so the
    // HibernatableWebSocket can quickly remove itself from the list without doing a lookup
    // in `tagToWs`.
    tagListItem.list = *list.get();
  }

  // Finally, we initiate the readloop for this HibernatableWebSocket and
  // give the task to the HibernationManager so it lives long.
  if (!inboundStopped) {
    readLoopTasks.add(handleReadLoop(refToHibernatable).catch_([](kj::Exception&& e) {
      if (isInterestingException(e)) {
        LOG_EXCEPTION_IF_INTERNAL("HibernationManagerImpl::handleReadLoop", e);
      }
    }));
  }
}

kj::Promise<void> HibernationManagerImpl::handleReadLoop(HibernatableWebSocket& refToHibernatable) {
  kj::Maybe<kj::Exception> maybeException;
  try {
    co_await readLoop(refToHibernatable);
  } catch (...) {
    maybeException = kj::getCaughtExceptionAsKj();
  }
  co_await handleSocketTermination(refToHibernatable, maybeException);
}

kj::Vector<jsg::Ref<api::WebSocket>> HibernationManagerImpl::getWebSockets(
    jsg::Lock& js, kj::Maybe<kj::StringPtr> maybeTag) {
  kj::Vector<jsg::Ref<api::WebSocket>> matches;
  KJ_IF_SOME(tag, maybeTag) {
    KJ_IF_SOME(item, tagToWs.find(tag)) {
      auto& list = *((item)->list);
      for (auto& entry: list) {
        auto& hibWS = KJ_REQUIRE_NONNULL(entry.hibWS);
        matches.add(hibWS.getActiveOrUnhibernate(js));
      }
    }
  } else {
    // Add all websockets!
    for (auto& hibWS: allWs) {
      matches.add(hibWS->getActiveOrUnhibernate(js));
    }
  }
  return kj::mv(matches);
}

uint64_t HibernationManagerImpl::getWebSocketCount() const {
  return allWs.size();
}

void HibernationManagerImpl::setWebSocketAutoResponse(
    kj::Maybe<kj::StringPtr> request, kj::Maybe<kj::StringPtr> response) {
  KJ_IF_SOME(req, request) {
    // If we have a request, we must also have a response. If response is kj::none, we'll throw.
    autoResponsePair->request = kj::str(req);
    autoResponsePair->response = kj::str(KJ_REQUIRE_NONNULL(response));
    return;
  }
  // If we don't have a request, we must unset both request and response.
  autoResponsePair->request = kj::none;
  autoResponsePair->response = kj::none;
}

kj::Maybe<jsg::Ref<api::WebSocketRequestResponsePair>> HibernationManagerImpl::
    getWebSocketAutoResponse(jsg::Lock& js) {
  KJ_IF_SOME(req, autoResponsePair->request) {
    // When getting the currently set auto-response pair, if we have a request we must have a response
    // set. If not, we'll throw.
    return api::WebSocketRequestResponsePair::constructor(
        js, kj::str(req), kj::str(KJ_REQUIRE_NONNULL(autoResponsePair->response)));
  }
  return kj::none;
}

void HibernationManagerImpl::setLoopback(kj::Own<Worker::Actor::Loopback> loopback) {
  // A loopback arriving completes any handoff in progress: the parked one belongs to a generation
  // that is gone. Clearing the generation makes dropping that handoff's handle a no-op.
  handoffLoopback = kj::none;
  loopbackHandoffGeneration = 0;
  this->loopback = loopback->addRef();

  // Isolate this batch because fulfilling it can re-enter the manager and add more waiters.
  LoopbackWaiterList waiters;
  while (!loopbackWaiters.empty()) {
    static_cast<LoopbackWaiterAdapter&>(loopbackWaiters.front()).moveTo(waiters);
  }
  while (!waiters.empty()) {
    auto& waiter = static_cast<LoopbackWaiterAdapter&>(waiters.front());
    // getWorker() can reenter the manager and cancel this waiter. Unlink it first
    // and check that it still exists before settling the promise.
    auto weakWaiter = waiter.addWeak();
    auto metadata = kj::mv(waiter.metadata);
    waiter.unlink();
    // Hand a failure to the waiter it belongs to rather than letting it escape: we run from the
    // actor's constructor, where a throw would fail the construction and abandon the remaining
    // waiters with only a "fulfiller destroyed" exception to show for it.
    KJ_TRY {
      auto worker = loopback->getWorker(kj::mv(metadata));
      KJ_IF_SOME(live, weakWaiter.tryGet()) {
        live.fulfiller.fulfill(kj::mv(worker));
      }
    }
    KJ_CATCH(exception) {
      KJ_IF_SOME(live, weakWaiter.tryGet()) {
        live.fulfiller.reject(kj::mv(exception));
      }
    }
  }
}

// Ends a loopback handoff when dropped. Holds a reference to the manager, which a code update moves
// between actor generations, so the end of the handoff reaches it wherever it ended up.
class LoopbackHandoff {
 public:
  LoopbackHandoff(kj::Rc<HibernationManagerImpl> manager, uint64_t generation)
      : manager(kj::mv(manager)),
        generation(generation) {}
  ~LoopbackHandoff() noexcept(false) {
    manager->cancelLoopbackHandoff(generation);
  }
  KJ_DISALLOW_COPY_AND_MOVE(LoopbackHandoff);

 private:
  kj::Rc<HibernationManagerImpl> manager;
  uint64_t generation;
};

kj::Own<void> HibernationManagerImpl::beginLoopbackHandoff() {
  KJ_REQUIRE(!inboundStopped, "cannot hand off a hibernation manager after stopInboundEvents()");
  KJ_REQUIRE(loopbackHandoffGeneration == 0, "a loopback handoff is already in progress");
  loopbackHandoffGeneration = nextLoopbackHandoffGeneration++;
  handoffLoopback = kj::mv(loopback);
  return kj::heap<LoopbackHandoff>(addRefToThis(), loopbackHandoffGeneration);
}

void HibernationManagerImpl::cancelLoopbackHandoff(uint64_t generation) {
  if (generation != loopbackHandoffGeneration) {
    // This handle's handoff already ended, either because a replacement attached or because a
    // later handoff superseded it. Restoring now would strand whatever is parked for the handoff
    // currently in progress.
    return;
  }
  loopbackHandoffGeneration = 0;
  KJ_IF_SOME(previous, handoffLoopback) {
    setLoopback(kj::mv(previous));
  }
}

void HibernationManagerImpl::setTimerChannel(TimerChannel& timerChannel) {
  timer = timerChannel;
}

void HibernationManagerImpl::setOwningActor(Worker::Actor& actor) {
  KJ_REQUIRE(!inboundStopped, "cannot attach a hibernation manager after stopInboundEvents()");
  owningActor = actor.getWeakRef();
  owningActorId = actor.cloneId();
  owningHolderToken = actor.getHolderToken();
}

kj::Maybe<Worker::Actor&> HibernationManagerImpl::getOwningActor() {
  KJ_IF_SOME(weak, owningActor) {
    return weak->tryGet();
  }
  return kj::none;
}

kj::Maybe<const Worker::Actor::Id&> HibernationManagerImpl::getOwningActorId() {
  return owningActorId;
}

kj::Maybe<uint64_t> HibernationManagerImpl::getOwningHolderToken() {
  return owningHolderToken;
}

void HibernationManagerImpl::forgetOwningHolder() {
  owningHolderToken = kj::none;
}

void HibernationManagerImpl::hibernateWebSockets(Worker::Lock& lock) {
  JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
    for (auto& ws: allWs) {
      ws->hibernate();
    }
  });
}

void HibernationManagerImpl::setEventTimeout(kj::Maybe<uint32_t> timeoutMs) {
  eventTimeoutMs = kj::mv(timeoutMs);
}

kj::Maybe<uint32_t> HibernationManagerImpl::getEventTimeout() {
  return eventTimeoutMs;
}

void HibernationManagerImpl::clearInboundEventState(kj::StringPtr waiterDisconnectMessage) {
  // Canceling `readLoopTasks` also deregisters the events they were delivering, which is why
  // `registeredEventCount` is normally zero below.
  readLoopTasks.clear();

  while (!loopbackWaiters.empty()) {
    auto& waiter = static_cast<LoopbackWaiterAdapter&>(loopbackWaiters.front());
    waiter.fulfiller.reject(KJ_EXCEPTION(DISCONNECTED, waiterDisconnectMessage));
    waiter.unlink();
  }

  if (registeredEventCount > 0) {
    // The registry holds non-owning pointers, so anything still naming this manager has to go: a
    // surviving entry would route the next event with that ID into freed memory.
    getEventRegistry().eraseAll(
        [this](kj::StringPtr, RegisteredEvent& registered) { return registered.manager == this; });
    registeredEventCount = 0;
  }
}

void HibernationManagerImpl::stopInboundEvents() {
  inboundStopped = true;
  clearInboundEventState("hibernation manager stopped inbound events for shutdown"_kj);
}

kj::Maybe<kj::Rc<Worker::Actor::HibernationManager>> HibernationManagerImpl::findManagerForEvent(
    kj::StringPtr websocketId) {
  KJ_IF_SOME(registered, getEventRegistry().find(websocketId)) {
    return registered.manager->addRefToThis();
  }
  return kj::none;
}

HibernationManagerImpl::HibernatableWebSocket& HibernationManagerImpl::takeWebSocketForEvent(
    kj::StringPtr websocketId) {
  auto& registry = getEventRegistry();
  auto& entry = KJ_REQUIRE_NONNULL(registry.findEntry(websocketId),
      "hibernatable WebSocket event is not registered", websocketId);
  auto& registered = entry.value;

  // Nothing about the ID comes from the actor claiming the socket, so the manager holding it has
  // to be this actor's own. Generations on different script versions are different isolates, so a
  // stray claim would hand an actor a jsg::Ref minted in another one.
  //
  // Both checks are needed. The ID outlives the owning actor, so it still rejects an unrelated
  // actor once a code update has destroyed the owner. The instance check rejects an actor that is
  // live alongside the owner and shares its ID, which the ID alone would admit.
  KJ_IF_SOME(claimant, IoContext::current().getActor()) {
    KJ_IF_SOME(ownerId, registered.manager->getOwningActorId()) {
      KJ_REQUIRE(Worker::Actor::idsEqual(ownerId, claimant.getId()),
          "hibernatable WebSocket event ID names a socket owned by a different actor");
    }
    KJ_IF_SOME(owner, registered.manager->getOwningActor()) {
      KJ_REQUIRE(&owner == &claimant,
          "hibernatable WebSocket event ID names a socket owned by a different live actor");
    }
  }

  --registered.manager->registeredEventCount;
  auto& webSocket = *registered.webSocket;
  registry.erase(entry);
  return webSocket;
}

void HibernationManagerImpl::registerEventWebSocket(
    kj::String websocketId, HibernatableWebSocket& hib) {
  auto& registry = getEventRegistry();
  KJ_ASSERT(registry.find(websocketId) == kj::none, "duplicate hibernatable WebSocket event ID",
      websocketId);
  registry.insert(kj::mv(websocketId), RegisteredEvent{this, &hib});
  ++registeredEventCount;
}

void HibernationManagerImpl::cancelEvent(kj::StringPtr websocketId) {
  auto& registry = getEventRegistry();
  KJ_IF_SOME(entry, registry.findEntry(websocketId)) {
    KJ_ASSERT(entry.value.manager == this,
        "hibernatable WebSocket event registered to a different manager", websocketId);
    --registeredEventCount;
    registry.erase(entry);
  }
}

void HibernationManagerImpl::dropHibernatableWebSocket(HibernatableWebSocket& hib) {
  removeFromAllWs(hib);
}

inline void HibernationManagerImpl::removeFromAllWs(HibernatableWebSocket& hib) {
  auto& node = KJ_REQUIRE_NONNULL(hib.node);
  allWs.erase(node);
}

kj::Promise<void> HibernationManagerImpl::handleSocketTermination(
    HibernatableWebSocket& hib, kj::Maybe<kj::Exception>& maybeError) {
  // A failed termination event must not leave a disconnected socket registered.
  kj::String eventWebSocketId;
  KJ_DEFER({
    if (eventWebSocketId.size() > 0) {
      cancelEvent(eventWebSocketId);
    }
    dropHibernatableWebSocket(hib);
  });

  kj::Maybe<kj::Promise<void>> event;
  KJ_IF_SOME(error, maybeError) {
    auto websocketId = randomUUID(kj::none);
    eventWebSocketId = kj::str(websocketId);
    registerEventWebSocket(kj::str(websocketId), hib);
    kj::Maybe<api::HibernatableSocketParams> params;
    if (!hib.hasDispatchedClose && (error.getType() == kj::Exception::Type::DISCONNECTED)) {
      // If premature disconnect/cancel, dispatch a close event if we haven't already.
      hib.hasDispatchedClose = true;
      params = api::HibernatableSocketParams(1006,
          kj::str("WebSocket disconnected without sending Close frame."), false,
          kj::mv(websocketId));
    } else {
      // Otherwise, we need to dispatch an error event!
      params = api::HibernatableSocketParams(kj::mv(error), kj::mv(websocketId));
    }

    KJ_REQUIRE_NONNULL(params).setTimeout(eventTimeoutMs);
    auto workerInterface = getWorkerForEvent(hib);
    event = workerInterface
                ->customEvent(kj::rc<api::HibernatableWebSocketCustomEvent>(
                    hibernationEventType, kj::mv(KJ_REQUIRE_NONNULL(params)))
                                  .toOwn())
                .ignoreResult()
                .attach(kj::mv(workerInterface));
  }

  // Returning the event promise will store it in readLoopTasks.
  // After the task completes, we want to drop the websocket since we've closed the connection.
  KJ_IF_SOME(promise, event) {
    co_await promise;
  }
}

kj::Own<WorkerInterface> HibernationManagerImpl::getWorkerForEvent(HibernatableWebSocket& hib) {
  SpanParent userSpanParent = SpanParent(nullptr);
  KJ_IF_SOME(ctx, hib.userSpanContext) {
    userSpanParent = SpanParent::fromSpanContext(tracing::SpanContext::clone(ctx));
  }
  auto metadata = IoChannelFactory::SubrequestMetadata{
    .userSpanParent = kj::mv(userSpanParent),
    .reresolveActorPipeline =
        getOwningActor() == kj::none ? ReresolveActorPipeline::YES : ReresolveActorPipeline::NO,
  };
  KJ_IF_SOME(l, loopback) {
    // Hold a reference across the call: getWorker() can construct the actor, which hands this
    // manager its own loopback, destroying the one whose getWorker() is still on the stack.
    auto owned = l->addRef();
    return owned->getWorker(kj::mv(metadata));
  }

  kj::Promise<kj::Own<WorkerInterface>> worker =
      kj::newAdaptedPromise<kj::Own<WorkerInterface>, LoopbackWaiterAdapter>(
          loopbackWaiters, kj::mv(metadata));

  // Don't wait for the replacement loopback indefinitely.
  KJ_IF_SOME(t, timer) {
    worker = worker.exclusiveJoin(
        t.afterLimitTimeout(LOOPBACK_HANDOFF_TIMEOUT).then([]() -> kj::Own<WorkerInterface> {
      KJ_FAIL_REQUIRE("hibernatable WebSocket event gave up waiting for the replacement actor's "
                      "loopback during a code-update handoff");
    }));
  }

  return newPromisedWorkerInterface(kj::mv(worker));
}

kj::Promise<void> HibernationManagerImpl::readLoop(HibernatableWebSocket& hib) {
  // Like the api::WebSocket readLoop(), but we dispatch different types of events.
  while (true) {
    kj::WebSocket::Message message = co_await hib.receive();
    // Note that errors are handled by the callee of `readLoop`, since we throw from `receive()`.

    KJ_IF_SOME(req, autoResponsePair->request) {
      KJ_IF_SOME(text, message.tryGet<kj::String>()) {
        if (text == req) {
          // Each incoming message is a new I/O event. Refresh the clock before recording it.
          auto& timerChannel = KJ_REQUIRE_NONNULL(timer);
          timerChannel.syncTime();
          auto timestamp = timerChannel.now();

          // Copy the response before sending it. kj::WebSocket::send() borrows the buffer until
          // its promise resolves, and setWebSocketAutoResponse() can replace or clear
          // autoResponsePair->response in the meantime, which would free it mid-send.
          auto response = kj::str(KJ_REQUIRE_NONNULL(autoResponsePair->response));
          KJ_IF_SOME(reply, hib.sendAutoResponse(kj::mv(response), timestamp)) {
            co_await reply;
          }
          // A match consumes the request without waking the actor. If there is no
          // reply to await, resume reading without yielding.
          continue;
        }
      }
    }

    auto websocketId = randomUUID(kj::none);
    auto eventWebSocketId = kj::str(websocketId);
    registerEventWebSocket(kj::str(websocketId), hib);
    KJ_DEFER(cancelEvent(eventWebSocketId));

    // Build the event params depending on what type of message we got.
    kj::Maybe<api::HibernatableSocketParams> maybeParams;
    KJ_SWITCH_ONEOF(message) {
      KJ_CASE_ONEOF(text, kj::String) {
        maybeParams.emplace(kj::mv(text), kj::mv(websocketId));
      }
      KJ_CASE_ONEOF(data, kj::Array<kj::byte>) {
        maybeParams.emplace(kj::mv(data), kj::mv(websocketId));
      }
      KJ_CASE_ONEOF(close, kj::WebSocket::Close) {
        maybeParams.emplace(close.code, kj::mv(close.reason), true, kj::mv(websocketId));
        // We'll dispatch the close event, so let's mark our websocket as having done so to
        // prevent a situation where we dispatch it twice.
        hib.hasDispatchedClose = true;
      }
    }

    auto params = kj::mv(KJ_REQUIRE_NONNULL(maybeParams));
    params.setTimeout(eventTimeoutMs);
    auto isClose = params.isCloseEvent();
    auto workerInterface = getWorkerForEvent(hib);
    co_await workerInterface->customEvent(
        kj::rc<api::HibernatableWebSocketCustomEvent>(hibernationEventType, kj::mv(params))
            .toOwn());
    if (isClose) {
      co_return;
    }
  }
}

};  // namespace workerd
