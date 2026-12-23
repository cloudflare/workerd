// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "basics.h"

#include <workerd/io/io-gate.h>
#include <workerd/io/io-own.h>
#include <workerd/io/observer.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/checked-queue.h>
#include <workerd/util/strong-bool.h>

#include <kj/compat/http.h>
#include <kj/debug.h>
#include <kj/refcount.h>

#include <cstdlib>

namespace workerd {
class ActorObserver;
struct NonHibernatableWebSocketCount;
}  // namespace workerd

namespace workerd::api {

class Blob;

template <typename T>
struct DeferredProxy;

WD_STRONG_BOOL(AllowHalfOpen);

// The forward declaration is necessary so we can make some
// WebSocket methods accessible to WebSocketPair via friend declaration.
class WebSocket;

class WebSocketPair: public jsg::Object {
 private:
  struct IteratorState final {
    jsg::Ref<WebSocketPair> pair;
    size_t index = 0;

    void visitForGc(jsg::GcVisitor& visitor) {
      visitor.visit(pair);
    }

    JSG_MEMORY_INFO(IteratorState) {
      tracker.trackField("pair", pair);
    }
  };

 public:
  WebSocketPair(jsg::Ref<WebSocket> first, jsg::Ref<WebSocket> second)
      : sockets{kj::mv(first), kj::mv(second)} {}

  static jsg::Ref<WebSocketPair> constructor(jsg::Lock& js);

  jsg::Ref<WebSocket> getFirst() {
    return sockets[0].addRef();
  }
  jsg::Ref<WebSocket> getSecond() {
    return sockets[1].addRef();
  }

  JSG_ITERATOR(PairIterator, entries, jsg::Ref<WebSocket>, IteratorState, iteratorNext);

  JSG_RESOURCE_TYPE(WebSocketPair) {
    // TODO(soon): These really should be using an indexed property handler rather
    // than named instance properties but jsg does not yet have support for that.
    JSG_READONLY_INSTANCE_PROPERTY(0, getFirst);
    JSG_READONLY_INSTANCE_PROPERTY(1, getSecond);
    JSG_ITERABLE(entries);

    JSG_TS_OVERRIDE(const WebSocketPair: {
      new (): { 0: WebSocket; 1: WebSocket };
    });
    // Ensure correct typing with `Object.values()`.
    // Without this override, the generated definition will look like:
    //
    // ```ts
    // declare class WebSocketPair {
    //   constructor();
    //   readonly 0: WebSocket;
    //   readonly 1: WebSocket;
    // }
    // ```
    //
    // Trying to call `Object.values(new WebSocketPair())` will result
    // in the following `any` typed values:
    //
    // ```ts
    // const [one, two] = Object.values(new WebSocketPair());
    //       // ^? const one: any
    // ```
    //
    // With this override in place, `one` and `two` will be typed `WebSocket`.
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  jsg::Ref<WebSocket> sockets[2];

  static kj::Maybe<jsg::Ref<WebSocket>> iteratorNext(jsg::Lock& js, IteratorState& state) {
    if (state.index >= 2) {
      return kj::none;
    }
    return state.pair->sockets[state.index++].addRef();
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(sockets[0]);
    visitor.visit(sockets[1]);
  }
};

class WebSocketAdapter;

// WebSocket's UA-fired events are dispatched with spec semantics
// (DispatchExceptionPolicy::REPORT: listener exceptions are reported and the remaining
// listeners still run). For 'open' and 'message', a throwing listener additionally errors
// out the WebSocket after the dispatch completes (fail-fast), via
// DispatchResult::firstException; 'close' and 'error' fire when the WebSocket is already
// closed or failed and are report-only. See dispatchWithFailFast() and dispatchReportOnly()
// in web-socket.c++.
class WebSocket: public EventTarget {
 public:
  // WebSocket ready states.
  static constexpr int READY_STATE_CONNECTING = 0;
  static constexpr int READY_STATE_OPEN = 1;
  static constexpr int READY_STATE_CLOSING = 2;
  static constexpr int READY_STATE_CLOSED = 3;

  // Some properties of the `api::WebSocket` that need to survive hibernation. When we initiate
  // the hibernation process, we want to move these properties out of the `api::WebSocket`.
  // When we recreate the websocket due to activity, we move the properties back in.
  struct HibernationPackage {
    kj::Maybe<kj::String> url;
    kj::Maybe<kj::String> protocol;
    kj::Maybe<kj::String> extensions;
    kj::Maybe<kj::Array<byte>> serializedAttachment;

    // `maybeTags` is only non-empty when we're recreating the api::WebSocket.
    // We don't need to populate it when hibernating because the tags are already
    // stored in the HibernationManager.
    kj::Maybe<kj::Array<kj::String>> maybeTags;

    // True once the WebSocket has queued a local Close frame.
    bool closedOutgoingConnection = false;

    // Whether the WebSocket allows half-open close state.
    AllowHalfOpen allowHalfOpen = AllowHalfOpen::YES;

    // Resolves when a pump that was active at hibernation settles. This does not own the pump.
    kj::Maybe<kj::ForkedPromise<void>> maybePumpCompletion;
  };

  ~WebSocket() noexcept(false) = default;

  // This WebSocket constructor is only used when WebSockets wake up from hibernation.
  // It will immediately set the `state` to `Accepted`, but it limits the behavior by specifying it
  // as `Hibernatable` -- thereby making most api::WebSocket methods inaccessible.
  WebSocket(
      jsg::Lock& js, IoContext& ioContext, kj::Rc<kj::WebSocket> ws, HibernationPackage package);

  // Similar to how the JS `constructor()` creates a WebSocket, when waking from hibernation
  // we want to be able to recreate WebSockets from C++ that will be delivered to JS code.
  static jsg::Ref<WebSocket> hibernatableFromNative(
      jsg::Lock& js, kj::Rc<kj::WebSocket> ws, HibernationPackage package);

  // The JS WebSocket constructor needs to initiate a connection, but we need to return the
  // WebSocket object to the caller in Javascript immediately. We will defer the connection logic
  // to the `initConnection` method.
  WebSocket(jsg::Lock& js, kj::Own<kj::WebSocket> native);

