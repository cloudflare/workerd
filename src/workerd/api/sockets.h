// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/js-abort-signal.h>
#include <workerd/api/js-readable-stream.h>
#include <workerd/api/js-writable-stream.h>
#include <workerd/api/service-stub.h>
#include <workerd/io/datagram-channel.h>
#include <workerd/io/features.h>
#include <workerd/io/io-own.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/modules-new.h>
#include <workerd/jsg/url.h>
#include <workerd/util/wait-list.h>

#include <kj/mutex.h>
#include <kj/refcount.h>
#include <kj/sticky-flag.h>
#include <kj/vector.h>

namespace workerd {

// A DatagramChannel wrapper that can be disconnected, mirroring
// workerd::NeuterableIoStream (src/workerd/util/stream-utils.h). Used when a DatagramChannel is
// borrowed by reference for the duration of a single dispatch (see
// ServiceWorkerGlobalScope::connectUdp()): the wrapper forwards to the real channel until
// neuter()'d, at which point further calls fail cleanly instead of touching a reference that may
// no longer be meaningful to use (e.g. after the dispatch's own promise has settled).
class NeuterableDatagramChannel: public DatagramChannel, public kj::Refcounted {
 public:
  virtual void neuter(kj::Exception ex) = 0;
};

kj::Rc<NeuterableDatagramChannel> newNeuterableDatagramChannel(DatagramChannel&);

}  // namespace workerd

namespace workerd::api {

class Fetcher;

enum class SecureTransportKind {
  // plain-text
  OFF,
  // plain-text at first, with `startTls` available to upgrade at a later time
  STARTTLS,
  // TLS enabled immediately
  ON,
};

enum class SocketProtocol {
  // A byte-stream socket (TCP).
  TCP,
  // A datagram socket (UDP).
  UDP,
};

struct SocketAddress {
  kj::String hostname;
  uint16_t port;
  JSG_STRUCT(hostname, port);
};

struct SocketInfo {
  // The remote address — i.e. the address on the other side of the socket. For outbound sockets
  // created via `connect()`, this is the "host:port" string that was passed to `connect()`. For
  // inbound sockets delivered to a worker's `connect(socket)` handler, this is the address of the
  // client on whose behalf the tunnel was established, when the peer supplied one.
  jsg::Optional<kj::String> remoteAddress;

  // The local address — i.e. the address on this side of the socket. For outbound sockets created
  // via `connect()`, we don't have a useful value to provide and leave it empty. For inbound
  // sockets delivered to a worker's `connect(socket)` handler, this is populated with the CONNECT
  // authority (the "host:port" string the caller passed to `fetcher.connect(...)`), since from the
  // handler's perspective that is the address the peer asked to connect to on this end.
  jsg::Optional<kj::String> localAddress;

  // TLS metadata associated with this logical socket. Absent (`undefined`) on plaintext inbound
  // sockets and on outbound sockets created via `connect()` (including `secureTransport: "on"`
  // and `startTls()`, which do not currently surface negotiated TLS metadata). On inbound sockets
  // delivered to a worker's `connect(socket)` handler, present when the transport reported TLS;
  // an empty object means TLS was reported without any modeled metadata, such as a ClientHello
  // without SNI.
  jsg::Optional<SocketTlsInfo> tls;
  JSG_STRUCT(remoteAddress, localAddress, tls);
};

using AnySocketAddress = kj::OneOf<SocketAddress, kj::String>;

struct SocketOptions {
  jsg::Optional<kj::String> secureTransport;
  bool allowHalfOpen = false;
  jsg::Optional<uint64_t> highWaterMark;
  jsg::Optional<kj::String> protocol;
  JSG_STRUCT(secureTransport, allowHalfOpen, highWaterMark, protocol);
  JSG_STRUCT_TS_OVERRIDE_DYNAMIC(CompatibilityFlags::Reader flags) {
    if (flags.getUdpEgress()) {
      JSG_TS_OVERRIDE({
        protocol?: 'tcp' | 'udp';
        allowHalfOpen?: boolean;
      });
    } else {
      JSG_TS_OVERRIDE({ protocol: never; });
    }
  }
  JSG_MEMORY_INFO(SocketOptions) {
    tracker.trackField("secureTransport", secureTransport);
    tracker.trackField("protocol", protocol);
  }
};

struct TlsOptions {
  jsg::Optional<kj::String> expectedServerHostname;
  JSG_STRUCT(expectedServerHostname);
};

struct ProxyToOptions {
  // Aborting the signal fails the relay and tears down both connections.
  jsg::Optional<JsAbortSignal> signal;
  JSG_STRUCT(signal);
};

// The errno names of the first recognized read and write failures on a socket's connection. The
// connection's stream records them in I/O code, without the isolate lock, and the Socket that
// reads them may be destroyed on another thread that holds the lock, so the count is atomic and
// the names are guarded by a mutex.
struct SocketStreamErrnos final: public kj::AtomicRefcounted {
  struct Names {
    kj::Maybe<kj::StringPtr> read;
    kj::Maybe<kj::StringPtr> write;
  };
  kj::MutexGuarded<Names> names;
};

// Cross-context read-cancel and close notification for a UDP Socket. Shared between the Socket
// object (which another request may hold when closing a shared node:dgram server) and the socket's
// owning DatagramReadState and ConnectionData.
struct DatagramSocketLifecycle final: public kj::AtomicRefcounted {
  CrossThreadWaitList readCanceled;
  CrossThreadWaitList closed;
};

// The answer to a CONNECT delivered to a connect() handler, when the peer asked for TLS from the
// start. The handler can't run that handshake, so the runtime doesn't accept such a connection on
// delivery. The handler accepts it with Socket::accept() once it has made the connection secure
// further along. Until then the peer's `opened` stays pending, and nothing crosses the connection
// in either direction: see whenAccepted().
//
// ServiceWorkerGlobalScope::connect() creates one and abandons it when the handler finishes, since
// `response` lives only that long.
class ConnectAcceptance final {
 public:
  ConnectAcceptance(kj::HttpService::ConnectResponse& response, const kj::HttpHeaderTable& table)
      : state(Pending{response}),
        headers(table) {}

  // Why a connection fails when its handler finishes without accepting it.
  static constexpr kj::StringPtr UNACCEPTED_REASON =
      "The connect() handler finished without accepting a connection that requested "
      "secureTransport 'on'. Call socket.accept() once the connection is secure."_kj;

  // Accepts the connection. Accepting it again does nothing, and accepting a connection that has
  // already failed throws the reason it failed.
  void accept();

  // Fails the connection with `reason`, if it hasn't been accepted or failed already.
  void fail(kj::StringPtr reason);

  // Gives up `response` without answering it, because it is about to go away: the handler has
  // finished, and whatever finishes the request answers the peer instead. Returns whether the
  // connection was still waiting to be accepted. A later accept() throws `reason`.
  bool abandon(kj::StringPtr reason);

  bool isPending() const {
    return state.is<Pending>();
  }

  // Resolves once the connection is accepted, and rejects once it has failed or been abandoned.
  // The handler's socket reads and writes through a stream that waits for this, so that the
  // peer's early writes stay in the transport, under backpressure, until there is somewhere secure
  // for them to go, and are never read at all if the connection fails.
  kj::Promise<void> whenAccepted() {
    return accepted.whenSignaled();
  }

 private:
  struct Pending {
    kj::HttpService::ConnectResponse& response;
  };
  struct Accepted {};
  struct Failed {
    kj::String reason;
  };
  kj::OneOf<Pending, Accepted, Failed> state;
  kj::HttpHeaders headers;
  kj::StickyFlag accepted;

  void setFailed(kj::StringPtr reason);
};

// The relay that proxyTo() runs on the socket passed to a connect() handler. The handler's
// connection stays open until the relay ends, not just until the handler finishes, so a handler can
// hand its socket to proxyTo() and return without waiting for anything.
//
// ServiceWorkerGlobalScope::connect() creates one for each handler and waits on whenEnded() once
// the handler has finished.
class ConnectHandlerRelay final {
 public:
  // Whether the handler has finished, after which its connection closes and can't be relayed.
  bool isHandlerFinished() const {
    return handlerFinished;
  }

  // Records the relay that proxyTo() started on the handler's socket. Resolves once the relay has
  // ended, whatever its outcome, which the socket's `closed` reports.
  void start(kj::Promise<void> relay);

  // Records that the handler has finished, however it finished: a handler that throws leaves its
  // connection neutered too.
  void markHandlerFinished() {
    handlerFinished = true;
  }

  // Records that the handler has finished normally. Resolves once the relay ends, at once if the
  // handler never started one. A relay that fails doesn't fail the handler's request.
  kj::Promise<void> whenEnded();

 private:
  kj::Maybe<kj::Promise<void>> relay;
  bool handlerFinished = false;
};

// Tracks when the downstream WorkerInterface::connect() promise has ended (resolved, rejected, or
// been canceled), so EOF teardown can wait for the peer's connect() handler to observe our
// write-side EOF and finish before dropping the connection stream that owns that promise.
class ConnectSettlement final: public kj::Refcounted {
 public:
  void markSettled() {
    settled = true;
    flag.signal();
  }

  // Returns a promise that resolves when the downstream connect() promise ends, or kj::none if it
  // has already settled.
  kj::Maybe<kj::Promise<void>> whenSettled() {
    if (settled) {
      return kj::none;
    }
    return flag.whenSignaled();
  }

 private:
  bool settled = false;
  kj::StickyFlag flag;
};

// Adapts `workerInterface` to an HttpClient like asHttpClient(), while signaling `settlement` once
// the downstream connect() promise ends.
kj::Own<kj::HttpClient> asHttpClientForConnect(
    kj::Own<WorkerInterface> workerInterface, kj::Rc<ConnectSettlement> settlement);

class Socket: public jsg::Object {
 public:
  Socket(jsg::Lock& js,
      IoContext& context,
      kj::OneOf<kj::Rc<kj::AsyncIoStream>, kj::Rc<DatagramChannel>> connectionStream,
      kj::Maybe<kj::String> remoteAddress,
      kj::Maybe<kj::String> localAddress,
      kj::Maybe<SocketTlsInfo> tls,
      JsReadableStream readableParam,
      JsWritableStream writable,
      jsg::PromiseResolverPair<void> closedPrPair,
      kj::Promise<void> watchForDisconnectTask,
      jsg::Optional<SocketOptions> options,
      kj::Own<kj::TlsStarterCallback> tlsStarter,
      SecureTransportKind secureTransport,
      SocketProtocol protocol,
      kj::Maybe<kj::String> domain,
      bool isDefaultFetchPort,
      jsg::PromiseResolverPair<SocketInfo> openedPrPair)
      : connectionData(context.createObject<ConnectionData>(
            kj::mv(tlsStarter), kj::mv(connectionStream), kj::mv(watchForDisconnectTask))),
        readable(kj::mv(readableParam)),
        writable(kj::mv(writable)),
        closedResolver(kj::mv(closedPrPair.resolver)),
        closedPromiseCopy(closedPrPair.promise.whenResolved(js)),
        closedPromise(kj::mv(closedPrPair.promise)),
        options(kj::mv(options)),
        remoteAddress(kj::mv(remoteAddress)),
        localAddress(kj::mv(localAddress)),
        tls(kj::mv(tls)),
        secureTransport(secureTransport),
        protocol(protocol),
        domain(kj::mv(domain)),
        isDefaultFetchPort(isDefaultFetchPort),
        openedResolver(kj::mv(openedPrPair.resolver)),
        openedPromiseCopy(openedPrPair.promise.whenResolved(js)),
        openedPromise(kj::mv(openedPrPair.promise)) {};