  // The JS WebSocket constructor needs to initiate a connection, but we need to return the
  // WebSocket object to the caller in Javascript immediately. We will defer the connection logic
  // to the `initConnection` method.
  WebSocket(jsg::Lock& js, kj::String url);

  // Pumps messages from this WebSocket to `other`, and from `other` to this, making sure to
  // register pending events as appropriate. Used to connect a websocket to a client via an HTTP
  // response.
  //
  // Only one of this or accept() is allowed to be invoked.
  //
  // As an exception to the usual KJ convention, it is not necessary for the JavaScript `WebSocket`
  // object to be kept live while waiting for the promise returned by couple() to complete. Instead,
  // the promise takes direct ownership of the underlying KJ-native WebSocket (as well as `other`).
  kj::Promise<DeferredProxy<void>> couple(
      jsg::Lock& js, kj::Own<kj::WebSocket> other, RequestObserver& request);

  // The kj::WebSocket is shared with the HibernationManager so both it and this api::WebSocket
  // retain ownership.
  kj::Rc<kj::WebSocket> acceptAsHibernatable(kj::Array<kj::String> tags);

  // Accesses the tags of the hibernatable websocket.
  kj::Array<kj::StringPtr> getHibernatableTags();

  enum class HibernatableReleaseState {
    // The way we release Hibernatable WebSockets slightly differs from regular WebSockets.
    // We can't access the isolate after the event runs. `NONE` indicates we are not releasing.
    NONE,
    CLOSE,
    ERROR
  };

  // Called when a Hibernatable WebSocket wants to dispatch a close/error event, this modifies
  // our `Accepted` state to prepare the state to transition to `Released`.
  void initiateHibernatableRelease(
      jsg::Lock& js, kj::Array<kj::String> tags, HibernatableReleaseState releaseState);

  bool awaitingHibernatableError();

  bool awaitingHibernatableRelease();

  // Should only be called on one end of a WebSocketPair.
  // Relevant for WebSocket Hibernation: the end we return in the Response must be in the
  // AwaitingAcceptanceOrCoupling state.
  bool peerIsAwaitingCoupling(jsg::Lock& js);

  HibernationPackage buildPackageForHibernation();

  // ---------------------------------------------------------------------------
  // JS API.

  struct AcceptOptions {
    jsg::Optional<bool> allowHalfOpen;

    JSG_STRUCT(allowHalfOpen);
  };

  // Creates a new outbound WebSocket.
  static jsg::Ref<WebSocket> constructor(jsg::Lock& js,
      kj::String url,
      jsg::Optional<kj::OneOf<kj::Array<kj::String>, kj::String>> protocols);

  // Begin delivering events locally.
  void accept(jsg::Lock& js, jsg::Optional<AcceptOptions> options);

  // Same as accept(), but websockets that are created with `new WebSocket()` in JS cannot call
  // accept(). Instead, we only permit the C++ constructor to call this "internal" version of accept()
  // so that the websocket can start processing messages once the connection has been established.
  void internalAccept(jsg::Lock& js, kj::Maybe<kj::Rc<InputGate::CriticalSection>> cs);

  void send(jsg::Lock& js, kj::OneOf<kj::Array<byte>, jsg::Ref<Blob>, jsg::JsString> message);

  void close(jsg::Lock& js, jsg::Optional<int> code, jsg::Optional<jsg::USVString> reason);

  // Used to get/set the attachment for hibernation.
  // If the object isn't serialized, it will not survive hibernation.
  void serializeAttachment(jsg::Lock& js, jsg::JsValue attachment);

  // Used to get/set the attachment for hibernation.
  // If the object isn't serialized, it will not survive hibernation.
  kj::Maybe<jsg::JsValue> deserializeAttachment(jsg::Lock& js);

  // Used to get/store the last auto request/response timestamp for this WebSocket.
  // These methods are c++ only and are not exposed to our js interface.
  // Also used to track hibernatable websockets auto-response sends.
  void setAutoResponseStatus(kj::Maybe<kj::Date> time, kj::Promise<void> autoResponsePromise);

  // Used to get/store the last auto request/response timestamp for this WebSocket.
  // These methods are c++ only and are not exposed to our js interface.
  kj::Maybe<kj::Date> getAutoResponseTimestamp();

  kj::Promise<void> sendAutoResponse(
      kj::String message, kj::WeakRc<kj::WebSocket> ws, kj::Promise<void> writeBarrier);

  int getReadyState();

  // Returns the number of bytes of application data (UTF-8 text and binary data) passed to send()
  // that have not yet been written to the connection, per the WHATWG WebSockets standard. It
  // doesn't include framing overhead, or data that has been written but is still buffered further
  // along, such as by the operating system. Applications can poll it to avoid queuing more
  // outgoing data than the connection can carry.
  double getBufferedAmount();

  bool isAccepted();
  bool isReleased();

  // True iff the underlying adapter is in the post-connect / pre-accept state.
  bool isAwaitingCoupling();

  // True iff the underlying adapter is in the Accepted-Hibernatable sub-state.
  bool isHibernatable();

  // Attach an observer that records traffic on this WebSocket. Used by `couple()` when
  // the local end terminates in this worker.
  void setObserver(kj::Own<WebSocketObserver> observer);

  // See WebSocketAdapter::getDispatchFailed().
  kj::Ptr<bool> getDispatchFailed();

  // For internal use only.
  // We need to access the underlying KJ WebSocket so we can determine the compression configuration
  // it uses (if any).
  kj::Maybe<kj::String> getPreferredExtensions(kj::WebSocket::ExtensionsContext ctx);

  kj::Maybe<kj::StringPtr> getUrl();
  kj::Maybe<kj::StringPtr> getProtocol();
  kj::Maybe<kj::StringPtr> getExtensions();

  kj::StringPtr getBinaryType();
  void setBinaryType(kj::String value);