  JsReadableStream getReadable(jsg::Lock& js) {
    return readable.addRef(js);
  }
  JsWritableStream getWritable(jsg::Lock& js) {
    return writable.addRef(js);
  }
  jsg::MemoizedIdentity<jsg::Promise<void>>& getClosed() {
    return closedPromise;
  }
  jsg::MemoizedIdentity<jsg::Promise<SocketInfo>>& getOpened() {
    return openedPromise;
  }

  // The errno name of the failed connection attempt that rejected `opened`, when its cause was
  // recognized. See connectErrnoName().
  kj::Maybe<kj::StringPtr> getConnectErrno() {
    return connectErrno;
  }

  kj::Maybe<kj::StringPtr> getReadErrno() {
    KJ_IF_SOME(e, streamErrnos) {
      return e->names.lockShared()->read;
    }
    return kj::none;
  }
  kj::Maybe<kj::StringPtr> getWriteErrno() {
    KJ_IF_SOME(e, streamErrnos) {
      return e->names.lockShared()->write;
    }
    return kj::none;
  }
  void setStreamErrnos(kj::Arc<SocketStreamErrnos> errnos) {
    streamErrnos = kj::mv(errnos);
  }
  void setDatagramLifecycle(kj::Arc<DatagramSocketLifecycle> lifecycle) {
    KJ_IF_SOME(data, connectionData) {
      data->datagramLifecycle = lifecycle.addRef();
    }
    datagramLifecycle = kj::mv(lifecycle);
  }

  // Records the settlement tracker for a socket backed by WorkerInterface::connect(), so EOF
  // teardown can wait for the downstream connect() handler to finish before dropping the
  // connection stream.
  void setConnectSettlement(kj::Rc<ConnectSettlement> settlement);

  bool getUpgraded() const {
    return upgraded;
  }

  kj::StringPtr getSecureTransport() const {
    switch (secureTransport) {
      case SecureTransportKind::OFF:
        return "off"_kj;
      case SecureTransportKind::STARTTLS:
        return "starttls"_kj;
      case SecureTransportKind::ON:
        return "on"_kj;
    }
  }

  kj::StringPtr getProtocol() const {
    switch (protocol) {
      case SocketProtocol::TCP:
        return "tcp"_kj;
      case SocketProtocol::UDP:
        return "udp"_kj;
    }
    KJ_UNREACHABLE;
  }

  // Marks this socket as the one passed to a connect() handler whose peer asked for TLS from the
  // start, so that the connection waits for accept().
  void setAcceptance(IoOwn<ConnectAcceptance> acceptance);

  // Records the promise that the connect() handler which received this socket returned. Once it
  // has settled, the handler has finished and its socket no longer answers the peer.
  void setConnectHandlerPromise(jsg::Lock& js, jsg::JsPromise promise);

  // Accepts a connection whose peer asked for TLS from the start, which the handler sees as
  // `secureTransport` 'on'. The handler calls it once it has made the connection secure, after
  // which the peer's `opened` resolves. Accepting again does nothing. Throws once the handler has
  // finished without accepting.
  void accept(jsg::Lock& js);

  // Takes ownership of the underlying connection stream, detaching the readable and writable streams.
  // This is a destructive operation that renders the Socket unusable for further I/O operations.
  kj::Own<kj::AsyncIoStream> takeConnectionStream(jsg::Lock& js);

  // Closes the socket connection.
  //
  // The closure is only performed after the socket connection is properly
  // established through any configured proxy. This method also flushes the writable stream prior to
  // closing. The connection is closed even if the flush fails, as it can while a pipe is writing
  // to the writable; `closed` then rejects with the flush's error.
  jsg::Promise<void> close(jsg::Lock& js);

  // Marks this socket as the one passed to a connect() handler, whose connection stays open for a
  // relay that proxyTo() runs on it.
  void setHandlerRelay(IoOwn<ConnectHandlerRelay> relay);

  // Relays this socket to the other one in both directions, until both directions have ended.
  // The relay is the runtime's from then on: proxyTo() returns nothing to wait for, and both
  // sockets' readable and writable are locked to it. When it ends, both sockets close and their
  // `closed` resolves, or rejects with the reason if the relay fails. A failure in either direction,
  // or aborting `options.signal`, tears down both connections.
  //
  // Each direction ends on its own, whatever either socket's allowHalfOpen says: when one
  // connection reaches EOF, the relay closes the other's write side and keeps relaying the
  // opposite direction until it ends too.
  //
  // A connect() handler can relay its socket and return at once: its connection stays open until
  // the relay ends. A relay that fails doesn't fail the handler's request: its outcome is reported
  // only through `closed`. See ConnectHandlerRelay.
  //
  // A relay of any other sockets is kept going after the request has finished as a
  // ctx.waitUntil() task would be, and is subject to the same limits.
  void proxyTo(jsg::Lock& js, jsg::Ref<Socket> other, jsg::Optional<ProxyToOptions> options);

  // Flushes write buffers then performs a TLS handshake on the current Socket connection.
  // The current `Socket` instance is closed and its readable/writable instances are also closed.
  // All new operations should be performed on the new `Socket` instance.
  jsg::Ref<Socket> startTls(jsg::Lock& js, jsg::Optional<TlsOptions> options);

  // Sets up relevant callbacks to handle the case when the proxy rejects our connection.
  // The first variant is useful for connections established using HTTP connect. The latter is for
  // connections established any other way, where the lack of an exception indicates we connected
  // successfully.
  void handleProxyStatus(jsg::Lock& js, kj::Promise<kj::HttpClient::ConnectRequest::Status> status);

  // Sets up relevant callbacks to handle the case when the proxy rejects our connection.
  // The first variant is useful for connections established using HTTP connect. The latter is for
  // connections established any other way, where the lack of an exception indicates we connected
  // successfully.
  void handleProxyStatus(jsg::Lock& js, kj::Promise<kj::Maybe<kj::Exception>> status);

  void handleReadableEof(jsg::Lock& js, jsg::Promise<void> onEof);
  // Sets up relevant callbacks to handle the case when the readable stream reaches EOF.

  // Resolves the `closed` promise when `disconnected` (from watchForDisconnect()) reports a
  // disconnect. This attaches jsg `.then()` continuations, so it must run in a JS-executing context:
  // directly in setupSocket(), or deferred to a microtask in deserialize() (which runs under a scope
  // that forbids JS execution).
  void wireClosedToDisconnect(jsg::Lock& js, kj::Promise<bool> disconnected);

  // Observes the `opened` promise and records its settled state in `openedState`. Must be called
  // after allocation (it refers to this Socket through JSG_THIS_WEAK, which requires an initialized
  // refcount). This lets serialize() reject transfers of sockets that haven't finished connecting.
  void trackOpenedState(jsg::Lock& js);

  // True if this socket's underlying connection is still open and owned by the current IoContext.
  bool isOwnedByCurrentIoContext();

  // Cancels the readable side of a UDP socket on its owning IoContext. When called from another
  // IoContext, resolves once the underlying datagram connection has closed; when called from the
  // owning IoContext (or with no active IoContext), resolves immediately.
  jsg::Promise<void> closeDatagramFlow(jsg::Lock& js);

  // RPC serialization support
  void serialize(jsg::Lock& js, jsg::Serializer& serializer);

  // Claims the socket prebuilt by RpcDeserializerExternalHandler::prepare() (see
  // hydrateRpcSocket below). The TypeHandler unwraps the prebuilt slot's wrapped socket -- a
  // read of the wrapper's CppHeap pointer, safe under the deserializer's no-JS scope.
  static jsg::Ref<Socket> deserialize(jsg::Lock& js,
      rpc::SerializationTag tag,
      jsg::Deserializer& deserializer,
      const jsg::TypeHandler<jsg::Ref<Socket>>& socketHandler);

  JSG_RESOURCE_TYPE(Socket, CompatibilityFlags::Reader flags) {
    JSG_READONLY_PROTOTYPE_PROPERTY(readable, getReadable);
    JSG_READONLY_PROTOTYPE_PROPERTY(writable, getWritable);
    JSG_READONLY_PROTOTYPE_PROPERTY(closed, getClosed);
    JSG_READONLY_PROTOTYPE_PROPERTY(opened, getOpened);
    JSG_READONLY_PROTOTYPE_PROPERTY(upgraded, getUpgraded);
    JSG_READONLY_PROTOTYPE_PROPERTY(secureTransport, getSecureTransport);
    if (isUdpIngressEnabled(flags) || flags.getUdpEgress()) {
      // non-standard extension, not part of the proposed sockets spec
      JSG_READONLY_PROTOTYPE_PROPERTY(protocol, getProtocol);
      JSG_TS_OVERRIDE({
        get secureTransport(): 'on' | 'off' | 'starttls';
        get protocol(): 'tcp' | 'udp';
      });
    } else {
      JSG_TS_OVERRIDE({
        get secureTransport(): 'on' | 'off' | 'starttls';
      });
    }
    JSG_METHOD(close);
    JSG_METHOD(startTls);
    if (flags.getWorkerdExperimental()) {
      JSG_METHOD(proxyTo);
    }
    if (flags.getConnectHandlerImmediateTls()) {
      JSG_METHOD(accept);
    }
  }

  JSG_SERIALIZABLE(rpc::SerializationTag::SOCKET);

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackFieldWithSize("connectionData", sizeof(IoOwn<ConnectionData>));
    tracker.trackFieldWithSize("drainingConnection", sizeof(IoOwn<kj::Promise<void>>));
    readable.visitForMemoryInfo(tracker);
    writable.visitForMemoryInfo(tracker);
    tracker.trackField("closedResolver", closedResolver);
    tracker.trackField("closedPromiseCopy", closedPromiseCopy);
    tracker.trackField("closedPromise", closedPromise);
    tracker.trackField("options", options);
    tracker.trackField("domain", domain);
    tracker.trackField("openedResolver", openedResolver);
    tracker.trackField("openedPromiseCopy", openedPromiseCopy);
    tracker.trackField("openedPromise", openedPromise);
    tracker.trackField("connectHandlerPromise", connectHandlerPromise);
  }