  // The onopen, onmessage, onclose and onerror event handler IDL attributes (see
  // EventTarget::setEventHandlerAttribute).
  kj::Maybe<jsg::JsValue> getOnOpen(jsg::Lock& js) {
    return getEventHandlerAttribute(js, "open"_kj);
  }
  void setOnOpen(jsg::Lock& js, EventHandlerValue handler) {
    setEventHandlerAttribute(js, "open"_kj, kj::mv(handler));
  }
  kj::Maybe<jsg::JsValue> getOnMessage(jsg::Lock& js) {
    return getEventHandlerAttribute(js, "message"_kj);
  }
  void setOnMessage(jsg::Lock& js, EventHandlerValue handler) {
    setEventHandlerAttribute(js, "message"_kj, kj::mv(handler));
  }
  kj::Maybe<jsg::JsValue> getOnClose(jsg::Lock& js) {
    return getEventHandlerAttribute(js, "close"_kj);
  }
  void setOnClose(jsg::Lock& js, EventHandlerValue handler) {
    setEventHandlerAttribute(js, "close"_kj, kj::mv(handler));
  }
  kj::Maybe<jsg::JsValue> getOnError(jsg::Lock& js) {
    return getEventHandlerAttribute(js, "error"_kj);
  }
  void setOnError(jsg::Lock& js, EventHandlerValue handler) {
    setEventHandlerAttribute(js, "error"_kj, kj::mv(handler));
  }

  JSG_RESOURCE_TYPE(WebSocket, CompatibilityFlags::Reader flags) {
    JSG_INHERIT(EventTarget);
    JSG_METHOD(accept);
    JSG_METHOD(send);
    JSG_METHOD(close);
    JSG_METHOD(serializeAttachment);
    JSG_METHOD(deserializeAttachment);

    JSG_STATIC_CONSTANT(READY_STATE_CONNECTING);
    JSG_STATIC_CONSTANT_NAMED(CONNECTING, WebSocket::READY_STATE_CONNECTING);

    JSG_STATIC_CONSTANT(READY_STATE_OPEN);
    JSG_STATIC_CONSTANT_NAMED(OPEN, WebSocket::READY_STATE_OPEN);

    JSG_STATIC_CONSTANT(READY_STATE_CLOSING);
    JSG_STATIC_CONSTANT_NAMED(CLOSING, WebSocket::READY_STATE_CLOSING);

    JSG_STATIC_CONSTANT(READY_STATE_CLOSED);
    JSG_STATIC_CONSTANT_NAMED(CLOSED, WebSocket::READY_STATE_CLOSED);

    // Previously, we were setting all properties as instance properties,
    // which broke the ability to subclass the Event object. With the
    // compatibility flag set, we instead attach the properties to the
    // prototype.
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(readyState, getReadyState);
      JSG_READONLY_PROTOTYPE_PROPERTY(bufferedAmount, getBufferedAmount);
      JSG_READONLY_PROTOTYPE_PROPERTY(url, getUrl);
      JSG_READONLY_PROTOTYPE_PROPERTY(protocol, getProtocol);
      JSG_READONLY_PROTOTYPE_PROPERTY(extensions, getExtensions);
      JSG_PROTOTYPE_PROPERTY(binaryType, getBinaryType, setBinaryType);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(readyState, getReadyState);
      JSG_READONLY_INSTANCE_PROPERTY(bufferedAmount, getBufferedAmount);
      JSG_READONLY_INSTANCE_PROPERTY(url, getUrl);
      JSG_READONLY_INSTANCE_PROPERTY(protocol, getProtocol);
      JSG_READONLY_INSTANCE_PROPERTY(extensions, getExtensions);
      JSG_INSTANCE_PROPERTY(binaryType, getBinaryType, setBinaryType);
    }
    JSG_PROTOTYPE_PROPERTY(onopen, getOnOpen, setOnOpen);
    JSG_PROTOTYPE_PROPERTY(onmessage, getOnMessage, setOnMessage);
    JSG_PROTOTYPE_PROPERTY(onclose, getOnClose, setOnClose);
    JSG_PROTOTYPE_PROPERTY(onerror, getOnError, setOnError);

    JSG_TS_DEFINE(type WebSocketEventMap = {
      close: CloseEvent;
      message: MessageEvent;
      open: Event;
      error: ErrorEvent;
    });
    JSG_TS_OVERRIDE(extends EventTarget<WebSocketEventMap> {
      get binaryType(): "blob" | "arraybuffer";
      set binaryType(value: "blob" | "arraybuffer");
      onopen: ((ev: Event) => any) | null;
      onmessage: ((ev: MessageEvent) => any) | null;
      onclose: ((ev: CloseEvent) => any) | null;
      onerror: ((ev: ErrorEvent) => any) | null;
    });
  }

  void visitForGc(jsg::GcVisitor& visitor);
  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

  // Forwarders for callers that need direct access to the operational adapter. Most external
  // call sites should use the public methods above, which delegate; the impl getters are for
  // sites that need to thread through to adapter-specific machinery.
  void setPeer(jsg::WeakRef<WebSocket> peer);

 private:
  // The operational implementation. Today this is always a `LegacyWebSocketAdapter` (created
  // in each `WebSocket` constructor below); a follow-up commit introduces a
  // `HibernatableWebSocketAdapter` swapped in at `acceptAsHibernatable()` and on revival.
  //
  // The adapter's handles become strong when it is moved out or released, so swapping it is safe
  // after a trace; see `jsg::TracedOwn`.
  jsg::TracedOwn<WebSocketAdapter> impl;
};

#define EW_WEBSOCKET_ISOLATE_TYPES                                                                 \
  api::WebSocket, api::WebSocket::AcceptOptions, api::WebSocketPair,                               \
      api::WebSocketPair::PairIterator,                                                            \
      api::WebSocketPair::PairIterator::                                                           \
          Next  // The list of websocket.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE

// Abstract base for the operational implementation of an `api::WebSocket`.
//
// The eventual plan: `api::WebSocket` becomes a thin JSG-facing shell that owns a
// `kj::Own<WebSocketAdapter> impl` and forwards every method to it. The current
// `WebSocket` body — state machine, outgoing-message queue, pump, auto-response, read
// loop, couple(), peer-tracking, identity — will move into a `LegacyWebSocketAdapter`
// implementation in a follow-up commit. A future `HibernatableWebSocketAdapter` will
// live as a sibling implementation, swapped into the shell's impl slot at
// `acceptAsHibernatable()` (and on revival from hibernation).
//
// This commit just adds the abstract base; no behavior changes.
class WebSocketAdapter {
 public:
  WebSocketAdapter() = default;
  WebSocketAdapter(const WebSocketAdapter&) = delete;
  WebSocketAdapter(WebSocketAdapter&&) = delete;
  WebSocketAdapter& operator=(const WebSocketAdapter&) = delete;
  WebSocketAdapter& operator=(WebSocketAdapter&&) = delete;

  // Result of an outbound `new WebSocket(url)` connection attempt: a freshly-opened
  // `kj::WebSocket` plus the negotiated subprotocol / extension strings extracted from
  // the upgrade response headers. The JSG factory `WebSocket::constructor` kicks off an
  // HTTP upgrade asynchronously, then passes a `kj::Promise<PackedWebSocket>` to
  // `initConnection()` below, which on resolution transitions the adapter from
  // AwaitingConnection to AwaitingAcceptanceOrCoupling and fires the `open` event.
  struct PackedWebSocket {
    kj::Own<kj::WebSocket> ws;
    kj::Maybe<kj::String> proto;
    kj::Maybe<kj::String> extensions;
  };

  // -------------------------------------------------------------------------
  // JSG-exposed surface (what JS code calls). The shell will forward verbatim.
  // -------------------------------------------------------------------------

  virtual void accept(jsg::Lock& js, jsg::Optional<WebSocket::AcceptOptions> options) = 0;
  virtual void send(jsg::Lock& js, kj::OneOf<kj::Array<byte>, kj::String> message) = 0;
  virtual void close(
      jsg::Lock& js, jsg::Optional<int> code, jsg::Optional<jsg::USVString> reason) = 0;
  virtual void serializeAttachment(jsg::Lock& js, jsg::JsValue attachment) = 0;
  virtual kj::Maybe<jsg::JsValue> deserializeAttachment(jsg::Lock& js) = 0;
  virtual int getReadyState() = 0;
  virtual double getBufferedAmount() = 0;
  virtual kj::Maybe<kj::StringPtr> getUrl() = 0;
  virtual kj::Maybe<kj::StringPtr> getProtocol() = 0;
  virtual kj::Maybe<kj::StringPtr> getExtensions() = 0;
  virtual kj::StringPtr getBinaryType() = 0;
  virtual void setBinaryType(kj::String value) = 0;

  // -------------------------------------------------------------------------
  // Internal-but-forwarded surface (called from C++ across the codebase).
  // -------------------------------------------------------------------------

  // Initiates the `new WebSocket(url)` outbound connection. Called once during shell
  // construction for the URL ctor.
  virtual void initConnection(jsg::Lock& js, kj::Promise<PackedWebSocket> packedWsPromise) = 0;

  // Pumps messages between this WebSocket and `other`. Only valid in the post-connect /
  // pre-accept state.
  virtual kj::Promise<DeferredProxy<void>> couple(
      jsg::Lock& js, kj::Own<kj::WebSocket> other, RequestObserver& request) = 0;

  // Like `accept()` but called by C++ rather than JS — used by the URL-ctor success
  // continuation.
  virtual void internalAccept(jsg::Lock& js, kj::Maybe<kj::Rc<InputGate::CriticalSection>> cs) = 0;

  // State predicates.
  virtual bool isAccepted() = 0;
  virtual bool isReleased() = 0;

  // True iff the adapter is in its post-connect / pre-accept state. Used by
  // `peerIsAwaitingCoupling()` on the other end of a WebSocketPair.
  virtual bool isAwaitingCoupling() = 0;

  // True iff the adapter is in the Accepted-Hibernatable sub-state. Used by `couple()`
  // to detect when one end of a pair is owned by the HibernationManager.
  virtual bool isHibernatable() = 0;

  // Attaches an observer that records websocket traffic. Called from `couple()` on the
  // peer end when the local end is terminating in this worker.
  virtual void setObserver(kj::Own<WebSocketObserver> observer) = 0;

  // Returns a flag that becomes true if dispatching a received message into JavaScript fails, such
  // as when one of this WebSocket's event listeners throws. The pointer is valid while both this
  // WebSocket and the IoContext it was accepted in are alive. `couple()` on the other end of a
  // WebSocketPair reads it without the isolate lock, to tell a session that failed in this worker
  // from one whose client disconnected.
  //
  // Callers should only read the flag. The type cannot say so: KJ does not convert a Pin<bool> to
  // a Ptr<const bool>, because const there means an object shared between threads.
  virtual kj::Ptr<bool> getDispatchFailed() = 0;

  // Hibernation transitions: shares ownership of the kj::WebSocket with the HibernationManager.
  virtual kj::Rc<kj::WebSocket> acceptAsHibernatable(kj::Array<kj::String> tags) = 0;

  // HibernationManager coordination: signals that the underlying connection is winding
  // down and the adapter should arrange to deliver its terminal close/error event.
  virtual void initiateHibernatableRelease(jsg::Lock& js,
      kj::Array<kj::String> tags,
      WebSocket::HibernatableReleaseState releaseState) = 0;
  virtual bool awaitingHibernatableError() = 0;
  virtual bool awaitingHibernatableRelease() = 0;

  // Builds a package containing the per-WebSocket state that survives hibernation.
  virtual WebSocket::HibernationPackage buildPackageForHibernation() = 0;

  virtual kj::Array<kj::StringPtr> getHibernatableTags() = 0;
  virtual kj::Maybe<kj::String> getPreferredExtensions(kj::WebSocket::ExtensionsContext ctx) = 0;