 private:
  struct ConnectionData {
    // A TCP socket's underlying stream, or a UDP socket's underlying datagram channel. UDP
    // sockets have no AsyncIoStream: DatagramChannel::receive()/send() replace tryRead()/write()
    // so that datagram boundaries can never be merged or split.
    kj::OneOf<kj::Rc<kj::AsyncIoStream>, kj::Rc<DatagramChannel>> connectionStream;
    kj::Maybe<kj::Promise<void>> watchForDisconnectTask;
    // tlsStarter must be declared after connectionStream so that it is destroyed first, since it
    // holds a reference that keeps the connection alive.
    kj::Rc<kj::TlsStarterCallback> tlsStarter;
    kj::Maybe<kj::Rc<ConnectSettlement>> connectSettlement;
    kj::Maybe<kj::Arc<DatagramSocketLifecycle>> datagramLifecycle;
    ConnectionData(kj::Rc<kj::TlsStarterCallback> tlsStarter,
        kj::OneOf<kj::Rc<kj::AsyncIoStream>, kj::Rc<DatagramChannel>> connectionStream,
        kj::Promise<void> disconnectTask)
        : connectionStream(kj::mv(connectionStream)),
          watchForDisconnectTask(kj::mv(disconnectTask)),
          tlsStarter(kj::mv(tlsStarter)) {}
    KJ_DISALLOW_COPY(ConnectionData);
    ConnectionData(ConnectionData&&) = default;
    ConnectionData& operator=(ConnectionData&&) = delete;
    ~ConnectionData() noexcept(false) {
      // Only wake cross-context close waiters here (do not call channel->close()): GC collecting a
      // Socket wrapper while streams are still held must not close the shared datagram channel.
      // Moving Maybe<Arc<...>> leaves the source as kj::none, so a moved-from ConnectionData is a
      // no-op on destruction.
      KJ_IF_SOME(lifecycle, datagramLifecycle) {
        lifecycle->closed.fulfill();
      }
    }
  };
  kj::Maybe<IoOwn<ConnectionData>> connectionData;

  // Holds a socket's ConnectionData after both directions have ended until its downstream
  // WorkerInterface::connect() promise settles or a bounded drain timeout expires, so EOF teardown
  // does not cancel a peer connect() handler before it observes our write-side EOF and finishes.
  //
  // Stored in an IoOwn rather than IoContext::waitUntilTasks so it does not keep the request's
  // wait-until queue open, while close(), GC, IoContext teardown, or the timeout bound cancels the
  // wait and drops the connection so a lingering peer handler cannot hold request metrics or actor
  // keepalives open indefinitely.
  kj::Maybe<IoOwn<kj::Promise<void>>> drainingConnection;

  JsReadableStream readable;
  JsWritableStream writable;
  // This fulfiller is used to resolve the `closedPromise` below.
  jsg::Promise<void>::Resolver closedResolver;
  // Copy kept so that it can be returned from `close`.
  jsg::Promise<void> closedPromiseCopy;
  // Memoized copy that is returned by the `closed` attribute.
  jsg::MemoizedIdentity<jsg::Promise<void>> closedPromise;
  jsg::Optional<SocketOptions> options;
  kj::Maybe<kj::String> remoteAddress;
  kj::Maybe<kj::String> localAddress;
  kj::Maybe<SocketTlsInfo> tls;
  // Set to true when the socket is upgraded to a secure one.
  bool upgraded = false;
  SecureTransportKind secureTransport;
  SocketProtocol protocol;
  // The domain/ip this socket is connected to. Used for startTls.
  kj::Maybe<kj::String> domain;
  // Set on the socket passed to a connect() handler whose peer asked for TLS from the start: the
  // pending answer to the peer, which the handler gives with accept().
  kj::Maybe<IoOwn<ConnectAcceptance>> acceptance;
  // Set on the socket passed to a connect() handler whose peer asked for TLS from the start, once
  // the handler has returned: the promise it returned.
  kj::Maybe<jsg::JsRef<jsg::JsPromise>> connectHandlerPromise;
  // Set on the socket passed to a connect() handler: where proxyTo() hands the handler the relay
  // that its connection stays open for.
  kj::Maybe<IoOwn<ConnectHandlerRelay>> handlerRelay;
  // Set once proxyTo() has handed this socket to a relay, which settles `closed` when it ends.
  bool isRelayed = false;
  // Set once the connection has ended without close(): the peer disconnected, or the connection
  // attempt failed.
  bool isDisconnected = false;
  // Whether the port this socket connected to is 80/443. Used for nicer errors.
  bool isDefaultFetchPort;
  kj::Maybe<kj::StringPtr> connectErrno;
  kj::Maybe<kj::Arc<SocketStreamErrnos>> streamErrnos;
  kj::Maybe<kj::Arc<DatagramSocketLifecycle>> datagramLifecycle;
  // This fulfiller is used to resolve the `openedPromise` below.
  jsg::Promise<SocketInfo>::Resolver openedResolver;
  // Copy kept so that it can be used in `close`.
  jsg::Promise<void> openedPromiseCopy;
  jsg::MemoizedIdentity<jsg::Promise<SocketInfo>> openedPromise;
  // Used to keep track of a pending `close` operation on the socket.
  bool isClosing = false;