  // Auto-response coordination (called by the HibernationManager's readLoop, possibly
  // without an enclosing IoContext on the thread).
  virtual void setAutoResponseStatus(
      kj::Maybe<kj::Date> time, kj::Promise<void> autoResponsePromise) = 0;
  virtual kj::Maybe<kj::Date> getAutoResponseTimestamp() = 0;
  virtual kj::Promise<void> sendAutoResponse(
      kj::String message, kj::WeakRc<kj::WebSocket> ws, kj::Promise<void> writeBarrier) = 0;

  // -------------------------------------------------------------------------
  // Peer tracking (the other end of a WebSocketPair).
  // -------------------------------------------------------------------------

  virtual void setPeer(jsg::WeakRef<WebSocket> peer) = 0;
  virtual bool peerIsAwaitingCoupling(jsg::Lock& js) = 0;

  // -------------------------------------------------------------------------
  // GC + memory tracking. The shell's JSG-driven `visitForGc` and `visitForMemoryInfo`
  // will forward to these.
  // -------------------------------------------------------------------------

  virtual void visitForGc(jsg::GcVisitor& visitor) = 0;
  virtual void visitForMemoryInfo(jsg::MemoryTracker& tracker) const = 0;
};

// LegacyWebSocketAdapter holds the operational implementation of an `api::WebSocket` using the
// pre-EW-10817 machinery: a single state-machine state, an outgoing-message queue, an
// auto-response sub-state, and a single pump task. Today this is the adapter chosen for every
// accepted WebSocket — both regular sockets handled within the request lifecycle and
// hibernatable sockets managed by the HibernationManager.
//
// The body of this class is the pre-extraction `api::WebSocket` body, transplanted as-is.
// Keeping the legacy code structure unchanged is a deliberate goal: the legacy path must
// behave identically to before, and the cleanest way to ensure that is to keep its code
// identical to before. A forthcoming `HibernatableWebSocketAdapter` will live as a sibling
// implementation that replaces this adapter for hibernatable WebSockets only.
class LegacyWebSocketAdapter final: public WebSocketAdapter {
 private:
  // Forward declarations.
  struct Native;

 public:
  // Constructor for the JS `new WebSocket(url)` path.
  LegacyWebSocketAdapter(jsg::Lock& js, WebSocket& shell, kj::String url);

  // Constructor for one end of a WebSocketPair (post-connect, pre-accept).
  LegacyWebSocketAdapter(jsg::Lock& js, WebSocket& shell, kj::Own<kj::WebSocket> native);

  // Constructor for revival from hibernation — straight to the Accepted state in the
  // Hibernatable sub-state.
  LegacyWebSocketAdapter(jsg::Lock& js,
      WebSocket& shell,
      IoContext& ioContext,
      kj::Rc<kj::WebSocket> ws,
      WebSocket::HibernationPackage package);

  // ---------------------------------------------------------------------------
  // WebSocketAdapter overrides — see WebSocketAdapter for full method docs.
  // ---------------------------------------------------------------------------

  void accept(jsg::Lock& js, jsg::Optional<WebSocket::AcceptOptions> options) override;
  void send(jsg::Lock& js, kj::OneOf<kj::Array<byte>, kj::String> message) override;
  void close(jsg::Lock& js, jsg::Optional<int> code, jsg::Optional<jsg::USVString> reason) override;
  void serializeAttachment(jsg::Lock& js, jsg::JsValue attachment) override;
  kj::Maybe<jsg::JsValue> deserializeAttachment(jsg::Lock& js) override;
  int getReadyState() override;
  double getBufferedAmount() override;
  kj::Maybe<kj::StringPtr> getUrl() override;
  kj::Maybe<kj::StringPtr> getProtocol() override;
  kj::Maybe<kj::StringPtr> getExtensions() override;
  kj::StringPtr getBinaryType() override;
  void setBinaryType(kj::String value) override;

  void initConnection(jsg::Lock& js, kj::Promise<PackedWebSocket> packedWsPromise) override;
  kj::Promise<DeferredProxy<void>> couple(
      jsg::Lock& js, kj::Own<kj::WebSocket> other, RequestObserver& request) override;
  void internalAccept(jsg::Lock& js, kj::Maybe<kj::Rc<InputGate::CriticalSection>> cs) override;

  bool isAccepted() override;
  bool isReleased() override;
  bool isAwaitingCoupling() override;
  bool isHibernatable() override;
  void setObserver(kj::Own<WebSocketObserver> observer) override;
  kj::Ptr<bool> getDispatchFailed() override;

  kj::Rc<kj::WebSocket> acceptAsHibernatable(kj::Array<kj::String> tags) override;
  void initiateHibernatableRelease(jsg::Lock& js,
      kj::Array<kj::String> tags,
      WebSocket::HibernatableReleaseState releaseState) override;
  bool awaitingHibernatableError() override;
  bool awaitingHibernatableRelease() override;

  WebSocket::HibernationPackage buildPackageForHibernation() override;
  kj::Array<kj::StringPtr> getHibernatableTags() override;
  kj::Maybe<kj::String> getPreferredExtensions(kj::WebSocket::ExtensionsContext ctx) override;

  void setAutoResponseStatus(
      kj::Maybe<kj::Date> time, kj::Promise<void> autoResponsePromise) override;
  kj::Maybe<kj::Date> getAutoResponseTimestamp() override;
  kj::Promise<void> sendAutoResponse(
      kj::String message, kj::WeakRc<kj::WebSocket> ws, kj::Promise<void> writeBarrier) override;

  void setPeer(jsg::WeakRef<WebSocket> peer) override;
  bool peerIsAwaitingCoupling(jsg::Lock& js) override;

  void visitForGc(jsg::GcVisitor& visitor) override;
  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const override;

  // TODO(EW-10817): Re-enable when WebSocket::acceptAsHibernatable consults the
  // `hibernatable-websocket-refactor` autogate. This helper yields the kj::Own<kj::WebSocket>
  // out of `AwaitingAcceptanceOrCoupling` without transitioning state, so the shell can hand
  // it to the HibernationManager and replace this adapter with a
  // `HibernatableWebSocketAdapter` atomically.
  //
  // kj::Own<kj::WebSocket> extractForHibernatableTransition();