  // Tracks the settled state of `openedPromise`. A Socket can only be serialized for RPC transfer
  // once its connection has been established (OPENED); serializing while still PENDING or after a
  // FAILED connection throws, since serialize() is synchronous and cannot await `opened`.
  enum class OpenedState : uint8_t { PENDING, OPENED, FAILED };
  OpenedState openedState = OpenedState::PENDING;

  // Materializes transferred sockets (including marking them OPENED); see its declaration below.
  friend jsg::Ref<Socket> hydrateRpcSocket(jsg::Lock& js,
      IoContext& ioContext,
      rpc::JsValue::External::Reader socketExternal,
      rpc::JsValue::External::Reader readableExternal,
      rpc::JsValue::External::Reader writableExternal);

  kj::Promise<kj::Own<kj::AsyncIoStream>> processConnection();
  jsg::Promise<void> maybeCloseWriteSide(jsg::Lock& js);
  // Cancels the disconnect watcher once `closed` has been settled while the writable still has a
  // close() or flush() queued. The connection stays open, so that operation reaches the peer.
  void cancelDisconnectWatcher();
  jsg::Promise<void> closeImplOld(jsg::Lock& js);
  jsg::Promise<void> closeImplNew(jsg::Lock& js);

  // Helper method for handleProxyStatus implementations.
  void handleProxyError(jsg::Lock& js, kj::Exception e);
  void closeConnection();
  void releaseConnectionAfterEof();

  // Neutralizes the socket's streams when its connection is handed to another owner (startTls(),
  // takeConnectionStream()), releasing their hold on the connection.
  void detachStreams(jsg::Lock& js);

  // Throws if proxyTo() can't hand this socket to a relay.
  void requireRelayable(jsg::Lock& js);

  // Closes the socket once its relay has ended, settling `closed` with `error` if it failed.
  void endRelay(jsg::Lock& js, kj::Maybe<jsg::Value> error);

  // Whether the connect() handler that received this socket has finished, which it has once the
  // promise it returned has settled. The runtime abandons the acceptance only afterwards, from KJ,
  // once the JavaScript queued in the meantime has run, so until then the socket checks this
  // before it answers the peer.
  bool isConnectHandlerFinished(jsg::Lock& js);

  // Answers the peer with a failure because the socket closed before accepting the connection,
  // unless the handler has finished: then whatever finishes its request answers instead.
  void failPendingAcceptance(jsg::Lock& js);

  void resolveFulfiller(jsg::Lock& js, kj::Maybe<kj::Exception> maybeErr) {
    KJ_IF_SOME(err, maybeErr) {
      closedResolver.reject(js, err.clone());
    } else {
      closedResolver.resolve(js);
    }
  };

  void errorHandler(jsg::Lock& js, jsg::Value err) {
    auto jsException = err.getHandle(js);
    resolveFulfiller(js, jsg::createTunneledException(js.v8Isolate, jsException));
  };

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(readable, writable, closedResolver, closedPromiseCopy, closedPromise,
        openedResolver, openedPromiseCopy, openedPromise, connectHandlerPromise);
  }
};

jsg::Ref<Socket> setupSocket(jsg::Lock& js,
    kj::Own<kj::AsyncIoStream> connection,
    kj::Maybe<kj::String> remoteAddress,
    kj::Maybe<kj::String> localAddress,
    kj::Maybe<SocketTlsInfo> tls,
    jsg::Optional<SocketOptions> options,
    kj::Own<kj::TlsStarterCallback> tlsStarter,
    SecureTransportKind secureTransport,
    kj::Maybe<kj::String> domain,
    bool isDefaultFetchPort,
    kj::Maybe<jsg::PromiseResolverPair<SocketInfo>> maybeOpenedPrPair);

jsg::Ref<Socket> setupSocket(jsg::Lock& js,
    kj::Own<kj::AsyncIoStream> connection,
    kj::Maybe<kj::String> remoteAddress,
    kj::Maybe<kj::String> localAddress,
    kj::Maybe<SocketTlsInfo> tls,
    jsg::Optional<SocketOptions> options,
    kj::Own<kj::TlsStarterCallback> tlsStarter,
    SecureTransportKind secureTransport,
    SocketProtocol protocol,
    kj::Maybe<kj::String> domain,
    bool isDefaultFetchPort,
    kj::Maybe<jsg::PromiseResolverPair<SocketInfo>> maybeOpenedPrPair);

// Builds a datagram (UDP) Socket around `channel`. Unlike setupSocket(), the readable and
// writable streams are value-mode: each chunk read or written corresponds to exactly one
// datagram, since kj::AsyncIoStream's byte-stream semantics cannot preserve datagram boundaries.
// There is no secureTransport/startTls surface (always SecureTransportKind::OFF) and no
// allowHalfOpen option. Read EOF leaves the writable usable, preserving ingress behavior for
// buffered pipes and final replies. socket.close() drains writes via DatagramStream::end(),
// releases the channel and settles `closed`.
jsg::Ref<Socket> setupDatagramSocket(jsg::Lock& js,
    kj::Own<DatagramChannel> channel,
    kj::Maybe<kj::String> remoteAddress,
    kj::Maybe<kj::String> localAddress,
    kj::Promise<kj::Maybe<kj::Exception>> status);

// An outbound UDP open, routed through the same channel as other subrequests. The target
// fulfills `connected` only after its network policy and socket/session setup have succeeded.
// Unlike UdpConnectCustomEvent, this event does not invoke a Worker's ingress handler.
class UdpEgressCustomEvent final: public WorkerInterface::CustomEvent, public kj::Refcounted {
 public:
  UdpEgressCustomEvent(
      kj::String host, kj::Own<kj::PromiseFulfiller<kj::Own<DatagramChannel>>> connected)
      : host(kj::mv(host)),
        connected(kj::mv(connected)) {}