 private:
  // ---------------------------------------------------------------------------
  // Internal state machine — represented inline as a `kj::OneOf`. This is the
  // pre-EW-10817 layout, transplanted verbatim.
  // ---------------------------------------------------------------------------

  enum class BinaryType { BLOB, ARRAYBUFFER };

  class DisconnectHook;

  struct AwaitingConnection {
    // A canceler associated with the pending websocket connection for `new WebSocket()`.
    kj::Canceler canceler;
  };
  struct AwaitingAcceptanceOrCoupling {
    explicit AwaitingAcceptanceOrCoupling(kj::Own<kj::WebSocket> ws): ws(kj::mv(ws)) {}
    kj::Own<kj::WebSocket> ws;
  };
  struct Accepted {
    // A `Hibernatable` WebSocket shares a sub-set of behavior that's already implemented for
    // an `Accepted` WebSocket, so we can think of it a sub-state.
    struct Hibernatable {
      kj::Rc<kj::WebSocket> ws;

      // We can't move the state to Released after the Hibernatable Close/Error event runs,
      // since we don't have a request on the thread by the time the event completes. If we
      // are "releasing", we may prevent the websocket from doing certain things like calling
      // send/close. We're more restrictive if we're delivering an Error than delivering a
      // Close.
      WebSocket::HibernatableReleaseState releaseState = WebSocket::HibernatableReleaseState::NONE;

      // The native state can outlive the HibernationManager, so it owns its tag strings.
      kj::Array<kj::String> tags;
    };

    explicit Accepted(kj::Own<kj::WebSocket> ws, Native& native, IoContext& context);
    explicit Accepted(Hibernatable ws, Native& native, IoContext& context);

    ~Accepted() noexcept(false);

    // A simple wrapper to make it easier to access the underlying kj::WebSocket.
    class WrappedWebSocket {
     public:
      explicit WrappedWebSocket(Hibernatable ws);
      explicit WrappedWebSocket(kj::Own<kj::WebSocket> ws);

      // For synchronous use only. Asynchronous operations must go through Accepted::wrapIo(),
      // which gives them their own reference to the socket.
      kj::WebSocket* operator->();

      // Returns a new strong reference to the underlying socket.
      kj::Rc<kj::WebSocket> addRef();

      kj::Maybe<Hibernatable&> getIfHibernatable();
      kj::Array<kj::StringPtr> getHibernatableTags();

      // Transitions our Hibernatable websocket to a "Releasing" state. The websocket will
      // transition to `Released` when convenient.
      void initiateHibernatableRelease(
          jsg::Lock& js, kj::Array<kj::String> tags, WebSocket::HibernatableReleaseState state);

      bool isAwaitingRelease();
      bool isAwaitingError();

     private:
      kj::OneOf<kj::Rc<kj::WebSocket>, Hibernatable> inner;
    };

    WrappedWebSocket ws;

    bool isHibernatable();

    // Starts an asynchronous operation on the socket. `func` receives its own strong reference to
    // the socket and must keep it for as long as it uses the socket, e.g. by taking it as a
    // coroutine parameter or attaching it to the returned promise. The socket therefore stays
    // alive while the operation runs, even if this Accepted state is destroyed. The operation is
    // canceled when the state is destroyed, so that leaving the state stops all I/O promptly.
    template <typename Func>
    auto wrapIo(Func&& func) {
      return canceler.wrap(func(ws.addRef()));
    }

    // Receives the next message via wrapIo(). Must not be called on a hibernatable websocket.
    kj::Promise<kj::WebSocket::Message> receive(size_t maxMessageSize);

    kj::Promise<void> createAbortTask(Native& native, IoContext& context);
    // Listens for ws->whenAborted() and possibly triggers a proactive shutdown.
    // Unlike other asynchronous operations, this uses `ws` directly rather than via wrapIo(). That
    // is safe only because it is declared after `ws`, and so is destroyed first.
    kj::Promise<void> whenAbortedTask = nullptr;

    kj::Maybe<kj::Own<ActorObserver>> actorMetrics;

    // Set when this WebSocket counts toward its actor's limit on non-hibernatable WebSockets. The
    // destructor gives the count back.
    kj::Maybe<kj::Rc<NonHibernatableWebSocketCount>> nonHibernatableWebSocketCount;

   private:
    // Cancels the operations started with wrapIo() when leaving the Accepted state.
    kj::Canceler canceler;
  };

  struct Released {
    // Set when IoContext::prepareForOnHibernate() tore down this non-hibernatable socket.
    // Suppresses late read-loop/pump/connect JS events and reports CLOSED readyState without
    // changing readyState semantics for unrelated peer disconnects.
    bool disconnectedForOnHibernate = false;
  };
  using NativeState =
      kj::OneOf<AwaitingConnection, AwaitingAcceptanceOrCoupling, Accepted, Released>;
  friend kj::StringPtr KJ_STRINGIFY(const NativeState&);

  // Tracks the local Close frame queued by close() or by an automatic reply to the peer.
  // Once it is queued, send() rejects new messages and neither path can queue another Close.
  class OutgoingSide {
   public:
    OutgoingSide() = default;
    KJ_DISALLOW_COPY_AND_MOVE(OutgoingSide);

    bool hasQueuedClose() const {
      return closeState != CloseState::NONE;
    }
    bool hasSentClose() const {
      return closeState == CloseState::SENT;
    }
    void markCloseQueued() {
      KJ_ASSERT(closeState == CloseState::NONE);
      closeState = CloseState::QUEUED;
    }
    void markCloseSent() {
      KJ_ASSERT(closeState == CloseState::QUEUED);
      closeState = CloseState::SENT;
    }

   private:
    enum class CloseState : uint8_t { NONE, QUEUED, SENT };
    CloseState closeState = CloseState::NONE;
  };

  // In half-open mode, receiving a peer Close ends reads while the Worker can still send.
  class IncomingSide {
   public:
    IncomingSide() = default;
    KJ_DISALLOW_COPY_AND_MOVE(IncomingSide);