  kj::StringPtr getHost() const {
    return host;
  }
  kj::Promise<Result> complete(kj::Promise<kj::Own<DatagramChannel>> channel);
  void attachToConnection(kj::Own<void> lifetime) {
    connectionLifetimes.add(kj::mv(lifetime));
  }
  kj::Promise<Result> run(kj::Own<IoContext_IncomingRequest>,
      kj::Maybe<kj::StringPtr>,
      kj::Maybe<Worker_VersionInfo>,
      Frankenvalue,
      kj::TaskSet&,
      bool) override;
  kj::Promise<Result> sendRpc(capnp::HttpOverCapnpFactory&,
      capnp::ByteStreamFactory&,
      FrankenvalueHandler&,
      rpc::EventDispatcher::Client dispatcher) override;
  kj::Promise<Result> notSupported() override;
  void failed(const kj::Exception& exception) override {
    connected->reject(exception.clone());
  }
  uint16_t getType() override {
    return EVENT_TYPE;
  }
  tracing::EventInfo getEventInfo() const override;
  static constexpr uint16_t EVENT_TYPE = 16;

  using OpenUdpContext =
      capnp::CallContext<rpc::EventDispatcher::OpenUdpParams, rpc::EventDispatcher::OpenUdpResults>;
  static kj::Promise<void> receiveRpc(OpenUdpContext context, kj::Own<WorkerInterface> worker);
  static kj::Promise<void> receiveRpc(
      OpenUdpContext context, WorkerInterface& worker, kj::Own<void> ownWorker);

 private:
  kj::String host;
  kj::Own<kj::PromiseFulfiller<kj::Own<DatagramChannel>>> connected;
  kj::Vector<kj::Own<void>> connectionLifetimes;
};

// A WorkerInterface::CustomEvent that delivers a single UDP flow to a worker's exported
// `connect(socket)` handler. Unlike TCP ingress, this bypasses kj::HttpService::connect()
// entirely (there is no CONNECT tunnel, no headers, and no ConnectResponse to accept/reject): the
// listener that owns `channel` constructs this event directly and calls
// WorkerInterface::customEvent() with it, exactly as Queue/Alarm/Scheduled events do for their own
// non-HTTP-shaped triggers.
//
// `channel` is borrowed, not owned: the listener that constructs this event attaches the
// underlying flow's ownership to the same task that dispatches this event (see
// Server::UdpListener::dispatch()), so it is guaranteed to outlive every call made through this
// event, exactly as kj::HttpService::connect()'s `connection` reference outlives its dispatch.
class UdpConnectCustomEvent final: public WorkerInterface::CustomEvent {
 public:
  UdpConnectCustomEvent(kj::String host, DatagramChannel& channel)
      : host(kj::mv(host)),
        channel(channel) {}

  kj::Promise<Result> run(kj::Own<IoContext_IncomingRequest> incomingRequest,
      kj::Maybe<kj::StringPtr> entrypointName,
      kj::Maybe<Worker_VersionInfo> versionInfo,
      Frankenvalue props,
      kj::TaskSet& waitUntilTasks,
      bool isDynamicDispatch) override;

  kj::Promise<Result> sendRpc(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory,
      FrankenvalueHandler& frankenvalueHandler,
      rpc::EventDispatcher::Client dispatcher) override;

  using UdpConnectContext = capnp::CallContext<rpc::EventDispatcher::UdpConnectParams,
      rpc::EventDispatcher::UdpConnectResults>;
  static kj::Promise<void> receiveRpc(UdpConnectContext context, WorkerInterface& worker);

  kj::Promise<Result> notSupported() override {
    KJ_UNIMPLEMENTED("udp connect event not supported");
  }

  static constexpr uint16_t EVENT_TYPE = 14;
  uint16_t getType() override {
    return EVENT_TYPE;
  }

  tracing::EventInfo getEventInfo() const override;

 private:
  kj::String host;
  DatagramChannel& channel;
};

jsg::Ref<Socket> connectImpl(jsg::Lock& js,
    kj::Maybe<ServiceStub> fetcher,
    AnySocketAddress address,
    jsg::Optional<SocketOptions> options);

// Wires up startTls() for a tunnel whose transport cannot perform a TLS handshake itself, but
// whose peer is another Socket reached over one of our internal transports -- that is, a
// worker-to-worker connect(), whether the two workers share a process (the tunnel is a
// kj::newTwoWayPipe()) or talk over http-over-capnp.
//
// `peerStarter` is the empty callback slot the peer handed us in kj::HttpConnectSettings; filling
// it in is what makes the peer's startTls() work. The returned slot is for the local connect
// handler's side of the tunnel.
//
// Neither side encrypts anything: these bytes never leave Cloudflare's internal transport, so
// there is nothing here for TLS to protect. What the two sides actually need from each other is
// agreement on the point in the byte stream where the upgrade takes effect since the protocol
// being spoken negotiates the upgrade in-band (SMTP's STARTTLS, Postgres' SSLRequest etc.) and each
// side hands its stream to a fresh Socket at that point. Thus each side's startTls() completes only
// once the other side has called startTls() too - the same rule that applies for a real handshake
// - and fails if the other side can no longer call it: its socket closes or the handler returns.
kj::Rc<kj::TlsStarterCallback> setupInternalTlsRendezvous(kj::TlsStarterCallback& peerStarter);