    bool isClosed() const {
      return state != State::OPEN;
    }
    bool receivedCloseInHalfOpenMode() const {
      return state == State::RECEIVED_CLOSE_IN_HALF_OPEN_MODE;
    }
    void markCloseReceived(AllowHalfOpen allowHalfOpen) {
      KJ_ASSERT(!isClosed());
      state = allowHalfOpen ? State::RECEIVED_CLOSE_IN_HALF_OPEN_MODE : State::CLOSED;
    }
    void markClosed() {
      state = State::CLOSED;
    }

   private:
    enum class State : uint8_t { OPEN, RECEIVED_CLOSE_IN_HALF_OPEN_MODE, CLOSED };
    State state = State::OPEN;
  };

  struct Native {
    // A delayed success callback compares its generation with this one to detect a newer pump,
    // even if that pump has already finished. ensurePumping() assigns the generation before
    // calling pump() so capturing it doesn't depend on the coroutine starting synchronously.
    uint64_t pumpGeneration = 0;

    // True while pump() is running. The coroutine sets this flag on entry and clears it with
    // KJ_DEFER on completion, failure, or cancellation. Setting it earlier in ensurePumping()
    // could leave it stuck true if wrapIo() throws before the coroutine starts.
    bool isPumping = false;

    IncomingSide incoming;
    OutgoingSide outgoing;

    // Both close() and an automatic reply are no-ops if a Close is already queued or the
    // transport can no longer send one.
    bool shouldIgnoreClose() const {
      return outgoing.hasQueuedClose() || outgoingAborted || state.is<Released>();
    }

    // Have we detected that the peer has stopped accepting messages?
    bool outgoingAborted = false;

    // Only the latest pump's success callback gets here, so any queued Close has been sent.
    // Report an abort only if the Worker could still write. In half-open mode, receiving
    // the peer's Close ends reads but leaves writes open until the Worker replies.
    bool shouldReportWriteAbort() const {
      if (!outgoingAborted || outgoing.hasSentClose()) return false;
      return !incoming.isClosed() || incoming.receivedCloseInHalfOpenMode();
    }

    bool isDisconnectedForOnHibernate() const {
      KJ_IF_SOME(released, state.tryGet<Released>()) {
        return released.disconnectedForOnHibernate;
      }
      return false;
    }
    // Payload bytes passed to send() and not yet written. See WebSocket::getBufferedAmount(). As
    // the standard requires, this never goes down for messages that are dropped rather than
    // written, such as when the connection fails, so it keeps growing if the application keeps
    // sending to a dead connection.
    uint64_t bufferedAmount = 0;

    // Did dispatching a received message into JavaScript fail? See getDispatchFailed().
    //
    // TODO(someday): Instead of this flag, reject a promise that couple() joins with its pumps,
    //   passing the dispatch failure tagged with an exception detail that marks its origin. (The
    //   type alone cannot, since JSG converts a retryable Error to DISCONNECTED.) The request would
    //   then fail with the listener's own exception rather than the pipe's DISCONNECTED.
    kj::Pin<bool> dispatchFailed;

    // Lives inside `IoOwn<Native>` so `pump()` has no references into the V8-heap adapter when it
    // continues draining after `cancelPendingWorkForHibernation()`.
    kj::Maybe<kj::Own<WebSocketObserver>> observer;

    // Attached for ordinary (non-hibernatable) WebSockets in Durable Objects so
    // `IoContext::prepareForOnHibernate()` can disconnect them without destroying the IoContext.
    // Cleared on `release()` and when transitioning to a hibernatable WebSocket.
    kj::Maybe<kj::Own<DisconnectHook>> disconnectHook;

    // Detaches `disconnectHook` and transitions `state` to `Released`.
    void release();

    // Declared last so `Accepted::canceler` cancels any active `pump()` / `receive()` before the
    // fields above are destroyed.
    NativeState state;
  };

  struct GatedMessage {
    kj::Maybe<kj::Promise<void>> outputLock;  // must wait for this before actually sending
    kj::WebSocket::Message message;
    size_t pendingAutoResponses = 0;
    // See chargeOutgoing().
    kj::Maybe<jsg::ExternalMemoryAdjustment> memory;
  };
  using OutgoingMessagesMap = kj::Table<GatedMessage, kj::InsertionOrderIndex>;

  // Tracks hibernatable auto-response status to avoid racing between regular websocket
  // messages and auto-responses.
  struct AutoResponse {
    struct Pending {
      kj::String message;
      // Queued auto-responses are historically fire-and-forget. Completion means the pump no
      // longer owns this item, not necessarily that the send succeeded.
      kj::Own<kj::PromiseFulfiller<void>> fulfiller;
    };
    kj::Maybe<kj::Promise<void>> ongoingAutoResponse;
    // Allows a replacement adapter to wait for this adapter's pump without keeping it alive.
    kj::Maybe<kj::ForkedPromise<void>> maybePumpCompletion;
    workerd::util::Queue<Pending> pendingAutoResponseDeque;
    size_t queuedAutoResponses = 0;
    bool isPumping = false;
  };

  // Maximum allowed size for WebSocket messages
  inline static const size_t SUGGESTED_MAX_MESSAGE_SIZE = 1u << 20;

  // Maximum size of a WebSocket attachment.
  inline static const size_t MAX_ATTACHMENT_SIZE = 1024 * 16;

  // ---------------------------------------------------------------------------
  // Internal helpers (private).
  // ---------------------------------------------------------------------------

  // Creates a fresh `Native` set up in the Accepted-Hibernatable state. Used by the
  // hibernation-revival constructor.
  IoOwn<Native> initNative(IoContext& ioContext,
      kj::Rc<kj::WebSocket> ws,
      kj::Array<kj::String> tags,
      bool closedOutgoingConn);

  void dispatchOpen(jsg::Lock& js);
  void enqueueClose(jsg::Lock& js, kj::WebSocket::Close close);
  void ensurePumping(jsg::Lock& js);

  // Defers to readLoop; broken out separately so that both `accept(opts)` and
  // `internalAccept` (the URL-ctor success continuation) can launch the loop with shared
  // setup logic.
  void startReadLoop(jsg::Lock& js, kj::Maybe<kj::Rc<InputGate::CriticalSection>> cs);

  // Returns the number of pending auto-responses that should be sent before the next
  // outgoing message, advancing the queued counter. Called each time a `GatedMessage` is
  // inserted into `outgoingMessages` to guarantee ordering between user sends and
  // auto-pongs.
  size_t getPendingAutoResponseCount();

  // Drains queued outgoing messages (and any auto-responses) onto the wire. Runs without
  // an isolate lock on the IoContext's thread. Started via `Accepted::wrapIo()`, which supplies
  // `ws` and cancels the pump when the active state is torn down. The function is `static`
  // (taking `outgoingMessages`/`autoResponse`/`native` by reference, all `IoOwn`-backed) to make
  // it explicit that the pump must not touch JSG-owned state without the isolate lock.
  static kj::Promise<void> pump(IoContext& context,
      OutgoingMessagesMap& outgoingMessages,
      kj::Rc<kj::WebSocket> ws,
      Native& native,
      AutoResponse& autoResponse);

  kj::Promise<kj::Maybe<kj::Exception>> readLoop(
      kj::Maybe<kj::Rc<InputGate::CriticalSection>> cs, size_t maxMessageSize);

  void reportError(jsg::Lock& js, kj::Exception&& e);
  void reportError(jsg::Lock& js, jsg::JsRef<jsg::JsValue> err);

  void assertNoError(jsg::Lock& js);

  void tryReleaseNative(jsg::Lock& js);

  // Returns an adjustment that counts a message queued by send() with a payload of `payloadBytes`
  // as isolate external memory. The queue lives outside the V8 heap, so without this a peer that
  // never reads, or a WebSocketPair end that is never returned in a Response, lets it grow without
  // the isolate's memory limit seeing it.
  kj::Maybe<jsg::ExternalMemoryAdjustment> chargeOutgoing(size_t payloadBytes);

  // ---------------------------------------------------------------------------
  // Members retained by the legacy adapter while the EW-10817 refactor is incomplete.
  // ---------------------------------------------------------------------------

  // Back-reference to the JSG-visible shell. Used to dispatch events
  // (`JsEventTarget::from(js, shell)`) and to build a strong `jsg::Ref<WebSocket>` from
  // within adapter coroutines (`jsg::_jsgThis(&shell)`). The shell strictly outlives
  // this adapter — the adapter is owned by `shell.impl`.
  WebSocket& shell;

  kj::Maybe<kj::String> url;
  kj::Maybe<kj::String> protocol = kj::String();
  kj::Maybe<kj::String> extensions = kj::String();
  // The binaryType attribute per the WHATWG WebSocket spec. Defaults to "blob" when the
  // websocket_standard_binary_type compat flag is enabled, "arraybuffer" otherwise.
  BinaryType binaryType_ = BinaryType::ARRAYBUFFER;

  kj::Maybe<kj::Date> autoResponseTimestamp;
  // All WebSockets have this property. Starts null; can be assigned any serializable
  // value. Survives hibernation. Re-serialized on each setter call to enforce the size
  // limit.
  kj::Maybe<kj::Array<byte>> serializedAttachment;

  // True once close() or an automatic reply queues a Close. The hibernation manager needs
  // this even after the IoContext that owns farNative is gone.
  bool closedOutgoingForHib = false;

  // When YES, a server-initiated close does NOT automatically send a reciprocal close
  // frame, leaving readyState as CLOSING (2) when the close event fires. When NO (the
  // spec-compliant default with the `web_socket_auto_reply_to_close` compat flag), a
  // close reply is sent automatically and readyState is CLOSED (3) when the close event
  // fires.
  AllowHalfOpen allowHalfOpen = AllowHalfOpen::YES;

  // If any error has occurred.
  kj::Maybe<jsg::JsRef<jsg::JsValue>> error;

  // The isolate's external memory, to which queued outgoing messages are charged.
  kj::Maybe<kj::Arc<const jsg::ExternalMemoryTarget>> outgoingMemory;

  // Queue of messages to be sent. Wrapped in an IoOwn so the pump loop can safely access
  // the map without locking the isolate.
  IoOwn<OutgoingMessagesMap> outgoingMessages;

  // Auto-responses can run without a current IoContext, in the HibernationManager's read loop.
  // The owning IoContext can be destroyed while the HibernationManager still holds this WebSocket
  // (an actor abort, or a reset that skips hibernation, does it), so code that may run outside it
  // must use `tryGetWithoutCurrentContext()`.
  IoOwn<AutoResponse> autoResponseStatus;

  // The underlying native WebSocket (or a promise that will emplace one). Declared after
  // `outgoingMessages` and `autoResponseStatus` so destroying `farNative` cancels `pump()` via
  // `Accepted::canceler` before those `IoOwn`s are released. State transition diagram:
  //   - Starts as AwaitingConnection if the `WebSocket(url)` ctor is used.
  //   - Starts as AwaitingAcceptanceOrCoupling if the `WebSocket(native)` ctor is used.
  //   - Transitions from AwaitingConnection to AwaitingAcceptanceOrCoupling when the
  //     native connection is established and to Accepted once the read loop starts.
  //   - Transitions from AwaitingConnection to Released when connection establishment
  //     fails.
  //   - Transitions from AwaitingAcceptanceOrCoupling to Accepted when it is accepted.
  //   - Transitions from AwaitingAcceptanceOrCoupling to Released when it is coupled to
  //     another web socket.
  //   - Transitions from Accepted to Released when outgoing pump is done and either both
  //     directions have seen "close" messages or an error has occurred.
  IoOwn<Native> farNative;

  // The other end of a WebSocketPair, when applicable. Held as a WeakRef to avoid a
  // strong-ref cycle that would prevent GC of either end.
  kj::Maybe<jsg::WeakRef<WebSocket>> peer;
};

}  // namespace workerd::api