// Materializes a socket received over RPC from its three external-table entries (socket
// metadata, then the readable and writable stream halves, in Socket::serialize()'s order),
// validating the entry types. Runs during RpcDeserializerExternalHandler::prepare() -- before
// the V8 graph read -- because stream construction executes JavaScript under the TypeScript
// streams implementation, which the graph read forbids; Socket::deserialize() then claims the
// result.
jsg::Ref<Socket> hydrateRpcSocket(jsg::Lock& js,
    IoContext& ioContext,
    rpc::JsValue::External::Reader socketExternal,
    rpc::JsValue::External::Reader readableExternal,
    rpc::JsValue::External::Reader writableExternal);

class SocketsModule final: public jsg::Object {
 public:
  SocketsModule() = default;
  SocketsModule(jsg::Lock&, const jsg::Url&) {}

  // Stateless module object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  jsg::Ref<Socket> connect(
      jsg::Lock& js, AnySocketAddress address, jsg::Optional<SocketOptions> options);

  // Creates a Fetcher from a Socket that can perform HTTP requests over the socket connection
  jsg::Promise<ServiceStub> internalNewHttpClient(jsg::Lock& js, jsg::Ref<Socket> socket);

  // Returns the synthetic IP registered for a magic hostname, or undefined. Used by node:dns.
  jsg::Optional<kj::StringPtr> getCallerDnsOverride(jsg::Lock& js, kj::String hostname);

  // Returns the errno name of `socket`'s failed connection attempt, or undefined. Used by node:net
  // to report connection failures the way Node.js does.
  jsg::Optional<kj::StringPtr> getConnectFailureCode(jsg::Lock& js, jsg::Ref<Socket> socket);

  // Returns the errno name of the failed read or write on `socket`'s connection, or undefined,
  // including when `socket` is not a Socket (node:tls wraps arbitrary duplex streams).
  jsg::Optional<kj::StringPtr> getReadFailureCode(jsg::Lock& js, jsg::JsValue socket);
  jsg::Optional<kj::StringPtr> getWriteFailureCode(jsg::Lock& js, jsg::JsValue socket);

  // Returns true if `socket` is a Socket whose connection is still open and owned by the current
  // IoContext. Used by node:dgram to avoid touching another request's WritableStream.
  bool isOwnedByCurrentIoContext(jsg::Lock& js, jsg::JsValue socket);

  // Cancels a UDP Socket's readable stream on its owning IoContext and, when called from a
  // different IoContext, waits until the underlying datagram connection has closed.
  jsg::Promise<void> closeDatagramFlow(jsg::Lock& js, jsg::JsValue socket);

  struct InboundListener {
    kj::String protocol;
    kj::String address;
    uint16_t port;
    JSG_STRUCT(protocol, address, port);
  };
  // The inbound socket listeners configured to deliver connections to this worker.
  kj::Array<InboundListener> getInboundListeners(jsg::Lock& js);

  JSG_RESOURCE_TYPE(SocketsModule, CompatibilityFlags::Reader flags) {
    JSG_METHOD(connect);
    JSG_METHOD(getCallerDnsOverride);
    JSG_METHOD(getConnectFailureCode);
    JSG_METHOD(getReadFailureCode);
    JSG_METHOD(getWriteFailureCode);
    JSG_METHOD(isOwnedByCurrentIoContext);
    JSG_METHOD(closeDatagramFlow);
    JSG_METHOD(getInboundListeners);

    if (flags.getInternalNewHttpClient() || flags.getWorkerdExperimental()) {
      JSG_METHOD(internalNewHttpClient);
    }
  }
};

// Classifies a failed connection attempt, read or write as the errno name Node.js reports for it
// (ECONNREFUSED, ECONNRESET, EPIPE, ETIMEDOUT, EHOSTUNREACH, ENETUNREACH, ENOTFOUND or EAI_AGAIN),
// or none when the cause is not recognized.
// A direct connection fails with the connect(2) or getaddrinfo(3) exception; a connection made
// through a proxy fails with a non-2xx status whose Proxy-Status header (RFC 9209) names the error.
kj::Maybe<kj::StringPtr> connectErrnoName(const kj::Exception& exception);
kj::Maybe<kj::StringPtr> connectErrnoName(const kj::HttpHeaders& responseHeaders);

template <class Registry>
void registerSocketsModule(Registry& registry, auto featureFlags) {
  registry.template addBuiltinModule<SocketsModule>(
      "cloudflare-internal:sockets", workerd::jsg::ModuleRegistry::Type::INTERNAL);
}

template <typename TypeWrapper>
kj::Own<jsg::modules::ModuleBundle> getInternalSocketModuleBundle(auto featureFlags) {
  jsg::modules::ModuleBundle::BuiltinBuilder builder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN_ONLY);
  static const auto kSpecifier = "cloudflare-internal:sockets"_url;
  builder.addObject<SocketsModule, TypeWrapper>(kSpecifier);
  return builder.finish();
}

#define EW_SOCKETS_ISOLATE_TYPES                                                                   \
  api::Socket, api::SocketOptions, api::SocketAddress, api::TlsOptions, api::SocketsModule,        \
      api::SocketInfo, workerd::SocketTlsInfo, api::SocketsModule::InboundListener,                \
      api::ProxyToOptions

// The list of sockets.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE
}  // namespace workerd::api
