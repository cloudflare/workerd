// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "sockets.h"

#include "global-scope.h"
#include "streams/readable.h"
#include "streams/standard.h"
#include "system-streams.h"
#include "worker-rpc.h"

#include <workerd/io/io-context.h>
#include <workerd/io/trace.h>
#include <workerd/io/tracer.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/async-context.h>
#include <workerd/jsg/exception.h>
#include <workerd/jsg/url.h>
#include <workerd/util/autogate.h>
#include <workerd/util/strings.h>
#include <workerd/util/uncaught-exception-source.h>

#include <capnp/compat/byte-stream.h>
#include <kj/async-queue.h>

#include <cerrno>

namespace workerd::api {

namespace {

// A kj::AsyncIoStream that bridges the two raw kj half-streams recovered when a Socket is
// deserialized from RPC: the readable side (an AsyncInputStream unwrapped from the pushed
// ByteStream) and the writable side (an ExplicitEndOutputStream over the peer's ByteStream).
// setupSocket() builds the JS ReadableStream/WritableStream on top of this, exactly as it does for
// a live socket.
class TransferredSocketStream final: public kj::AsyncIoStream {
 public:
  TransferredSocketStream(
      kj::Own<kj::AsyncInputStream> input, kj::Own<capnp::ExplicitEndOutputStream> output)
      : input(kj::mv(input)),
        output(kj::mv(output)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return input->tryRead(buffer, minBytes, maxBytes);
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return KJ_REQUIRE_NONNULL(output, "write after shutdownWrite() on transferred socket")
        ->write(buffer);
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return KJ_REQUIRE_NONNULL(output, "write after shutdownWrite() on transferred socket")
        ->write(pieces);
  }

  kj::Promise<void> whenWriteDisconnected() override {
    // Never report write-disconnect. Forwarding to `output` would hand out a promise owned by the
    // capnp adapter, which shutdownWrite() destroys while callers may still be waiting on it.
    // A peer-initiated close is surfaced via readable EOF instead, which setupSocket() turns into
    // a close when allowHalfOpen is false.
    return kj::NEVER_DONE;
  }

  void shutdownWrite() override {
    // ExplicitEndOutputStream needs an async end() to signal a clean EOF over the RPC ByteStream,
    // but shutdownWrite() is synchronous. Kick off end() as an IoContext task so the clean-EOF RPC
    // completes; dropping without end() would look like an abort to the peer. If there's no active
    // IoContext (e.g. during teardown), just drop, which the ByteStream treats as an abort.
    KJ_IF_SOME(out, output) {
      if (!IoContext::hasCurrent()) {
        output = kj::none;
        return;
      }
      auto owned = kj::mv(out);
      output = kj::none;
      IoContext::current().addTask(owned->end().attach(kj::mv(owned)).catch_([](kj::Exception&& e) {
        // end() failing is non-fatal (the socket is being shut down anyway), so we don't propagate
        // the exception, but surface it periodically rather than swallowing it silently.
        LOG_ERROR_PERIODICALLY("Transferred socket shutdownWrite end() failed", e);
      }));
    }
  }

  void abortRead() override {
    // We cannot meaningfully abort the underlying RPC input stream mid-flight; it is released when
    // this stream is destroyed. (A no-op also avoids canceling an in-flight tryRead().)
  }

  void getsockopt(int level, int option, void* value, uint* length) override {
    KJ_UNIMPLEMENTED("getsockopt not available for transferred sockets");
  }

  void setsockopt(int level, int option, const void* value, uint length) override {
    KJ_UNIMPLEMENTED("setsockopt not available for transferred sockets");
  }

  void getsockname(struct sockaddr* addr, uint* length) override {
    KJ_UNIMPLEMENTED("getsockname not available for transferred sockets");
  }

  void getpeername(struct sockaddr* addr, uint* length) override {
    KJ_UNIMPLEMENTED("getpeername not available for transferred sockets");
  }

 private:
  kj::Own<kj::AsyncInputStream> input;
  // Nulled by shutdownWrite(), which moves the stream out to drive a clean async end().
  kj::Maybe<kj::Own<capnp::ExplicitEndOutputStream>> output;
};

// Forwards to the connection, recording the errno name of the first recognized read and write
// failure so that node:net can report it the way Node.js does.
class ErrnoRecordingStream final: public kj::AsyncIoStream {
 public:
  ErrnoRecordingStream(kj::Rc<kj::AsyncIoStream> inner, kj::Arc<SocketStreamErrnos> errnos)
      : inner(kj::mv(inner)),
        errnos(kj::mv(errnos)) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return inner->tryRead(buffer, minBytes, maxBytes)
        .catch_([errnos = errnos.addRef()](kj::Exception&& e) mutable -> kj::Promise<size_t> {
      record(*errnos, &SocketStreamErrnos::Names::read, e);
      return kj::mv(e);
    });
  }
  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    try {
      return inner->tryReadSync(buffer, minBytes);
    } catch (...) {
      auto e = kj::getCaughtExceptionAsKj();
      record(*errnos, &SocketStreamErrnos::Names::read, e);
      kj::throwFatalException(kj::mv(e));
    }
  }
  kj::Maybe<uint64_t> tryGetLength() override {
    return inner->tryGetLength();
  }
  kj::Promise<uint64_t> pumpTo(kj::AsyncOutputStream& output, uint64_t amount) override {
    return inner->pumpTo(output, amount);
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return recordWrite(inner->write(buffer));
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return recordWrite(inner->write(pieces));
  }
  bool tryWriteSync(kj::ArrayPtr<const kj::byte> buffer) override {
    try {
      return inner->tryWriteSync(buffer);
    } catch (...) {
      auto e = kj::getCaughtExceptionAsKj();
      record(*errnos, &SocketStreamErrnos::Names::write, e);
      kj::throwFatalException(kj::mv(e));
    }
  }
  bool tryWriteSync(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    try {
      return inner->tryWriteSync(pieces);
    } catch (...) {
      auto e = kj::getCaughtExceptionAsKj();
      record(*errnos, &SocketStreamErrnos::Names::write, e);
      kj::throwFatalException(kj::mv(e));
    }
  }
  kj::Maybe<kj::Promise<uint64_t>> tryPumpFrom(
      kj::AsyncInputStream& input, uint64_t amount) override {
    return inner->tryPumpFrom(input, amount);
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return inner->whenWriteDisconnected();
  }
  void abortWrite(kj::Exception&& exception) override {
    inner->abortWrite(kj::mv(exception));
  }

  void shutdownWrite() override {
    inner->shutdownWrite();
  }
  void abortRead() override {
    inner->abortRead();
  }
  void getsockopt(int level, int option, void* value, uint* length) override {
    inner->getsockopt(level, option, value, length);
  }
  void setsockopt(int level, int option, const void* value, uint length) override {
    inner->setsockopt(level, option, value, length);
  }
  void getsockname(struct sockaddr* addr, uint* length) override {
    inner->getsockname(addr, length);
  }
  void getpeername(struct sockaddr* addr, uint* length) override {
    inner->getpeername(addr, length);
  }
  kj::Maybe<int> getFd() const override {
    return inner->getFd();
  }
  kj::Maybe<void*> getWin32Handle() const override {
    return inner->getWin32Handle();
  }

 private:
  kj::Rc<kj::AsyncIoStream> inner;
  kj::Arc<SocketStreamErrnos> errnos;

  static void record(const SocketStreamErrnos& errnos,
      kj::Maybe<kj::StringPtr> SocketStreamErrnos::Names::*slot,
      const kj::Exception& e) {
    auto names = errnos.names.lockExclusive();
    auto& name = (*names).*slot;
    if (name == kj::none) {
      name = connectErrnoName(e);
    }
  }

  kj::Promise<void> recordWrite(kj::Promise<void> promise) {
    return promise.catch_(
        [errnos = errnos.addRef()](kj::Exception&& e) mutable -> kj::Promise<void> {
      record(*errnos, &SocketStreamErrnos::Names::write, e);
      return kj::mv(e);
    });
  }
};

// This function performs some basic length and characters checks, it does not guarantee that
// the specified host is a valid domain. It should only be used to reject malicious
// hosts.
bool isValidHost(kj::StringPtr host) {
  if (host.size() > 255 || host.size() == 0) {
    // RFC1035 states that maximum domain name length is 255 octets.
    //
    // IP addresses are always shorter, so we take the max domain length instead.
    return false;
  }

  for (auto i: kj::indices(host)) {
    switch (host[i]) {
      case '-':
      case '.':
      case '_':
      case '[':
      case ']':
      case ':':  // For IPv6.
        break;
      default:
        if ((host[i] >= 'a' && host[i] <= 'z') || (host[i] >= 'A' && host[i] <= 'Z') ||
            (host[i] >= '0' && host[i] <= '9')) {
          break;
        }
        return false;
    }
  }
  return true;
}

SecureTransportKind parseSecureTransport(SocketOptions& opts) {
  auto value = KJ_UNWRAP_OR_RETURN(opts.secureTransport, SecureTransportKind::OFF).begin();
  if (value == "off"_kj) {
    return SecureTransportKind::OFF;
  } else if (value == "starttls"_kj) {
    return SecureTransportKind::STARTTLS;
  } else if (value == "on"_kj) {
    return SecureTransportKind::ON;
  } else {
    JSG_FAIL_REQUIRE(
        TypeError, kj::str("Unsupported value in secureTransport socket option: ", value));
  }
}

// Maps a SecureTransportKind to its wire representation for socket RPC transfer.
rpc::JsValue::External::SecureTransport toRpcSecureTransport(SecureTransportKind kind) {
  switch (kind) {
    case SecureTransportKind::OFF:
      return rpc::JsValue::External::SecureTransport::OFF;
    case SecureTransportKind::STARTTLS:
      return rpc::JsValue::External::SecureTransport::STARTTLS;
    case SecureTransportKind::ON:
      return rpc::JsValue::External::SecureTransport::ON;
  }
  KJ_UNREACHABLE;
}

// Maps the wire representation of a transferred socket's security transport back to
// SecureTransportKind.
SecureTransportKind fromRpcSecureTransport(rpc::JsValue::External::SecureTransport transport) {
  switch (transport) {
    case rpc::JsValue::External::SecureTransport::OFF:
      return SecureTransportKind::OFF;
    case rpc::JsValue::External::SecureTransport::STARTTLS:
      return SecureTransportKind::STARTTLS;
    case rpc::JsValue::External::SecureTransport::ON:
      return SecureTransportKind::ON;
  }
  KJ_UNREACHABLE;
}

bool getAllowHalfOpen(jsg::Optional<SocketOptions>& opts) {
  KJ_IF_SOME(o, opts) {
    return o.allowHalfOpen;
  }

  // The allowHalfOpen flag is false by default.
  return false;
}

kj::Maybe<uint64_t> getWritableHighWaterMark(jsg::Optional<SocketOptions>& opts) {
  KJ_IF_SOME(o, opts) {
    return o.highWaterMark;
  }
  return kj::none;
}

kj::Maybe<uint16_t> parseHex16(kj::ArrayPtr<const char> s) {
  if (s.size() == 0 || s.size() > 4) {
    return kj::none;
  }
  uint16_t v = 0;
  for (char c: s) {
    v <<= 4;
    if (c >= '0' && c <= '9') {
      v |= (c - '0');
    } else if (c >= 'a' && c <= 'f') {
      v |= (c - 'a' + 10);
    } else {
      // Input is lowercased before parsing, so uppercase never reaches here.
      return kj::none;
    }
  }
  return v;
}

// If `host` is an IPv4-mapped IPv6 address, return its dotted-quad IPv4 form; otherwise kj::none.
// The 96-bit `::ffff` prefix has three textual spellings (compressed, minimal, and fully-padded),
// and the trailing 32 bits may be written dotted (`192.168.1.1`) or as two hex groups
// (`c0a8:0101`). We match the prefix case-insensitively then decode the tail. Note
// `::ffff:0:0:c0a8:0101` is a *different* address and is correctly rejected (its tail has too many
// groups). Used solely to normalize the connect-override lookup key so a synthetic IPv4 override
// (e.g. Hyperdrive's) matches every mapped spelling; the real connection path is left untouched.
kj::Maybe<kj::String> tryGetMappedIpv4(kj::ArrayPtr<const char> host) {
  // Strip surrounding brackets (the URL parser emits IPv6 hostnames bracketed) and lowercase for
  // case-insensitive prefix/hex matching.
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.slice(1, host.size() - 1);
  }
  auto lower = kj::heapString(host);
  for (char& c: lower) {
    if (c >= 'A' && c <= 'Z') {
      c = c - 'A' + 'a';
    }
  }

  static constexpr kj::StringPtr prefixes[] = {
    "::ffff:"_kj,
    "0:0:0:0:0:ffff:"_kj,
    "0000:0000:0000:0000:0000:ffff:"_kj,
  };
  kj::ArrayPtr<const char> tail;
  bool matched = false;
  for (const auto& prefix: prefixes) {
    if (lower.startsWith(prefix)) {
      tail = lower.asArray().slice(prefix.size());
      matched = true;
      break;
    }
  }
  if (!matched) {
    return kj::none;
  }

  // Dotted spelling: the tail is already the IPv4.
  if (tail.findFirst('.') != kj::none) {
    return kj::str(tail);
  }
  // Hex spelling: exactly two groups `hi:lo`.
  auto colon = KJ_UNWRAP_OR_RETURN(tail.findFirst(':'), kj::none);
  auto hi = KJ_UNWRAP_OR_RETURN(parseHex16(tail.first(colon)), kj::none);
  auto lo = KJ_UNWRAP_OR_RETURN(parseHex16(tail.slice(colon + 1, tail.size())), kj::none);
  return kj::str(hi >> 8, ".", hi & 0xff, ".", lo >> 8, ".", lo & 0xff);
}

// Awaits a write-disconnect on `connection` and reports it through `fulfiller`: fulfills false when
// the peer disconnects, or rejects on error.
kj::Promise<void> handleDisconnected(
    kj::AsyncIoStream& connection, kj::Own<kj::PromiseFulfiller<bool>> fulfiller) {
  // If this coroutine is canceled before it settles the fulfiller -- i.e. the Socket was GC'd or
  // closed, or the watcher was canceled by cancelDisconnectWatcher(), before
  // whenWriteDisconnected() resolved -- fulfill with true so wireClosedToDisconnect() knows not to
  // resolve `closed`. On the normal paths below the fulfiller is already settled by the time this
  // runs, so `isWaiting()` is false and it becomes a no-op.
  auto deferredCancel = kj::defer([&fulfiller]() {
    if (fulfiller->isWaiting()) {
      fulfiller->fulfill(true);
    }
  });
  KJ_TRY {
    co_await connection.whenWriteDisconnected();
    fulfiller->fulfill(false);
  }
  KJ_CATCH(e) {
    fulfiller->reject(kj::mv(e));
  }
}

struct DisconnectWatcher {
  // Resolves false when the connection reports write-disconnect, or true if the watch task is
  // canceled first: the Socket was GC'd or closed, or the watcher was canceled by
  // cancelDisconnectWatcher(). Feed this to Socket::wireClosedToDisconnect() to resolve the
  // `closed` promise. Awaiting it requires a JS-executing context.
  kj::Promise<bool> disconnected;
  // The kj task that watches for disconnect. It must be stored in the Socket so that it is canceled
  // before the connection stream is destroyed, as required by KJ.
  kj::Promise<void> watchTask;
};

// Sets up disconnection detection for `connection`.
//
// Disconnection handling is annoyingly complicated: we can't just `awaitIo(whenWriteDisconnected())`
// directly, because the Socket could be GC'd before `whenWriteDisconnected()` completes, destroying
// the underlying `connection`. By KJ rules we must cancel that promise before destroying the
// connection, but there's no way to cancel a promise passed to `awaitIo()`. So the Socket holds the
// watch task (`watchTask`), which waits for `whenWriteDisconnected()` and fulfills `disconnected`
// with false; if the task is canceled first, a deferred fallback fulfills it with true instead.
//
// This part is pure kj and touches no JS, so it is safe to call where JS execution is disallowed
// (e.g. Socket::deserialize()). The JS-side wiring that resolves `closed` is done separately by
// Socket::wireClosedToDisconnect().
DisconnectWatcher watchForDisconnect(kj::AsyncIoStream& connection) {
  auto paf = kj::newPromiseAndFulfiller<bool>();
  auto watchTask = handleDisconnected(connection, kj::mv(paf.fulfiller));
  return DisconnectWatcher{.disconnected = kj::mv(paf.promise), .watchTask = kj::mv(watchTask)};
}

struct DatagramReadState {
  DatagramReadState(kj::Rc<DatagramChannel> channel, kj::Arc<DatagramSocketLifecycle> lifecycle)
      : channel(kj::mv(channel)),
        lifecycle(kj::mv(lifecycle)),
        canceled(this->lifecycle->readCanceled.addWaiter().fork()) {}

  kj::Rc<DatagramChannel> channel;
  kj::Arc<DatagramSocketLifecycle> lifecycle;
  // One cross-thread waiter on lifecycle->readCanceled, forked so each pull takes a branch.
  kj::ForkedPromise<void> canceled;
};

// Each pull receives exactly one packet value, preserving datagram boundaries in either stream
// implementation. Read EOF does not close the independent writable direction.
JsReadableStream newDatagramReadableStream(jsg::Lock& js,
    kj::Rc<DatagramChannel> channel,
    kj::Arc<DatagramSocketLifecycle> lifecycle,
    jsg::Promise<void>::Resolver closed) {
  auto& ioContext = IoContext::current();
  auto readState = kj::rc<DatagramReadState>(kj::mv(channel), kj::mv(lifecycle));
  auto cancelState = ioContext.addObject(kj::heap(readState.addRef()));
  return JsReadableStream::fromPull(js,
      JSG_VISITABLE_LAMBDA(
          (readState = ioContext.addObject(kj::heap(kj::mv(readState))), closed = kj::mv(closed)),
          (closed),
          (jsg::Lock & js) mutable->jsg::Promise<kj::Maybe<jsg::Value>> {
            if ((*readState)->lifecycle->readCanceled.isDone()) {
            return js.resolvedPromise(kj::Maybe<jsg::Value>(kj::none));
            }
            auto& ioContext = IoContext::current();
            IoContext::AwaitIoOperation traceOperation(ioContext, "datagram_receive"_kj);
            // Resolve to EOF via exclusiveJoin rather than rejecting with a kj::Canceler
            // exception, so normal close/cancel does not log or symbolize an internal exception.
            auto receive =
                (*readState)
                    ->channel->receive()
                    .exclusiveJoin(
                        (*readState)
                            ->canceled.addBranch()
                            .then([]() -> kj::Maybe<kj::Array<kj::byte>> { return kj::none; }));
            return ioContext.awaitIo(js, kj::mv(receive))
                .then(js,
                    [](jsg::Lock& js, kj::Maybe<kj::Array<kj::byte>> datagram)
                        -> jsg::Promise<kj::Maybe<jsg::Value>> {
              if (datagram != kj::none) {
              auto& bytes = KJ_ASSERT_NONNULL(datagram);
              auto data = jsg::JsUint8Array::create(js, bytes.asPtr());
              return js.resolvedPromise(kj::Maybe<jsg::Value>(js.v8Ref<v8::Value>(data)));
              }
              return js.resolvedPromise(kj::Maybe<jsg::Value>(kj::none));
            },
                    JSG_VISITABLE_LAMBDA(
                        (closed = closed.addRef(js),
                            readState = ioContext.addObject(kj::heap(readState->addRef()))),
                        (closed),
                        (jsg::Lock & js, jsg::Value error)->jsg::Promise<kj::Maybe<jsg::Value>> {
                          if (!(*readState)->lifecycle->readCanceled.isDone()) {
                          closed.reject(js, error.getHandle(js));
                          }
                          return js.rejectedPromise<kj::Maybe<jsg::Value>>(error.getHandle(js));
                        }));
          }),
      [readState = kj::mv(cancelState)](jsg::Lock& js) mutable {
    // Cancel only receive I/O: the writable side remains usable after reader.cancel().
    (*readState)->lifecycle->readCanceled.fulfill();
    return js.resolvedPromise();
  });
}

// Builds a value-mode WritableStream whose write() sends exactly one outbound datagram per call.
// Unlike a byte-stream sink, chunks are never merged or split: each write() call becomes exactly
// one DatagramChannel::send() call, including empty datagrams. Both ingress and egress accept
// BufferSource (ArrayBuffer or ArrayBufferView) chunks; other values fail with a TypeError.
JsWritableStream newDatagramWritableStream(jsg::Lock& js, IoOwn<kj::Rc<DatagramChannel>> channel) {
  auto closeChannel = IoContext::current().addObject(kj::heap(channel->addRef()));
  return JsWritableStream::fromWrite(js,
      [channel = kj::mv(channel)](jsg::Lock& js, jsg::JsValue chunk) mutable -> jsg::Promise<void> {
    // Copy under the isolate lock. The send may outlive the JS buffer or its backing store.
    const auto source = JSG_REQUIRE_NONNULL(chunk.tryCast<jsg::JsBufferSource>(), TypeError,
        "This socket's writable stream only accepts ArrayBuffer or ArrayBufferView values.");
    JSG_REQUIRE(
        source.size() <= 65527, RangeError, "UDP payload exceeds the 65527-byte protocol limit.");
    auto bytes = kj::heapArray<kj::byte>(source.asArrayPtr());
    auto& ioContext = IoContext::current();
    // Every packet must respect the DO output gate, including writes on an already-open flow.
    auto send = [native = channel->addRef(), bytes = kj::mv(bytes)]() mutable {
      return native->send(bytes).attach(kj::mv(bytes), kj::mv(native));
    };
    kj::Promise<void> sendPromise = nullptr;
    KJ_IF_SOME(gate, ioContext.waitForOutputLocksIfNecessary()) {
      sendPromise = gate.then(kj::mv(send));
    } else {
      sendPromise = send();
    }
    IoContext::AwaitIoOperation traceOperation(ioContext, "datagram_send"_kj);
    return ioContext.awaitIo(js, kj::mv(sendPromise));
  }, [channel = kj::mv(closeChannel)](jsg::Lock& js) mutable {
    auto native = channel->addRef();
    return IoContext::current().awaitIo(js, native->end().attach(kj::mv(native)));
  });
}

// Reads and writes can be issued immediately, but cannot reach the channel until the routed
// open succeeds. Separate branches allow a pending receive and a send at the same time.
class PromisedDatagramChannel final: public DatagramChannel {
 public:
  explicit PromisedDatagramChannel(kj::Promise<kj::Own<DatagramChannel>> channel)
      : channel(channel.then([](auto channel) { return kj::Rc<DatagramChannel>(kj::mv(channel)); })
                    .fork()) {}

  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    return canceler.wrap(receiveImpl());
  }
  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> bytes) override {
    return canceler.wrap(sendImpl(bytes));
  }

  kj::Promise<void> end() override {
    return canceler.wrap(endImpl());
  }

  void close() override {
    canceler.cancel("UDP socket closed");
    // Later operations can still reach this channel through an errored socket's readable.
    channel = kj::Promise<kj::Rc<DatagramChannel>>(
        JSG_KJ_EXCEPTION(DISCONNECTED, Error, "This socket has been closed."))
                  .fork();
  }

 private:
  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receiveImpl() {
    auto connected = co_await channel.addBranch();
    co_return co_await connected->receive();
  }
  kj::Promise<void> sendImpl(kj::ArrayPtr<const kj::byte> bytes) {
    auto connected = co_await channel.addBranch();
    auto limit = connected->getMaxDatagramSize();
    KJ_REQUIRE(bytes.size() <= limit,
        kj::str("jsg.RangeError: UDP payload exceeds the ", limit, "-byte limit."));
    co_await connected->send(bytes);
  }

  kj::Promise<void> endImpl() {
    auto connected = co_await channel.addBranch();
    co_await connected->end();
  }

  kj::ForkedPromise<kj::Rc<DatagramChannel>> channel;
  kj::Canceler canceler;
};

class RpcDatagramChannel final: public DatagramChannel, public kj::Refcounted {
 public:
  // Creates a channel that sends datagrams through an RPC stream.
  explicit RpcDatagramChannel(rpc::DatagramStream::Client down): down(kj::mv(down)) {}

  uint32_t getMaxDatagramSize() const override {
    return maxDatagramSize;
  }
  void setMaxDatagramSize(uint32_t limit) {
    KJ_REQUIRE(limit <= 65507, "Invalid UDP payload limit", limit);
    maxDatagramSize = limit;
  }

  // Disconnects any outstanding channel operations.
  ~RpcDatagramChannel() noexcept(false) {
    disconnect(KJ_EXCEPTION(DISCONNECTED, "UDP RPC channel was destroyed"));
  }

  // Receives the next datagram or end-of-stream.
  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    KJ_IF_SOME(exception, receiveFailure) {
      return exception.clone();
    }
    KJ_IF_SOME(item, pending) {
      auto datagram = kj::mv(item.datagram);
      item.consumed->fulfill();
      pending = kj::none;
      return kj::Maybe<kj::Array<kj::byte>>(kj::mv(datagram));
    }
    if (ended) {
      return kj::Maybe<kj::Array<kj::byte>>(kj::none);
    }
    KJ_REQUIRE(receivers.empty(), "DatagramChannel::receive() already has a pending call");
    return receivers.wait();
  }

  // Sends one datagram to the remote endpoint.
  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> datagram) override {
    KJ_IF_SOME(exception, failure) {
      return exception.clone();
    }
    KJ_REQUIRE(datagram.size() <= maxDatagramSize,
        kj::str("jsg.RangeError: UDP payload exceeds the ", maxDatagramSize, "-byte limit."));
    auto req = down.sendRequest(capnp::MessageSize{8 + datagram.size() / sizeof(capnp::word), 0});
    req.setDatagram(datagram);
    return req.send();
  }

  kj::Promise<void> end() override {
    KJ_IF_SOME(exception, failure) {
      return exception.clone();
    }
    return down.endRequest().sendIgnoringResult();
  }

  // Delivers one incoming RPC datagram with consumption backpressure.
  kj::Promise<void> deliver(kj::Array<kj::byte> datagram) {
    KJ_IF_SOME(exception, receiveFailure) {
      return exception.clone();
    }
    KJ_REQUIRE(!ended, "datagram received after UDP RPC stream ended");
    if (!receivers.empty()) {
      receivers.fulfill(kj::Maybe<kj::Array<kj::byte>>(kj::mv(datagram)));
      return kj::READY_NOW;
    }

    KJ_REQUIRE(pending == kj::none, "UDP RPC stream delivered concurrent datagrams");
    auto paf = kj::newPromiseAndFulfiller<void>();
    pending = Pending{kj::mv(datagram), kj::mv(paf.fulfiller)};
    return kj::mv(paf.promise);
  }

  // Marks the incoming datagram stream complete.
  void endIncoming() {
    KJ_REQUIRE(pending == kj::none, "UDP RPC stream ended with an undelivered datagram");
    ended = true;
    if (!receivers.empty()) {
      receivers.fulfill(kj::Maybe<kj::Array<kj::byte>>(kj::none));
    }
  }

  // Releasing the reverse capability without EOF means the RPC session was lost.
  void incomingDisconnected() {
    if (!ended) {
      disconnect(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: UDP RPC session disconnected."));
    }
  }

  // Signals completion of the outgoing datagram stream.
  kj::Promise<void> endOutgoing() {
    return down.endRequest().sendIgnoringResult();
  }

  // Fails outstanding operations and closes the RPC stream.
  void disconnect(kj::Exception exception) {
    if (failure != kj::none) return;
    failure = exception.clone();
    failIncoming(kj::mv(exception));
    down = nullptr;
  }

  void failIncoming(kj::Exception exception) {
    ended = true;
    receiveFailure = exception.clone();
    if (!receivers.empty()) {
      receivers.reject(exception.clone());
    }
    KJ_IF_SOME(item, pending) {
      item.consumed->reject(exception.clone());
      pending = kj::none;
    }
  }

 private:
  struct Pending {
    kj::Array<kj::byte> datagram;
    kj::Own<kj::PromiseFulfiller<void>> consumed;
  };

  rpc::DatagramStream::Client down;
  // Ingress replies may use IPv6's full UDP payload. Egress advertises its own limit on open.
  uint32_t maxDatagramSize = 65527;
  kj::WaiterQueue<kj::Maybe<kj::Array<kj::byte>>> receivers;
  kj::Maybe<Pending> pending;
  kj::Maybe<kj::Exception> failure;
  kj::Maybe<kj::Exception> receiveFailure;
  bool ended = false;
};

class IncomingRpcDatagramStream final: public rpc::DatagramStream::Server {
 public:
  IncomingRpcDatagramStream(kj::WeakRc<RpcDatagramChannel> channel): channel(kj::mv(channel)) {}

  ~IncomingRpcDatagramStream() noexcept(false) {
    KJ_IF_SOME(live, channel.upgrade()) {
      live->incomingDisconnected();
    }
  }

 private:
  kj::Promise<void> send(SendContext context) override {
    auto datagram = context.getParams().getDatagram();
    KJ_IF_SOME(live, channel.upgrade()) {
      return live->deliver(kj::heapArray<kj::byte>(datagram));
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> end(EndContext) override {
    KJ_IF_SOME(live, channel.upgrade()) live->endIncoming();
    return kj::READY_NOW;
  }

  kj::Promise<void> abort(AbortContext context) override {
    KJ_IF_SOME(live, channel.upgrade()) {
      live->failIncoming(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: UDP receive failed."));
    }
    return kj::READY_NOW;
  }

  kj::WeakRc<RpcDatagramChannel> channel;
};

class OutgoingRpcDatagramStream final: public rpc::DatagramStream::Server {
 public:
  OutgoingRpcDatagramStream(kj::Rc<NeuterableDatagramChannel> channel): channel(kj::mv(channel)) {}

 private:
  kj::Promise<void> send(SendContext context) override {
    KJ_REQUIRE(!ended, "datagram received after UDP RPC stream ended");
    return channel->send(context.getParams().getDatagram());
  }

  kj::Promise<void> end(EndContext) override {
    ended = true;
    return kj::READY_NOW;
  }

  kj::Rc<NeuterableDatagramChannel> channel;
  bool ended = false;
};

kj::Promise<void> pumpDatagramsToRpc(
    kj::Rc<NeuterableDatagramChannel> channel, rpc::DatagramStream::Client stream) {
  for (;;) {
    KJ_IF_SOME(datagram, co_await channel->receive()) {
      auto req =
          stream.sendRequest(capnp::MessageSize{8 + datagram.size() / sizeof(capnp::word), 0});
      req.setDatagram(datagram);
      co_await req.send();
    } else {
      co_await stream.endRequest().sendIgnoringResult();
      co_return;
    }
  }
}

// Joins up the two ends of a startTls() upgrade on a tunnel where neither end can perform a TLS
// handshake because the tunnel is one of our internal transports. See
// setupInternalTlsRendezvous(), which is the only thing that creates one of these.
class TlsRendezvous {
 public:
  enum class Side {
    // The socket held by the worker that opened the tunnel by calling connect().
    PEER,
    // The socket handed to the connect() handler on the receiving end of that call.
    HANDLER,
  };

  // One side's participation in the rendezvous, shaped the way kj::TlsStarterCallback wants it.
  // Calling it is that side's startTls(); destroying it without having called it reports that the
  // side is gone and no upgrade is coming.
  class Claim {
   public:
    Claim(kj::Rc<TlsRendezvous> rendezvous, Side side)
        : rendezvous(kj::mv(rendezvous)),
          side(side) {}
    KJ_DISALLOW_COPY(Claim);
    Claim(Claim&& other) = default;
    ~Claim() noexcept(false) {
      // A moved-from Claim holds a null Own and no longer speaks for its side.
      if (rendezvous.get() != nullptr) {
        rendezvous->abandon(side);
      }
    }

    kj::Promise<void> operator()(kj::StringPtr expectedServerHostname) {
      // There is no handshake here to point at a hostname: the certificate check that the name
      // exists for belongs to whatever real connection lies beyond the worker at either end.
      return rendezvous->upgrade(side);
    }

   private:
    kj::Rc<TlsRendezvous> rendezvous;
    Side side;
  };

  // Records that `side` called startTls(). The result resolves once the other side has called it
  // too, and rejects if the other side is abandoned first.
  kj::Promise<void> upgrade(Side side) {
    halfFor(side).arrived->fulfill();
    return halfFor(otherSide(side)).arrivedPromise.addBranch();
  }

  // Records that `side`'s socket went away without ever calling startTls(), so that the other side
  // stops waiting for it. Harmless if that side already upgraded, since fulfillers ignore a second
  // resolution.
  void abandon(Side side) {
    halfFor(side).arrived->reject(KJ_EXCEPTION(
        DISCONNECTED, "jsg.Error: The peer disconnected before agreeing to start TLS."));
  }

 private:
  struct Half {
    kj::Own<kj::PromiseFulfiller<void>> arrived;
    kj::ForkedPromise<void> arrivedPromise;
  };

  Half peer = makeHalf();
  Half handler = makeHalf();

  static Half makeHalf() {
    auto paf = kj::newPromiseAndFulfiller<void>();
    return Half{.arrived = kj::mv(paf.fulfiller), .arrivedPromise = kj::mv(paf.promise).fork()};
  }

  static Side otherSide(Side side) {
    return side == Side::PEER ? Side::HANDLER : Side::PEER;
  }

  Half& halfFor(Side side) {
    return side == Side::PEER ? peer : handler;
  }
};

// Behaves like Promise.all([first, second]): resolves once both have resolved, and rejects with
// the first rejection as soon as it happens, without waiting for the other promise to settle.
jsg::Promise<void> whenBothResolved(
    jsg::Lock& js, jsg::Promise<void> first, jsg::Promise<void> second) {
  struct Countdown {
    uint pending = 2;
  };
  auto countdown = jsg::isolateRc<Countdown>(js);
  auto paf = js.newPromiseAndResolver<void>();

  auto settle = [&](jsg::Promise<void>& promise) {
    promise.then(js,
        JSG_VISITABLE_LAMBDA((resolver = paf.resolver.addRef(js), countdown = countdown.addRef(js)),
            (resolver),
            (jsg::Lock& js) {
              if (--countdown->pending == 0) {
              resolver.resolve(js);
              }
            }),
        JSG_VISITABLE_LAMBDA(
            (resolver = paf.resolver.addRef(js)), (resolver), (jsg::Lock& js, jsg::Value error) {
              // Rejecting an already-settled promise is a no-op, so only the first rejection
              // counts.
              resolver.reject(js, error.getHandle(js));
            }));
  };
  settle(first);
  settle(second);

  return kj::mv(paf.promise);
}

}  // namespace

// Forward declarations
class StreamWorkerInterface;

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
    kj::Maybe<jsg::PromiseResolverPair<SocketInfo>> maybeOpenedPrPair) {
  auto& ioContext = IoContext::current();

  // Set up disconnection detection. watchForDisconnect() builds the kj-side watch task (stored in
  // the Socket so it is canceled before the connection stream is destroyed); the JS-side wiring that
  // resolves `closed` is attached by wireClosedToDisconnect() after the Socket is constructed.
  auto [disconnected, watchForDisconnectTask] = watchForDisconnect(*connection);

  auto closedPrPair = js.newPromiseAndResolver<void>();
  closedPrPair.promise.markAsHandled(js);

  kj::Rc<kj::AsyncIoStream> refcountedConnection(kj::mv(connection));
  auto streamErrnos = kj::arc<SocketStreamErrnos>();
  // Initialize the readable/writable streams with the readable/writable sides of an AsyncIoStream.
  auto sysStreams = newSystemMultiStream(
      kj::rc<ErrnoRecordingStream>(refcountedConnection.addRef(), streamErrnos.addRef()),
      ioContext);
  auto readable = JsReadableStream::create(js, ioContext, kj::mv(sysStreams.readable));
  auto allowHalfOpen = getAllowHalfOpen(options);
  kj::Maybe<jsg::Promise<void>> eofPromise;
  if (!allowHalfOpen) {
    eofPromise = readable.onEof(js);
  }
  auto openedPrPair = kj::mv(maybeOpenedPrPair).orDefault([&js]() {
    return js.newPromiseAndResolver<SocketInfo>();
  });
  openedPrPair.promise.markAsHandled(js);
  auto writable = JsWritableStream::create(js, ioContext, kj::mv(sysStreams.writable),
      ioContext.getMetrics().tryCreateWritableByteStreamObserver(),
      getWritableHighWaterMark(options), openedPrPair.promise.whenResolved(js));

  auto result = js.alloc<Socket>(js, ioContext, kj::mv(refcountedConnection), kj::mv(remoteAddress),
      kj::mv(localAddress), kj::mv(tls), kj::mv(readable), kj::mv(writable), kj::mv(closedPrPair),
      kj::mv(watchForDisconnectTask), kj::mv(options), kj::mv(tlsStarter), secureTransport,
      protocol, kj::mv(domain), isDefaultFetchPort, kj::mv(openedPrPair));

  result->setStreamErrnos(kj::mv(streamErrnos));
  result->wireClosedToDisconnect(js, kj::mv(disconnected));
  KJ_IF_SOME(p, eofPromise) {
    result->handleReadableEof(js, kj::mv(p));
  }
  result->trackOpenedState(js);
  return result;
}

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
    kj::Maybe<jsg::PromiseResolverPair<SocketInfo>> maybeOpenedPrPair) {
  return setupSocket(js, kj::mv(connection), kj::mv(remoteAddress), kj::mv(localAddress),
      kj::mv(tls), kj::mv(options), kj::mv(tlsStarter), secureTransport, SocketProtocol::TCP,
      kj::mv(domain), isDefaultFetchPort, kj::mv(maybeOpenedPrPair));
}

jsg::Ref<Socket> setupDatagramSocket(jsg::Lock& js,
    kj::Own<DatagramChannel> channelOwn,
    kj::Maybe<kj::String> remoteAddress,
    kj::Maybe<kj::String> localAddress,
    kj::Promise<kj::Maybe<kj::Exception>> status) {
  auto& ioContext = IoContext::current();

  kj::Rc<DatagramChannel> channel(kj::mv(channelOwn));

  auto closedPrPair = js.newPromiseAndResolver<void>();
  closedPrPair.promise.markAsHandled(js);

  auto openedPrPair = js.newPromiseAndResolver<SocketInfo>();
  openedPrPair.promise.markAsHandled(js);
  auto writable = newDatagramWritableStream(
      js, ioContext.addObject(kj::heap<kj::Rc<DatagramChannel>>(channel.addRef())));

  auto lifecycle = kj::arc<DatagramSocketLifecycle>();
  auto readable = newDatagramReadableStream(
      js, channel.addRef(), lifecycle.addRef(), closedPrPair.resolver.addRef(js));

  auto result = js.alloc<Socket>(js, ioContext, kj::mv(channel), kj::mv(remoteAddress),
      kj::mv(localAddress), kj::none, kj::mv(readable), kj::mv(writable), kj::mv(closedPrPair),
      kj::NEVER_DONE /* watchForDisconnectTask: UDP has no peer-close notification. */
      ,
      kj::none /* options */, kj::heap<kj::TlsStarterCallback>() /* no TLS for UDP */,
      SecureTransportKind::OFF, SocketProtocol::UDP, kj::none /* domain */,
      false /* isDefaultFetchPort */, kj::mv(openedPrPair));
  result->setDatagramLifecycle(kj::mv(lifecycle));

  // Ingress flows are already open. Outbound flows resolve only after routing and policy setup.
  result->handleProxyStatus(js, kj::mv(status));
  result->trackOpenedState(js);
  return result;
}

kj::Promise<WorkerInterface::CustomEvent::Result> UdpEgressCustomEvent::complete(
    kj::Promise<kj::Own<DatagramChannel>> channel) {
  KJ_TRY {
    connected->fulfill((co_await channel).attach(kj::mv(connectionLifetimes)));
    co_return Result{.outcome = EventOutcome::OK};
  }
  KJ_CATCH(exception) {
    connected->reject(exception.clone());
    throw kj::mv(exception);
  }
  KJ_UNREACHABLE;
}

kj::Promise<WorkerInterface::CustomEvent::Result> UdpEgressCustomEvent::notSupported() {
  auto exception =
      KJ_EXCEPTION(UNIMPLEMENTED, "jsg.Error: Outbound UDP is not supported by this service.");
  connected->reject(exception.clone());
  return kj::mv(exception);
}

kj::Promise<WorkerInterface::CustomEvent::Result> UdpEgressCustomEvent::run(
    kj::Own<IoContext_IncomingRequest>,
    kj::Maybe<kj::StringPtr>,
    kj::Maybe<Worker_VersionInfo>,
    Frankenvalue,
    kj::TaskSet&,
    bool) {
  return notSupported();
}

tracing::EventInfo UdpEgressCustomEvent::getEventInfo() const {
  return tracing::ConnectEventInfo();
}

kj::Promise<WorkerInterface::CustomEvent::Result> UdpEgressCustomEvent::sendRpc(
    capnp::HttpOverCapnpFactory&,
    capnp::ByteStreamFactory&,
    FrankenvalueHandler&,
    rpc::EventDispatcher::Client dispatcher) {
  auto send = kj::newPromiseAndFulfiller<rpc::DatagramStream::Client>();
  auto channel = kj::rc<RpcDatagramChannel>(rpc::DatagramStream::Client(kj::mv(send.promise)));
  auto request = dispatcher.openUdpRequest();
  request.setHost(host);
  request.setReceived(kj::heap<IncomingRpcDatagramStream>(channel.downgrade()));
  KJ_TRY {
    auto response = co_await request.send();
    channel->setMaxDatagramSize(response.getMaxDatagramSize());
    send.fulfiller->fulfill(response.getSend());
    connected->fulfill(channel.toOwn().attachToThisReference(kj::mv(connectionLifetimes)));
    co_return Result{.outcome = EventOutcome::OK};
  }
  KJ_CATCH(exception) {
    connected->reject(exception.clone());
    throw kj::mv(exception);
  }
  KJ_UNREACHABLE;
}

// The returned capability owns both directions and the request's accounting/lifetime state.
// A blocked receive (including an application that never reads) does not block send().
class UdpEgressRpcStream final: public rpc::DatagramStream::Server {
 public:
  UdpEgressRpcStream(kj::Own<DatagramChannel> channel,
      rpc::DatagramStream::Client received,
      kj::Own<void> ownWorker)
      : ownWorker(kj::mv(ownWorker)),
        channel(kj::mv(channel)),
        pump(run(kj::mv(received)).eagerlyEvaluate(nullptr)) {}

 private:
  kj::Promise<void> send(SendContext context) override {
    KJ_REQUIRE(!sendEnded, "UDP send stream has ended");
    co_await channel->send(context.getParams().getDatagram());
  }

  kj::Promise<void> end(EndContext) override {
    sendEnded = true;
    return channel->end();
  }
  kj::Promise<void> run(rpc::DatagramStream::Client received) {
    KJ_TRY {
      for (;;) {
        KJ_IF_SOME(datagram, co_await channel->receive()) {
          auto request = received.sendRequest();
          request.setDatagram(datagram);
          co_await request.send();
        } else {
          break;
        }
      }
      co_await received.endRequest().sendIgnoringResult();
    }
    KJ_CATCH(exception) {
      KJ_LOG(INFO, "UDP receive failed", exception);
      co_await received.abortRequest().sendIgnoringResult();
    }
  }
  kj::Own<void> ownWorker;
  kj::Own<DatagramChannel> channel;
  kj::Promise<void> pump;
  bool sendEnded = false;
};

kj::Promise<void> UdpEgressCustomEvent::receiveRpc(
    OpenUdpContext context, kj::Own<WorkerInterface> worker) {
  auto& workerRef = *worker;
  return receiveRpc(context, workerRef, kj::mv(worker));
}

kj::Promise<void> UdpEgressCustomEvent::receiveRpc(
    OpenUdpContext context, WorkerInterface& worker, kj::Own<void> ownWorker) {
  auto opened = kj::newPromiseAndFulfiller<kj::Own<DatagramChannel>>();
  auto params = context.getParams();
  auto event =
      kj::refcounted<UdpEgressCustomEvent>(kj::str(params.getHost()), kj::mv(opened.fulfiller));
  co_await worker.customEventReportingFailure(*event);
  auto channel = co_await opened.promise;
  context.getResults().setMaxDatagramSize(channel->getMaxDatagramSize());
  context.getResults().setSend(
      kj::heap<UdpEgressRpcStream>(kj::mv(channel), params.getReceived(), kj::mv(ownWorker)));
}

kj::Promise<WorkerInterface::CustomEvent::Result> UdpConnectCustomEvent::run(
    kj::Own<IoContext_IncomingRequest> incomingRequest,
    kj::Maybe<kj::StringPtr> entrypointName,
    kj::Maybe<Worker_VersionInfo> versionInfo,
    Frankenvalue props,
    kj::TaskSet& waitUntilTasks,
    bool isDynamicDispatch) {
  auto& context = incomingRequest->getContext();

  incomingRequest->delivered("udp_connect"_kj);

  auto outcome = EventOutcome::OK;
  KJ_TRY {
    co_await context.run(
        [this, entrypointName, clientAddress = kj::mv(incomingRequest->clientAddress),
            versionInfo = kj::mv(versionInfo), props = kj::mv(props),
            access = incomingRequest->getAccess(), isDynamicDispatch](
            Worker::Lock& lock, IoContext& context) mutable -> kj::Promise<void> {
      jsg::AsyncContextFrame::StorageScope traceScope = context.makeAsyncTraceScope(lock);
      jsg::AsyncContextFrame::StorageScope userTraceScope = context.makeUserAsyncTraceScope(lock);

      return lock.getGlobalScope().connectUdp(kj::mv(host), kj::mv(clientAddress), channel, lock,
          lock.getExportedHandler(entrypointName, kj::mv(versionInfo), kj::mv(props),
              context.getActor(), kj::mv(access), isDynamicDispatch));
    });
  }
  KJ_CATCH(e) {
    context.logUncaughtExceptionAsync(
        UncaughtExceptionSource::REQUEST_HANDLER, kj::mv(e), *incomingRequest);
    outcome = EventOutcome::EXCEPTION;
  }

  // Same reasoning as WorkerEntrypoint::connect(): we're obliged to drain() once delivered() has
  // been called, to let any waitUntil() tasks the handler scheduled keep running in the
  // background.
  incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
  co_return Result{.outcome = outcome};
}

kj::Promise<WorkerInterface::CustomEvent::Result> UdpConnectCustomEvent::sendRpc(
    capnp::HttpOverCapnpFactory&,
    capnp::ByteStreamFactory&,
    FrankenvalueHandler&,
    rpc::EventDispatcher::Client dispatcher) {
  auto rpcChannel = newNeuterableDatagramChannel(channel);
  KJ_DEFER(rpcChannel->neuter(KJ_EXCEPTION(DISCONNECTED, "UDP RPC event ended")));

  auto req = dispatcher.udpConnectRequest();
  req.setHost(host);
  req.setDown(kj::heap<OutgoingRpcDatagramStream>(rpcChannel.addRef()));
  auto sent = req.send();
  auto up = sent.getUp();

  EventOutcome outcome = EventOutcome::UNKNOWN;
  auto responseTask = sent.then([&outcome](auto response) { outcome = response.getResult(); });
  auto pumpTask =
      pumpDatagramsToRpc(rpcChannel.addRef(), kj::mv(up)).then([]() -> kj::Promise<void> {
    return kj::NEVER_DONE;
  });
  co_await responseTask.exclusiveJoin(kj::mv(pumpTask));
  co_return Result{.outcome = outcome};
}

kj::Promise<void> UdpConnectCustomEvent::receiveRpc(
    UdpConnectContext context, WorkerInterface& worker) {
  auto params = context.getParams();
  auto channel = kj::rc<RpcDatagramChannel>(params.getDown());
  KJ_DEFER(channel->disconnect(KJ_EXCEPTION(DISCONNECTED, "UDP RPC event ended")));

  rpc::DatagramStream::Client up = kj::heap<IncomingRpcDatagramStream>(channel.downgrade());
  capnp::PipelineBuilder<rpc::EventDispatcher::UdpConnectResults> pipelineBuilder;
  pipelineBuilder.setUp(kj::cp(up));
  context.setPipeline(pipelineBuilder.build());
  context.getResults(capnp::MessageSize{4, 1}).setUp(kj::mv(up));

  auto event = kj::heap<UdpConnectCustomEvent>(kj::str(params.getHost()), *channel);
  auto result = co_await worker.customEvent(kj::mv(event));
  co_await channel->endOutgoing();
  context.getResults().setResult(result.outcome);
}

tracing::EventInfo UdpConnectCustomEvent::getEventInfo() const {
  return tracing::ConnectEventInfo();
}

kj::Rc<kj::TlsStarterCallback> setupInternalTlsRendezvous(kj::TlsStarterCallback& peerStarter) {
  auto rendezvous = kj::rc<TlsRendezvous>();

  kj::Function<kj::Promise<void>(kj::StringPtr)> peerClaim =
      TlsRendezvous::Claim(rendezvous.addRef(), TlsRendezvous::Side::PEER);
  peerStarter = kj::mv(peerClaim);

  kj::Function<kj::Promise<void>(kj::StringPtr)> handlerClaim =
      TlsRendezvous::Claim(kj::mv(rendezvous), TlsRendezvous::Side::HANDLER);
  auto handlerStarter = kj::heap<kj::TlsStarterCallback>();
  *handlerStarter = kj::mv(handlerClaim);
  return handlerStarter;
}

jsg::Ref<Socket> connectImpl(jsg::Lock& js,
    kj::Maybe<ServiceStub> fetcher,
    AnySocketAddress address,
    jsg::Optional<SocketOptions> options) {

  auto& ioContext = IoContext::current();

  bool udp = false;
  KJ_IF_SOME(opts, options) {
    if (FeatureFlags::get(js).getUdpEgress()) {
      KJ_IF_SOME(protocol, opts.protocol) {
        JSG_REQUIRE(protocol == "tcp" || protocol == "udp", TypeError,
            "Socket protocol must be 'tcp' or 'udp'.");
        udp = protocol == "udp";
      }
    }
    if (udp) {
      JSG_REQUIRE(
          opts.secureTransport == kj::none && !opts.allowHalfOpen && opts.highWaterMark == kj::none,
          TypeError, "UDP does not support TCP socket options.");
    }
  }

  JSG_REQUIRE(
      !udp || fetcher == kj::none, TypeError, "UDP is not supported through service bindings.");

  // Extract the domain/ip we are connecting to from the address.
  kj::String domain;
  bool isDefaultFetchPort = false;

  // If the address is an IPv4-mapped IPv6 address, this holds the dotted-quad key its connect
  // override would be registered under, so a synthetic IPv4 override (e.g. Hyperdrive's) also
  // matches the mapped spelling.
  kj::Maybe<kj::String> mappedOverrideKey;

  // node:net reports every TypeError below whose message starts with "Specified address" as
  // ENOTFOUND, so such a message must only mean that the address can't be used.
  KJ_SWITCH_ONEOF(address) {
    KJ_CASE_ONEOF(str, kj::String) {
      // We need just the hostname part of the address, i.e. we want to strip out the port.
      // We do this using the standard URL parser since it will handle IPv6 for us as well.
      auto input = kj::str("fake://", str);
      auto url = JSG_REQUIRE_NONNULL(
          jsg::Url::tryParse(input.asPtr()), TypeError, "Specified address could not be parsed.");
      auto host = url.getHostname();
      auto port = url.getPort();
      JSG_REQUIRE(host != ""_kj, TypeError, "Specified address is missing hostname.");
      JSG_REQUIRE(port != ""_kj, TypeError, "Specified address is missing port.");
      isDefaultFetchPort = port == "443"_kj || port == "80"_kj;
      KJ_IF_SOME(ipv4, tryGetMappedIpv4(host)) {
        mappedOverrideKey = kj::str(ipv4, ":", port);
      }
      domain = kj::str(host);
    }
    KJ_CASE_ONEOF(record, SocketAddress) {
      KJ_IF_SOME(ipv4, tryGetMappedIpv4(record.hostname)) {
        mappedOverrideKey = kj::str(ipv4, ":", record.port);
      }
      domain = kj::heapString(record.hostname);
      isDefaultFetchPort = record.port == 443 || record.port == 80;
    }
  }

  // Convert the address to a string that we can pass to kj.
  auto addressStr = kj::str("");
  KJ_SWITCH_ONEOF(address) {
    KJ_CASE_ONEOF(str, kj::String) {
      addressStr = kj::mv(str);
    }
    KJ_CASE_ONEOF(record, SocketAddress) {
      addressStr = kj::str(record.hostname, ":", record.port);
    }
  }

  JSG_REQUIRE(isValidHost(addressStr), TypeError,
      "Specified address is empty string, contains unsupported characters or is too long.");

  kj::Maybe<ServiceStub> actualFetcher;
  KJ_IF_SOME(f, fetcher) {
    actualFetcher = kj::mv(f);
  } else {
    // Support calling into arbitrary callbacks for any registered "magic" addresses for which
    // custom connect() logic is needed. Note that these overrides should only apply to calls of the
    // global connect() method, not for fetcher->connect(), hence why we check for them here.
    auto& globalScope = ioContext.getCurrentLock().getGlobalScope();
    if (!udp) {
      KJ_IF_SOME(fn, globalScope.getConnectOverride(addressStr)) {
        return fn(js, kj::mv(options));
      }
      KJ_IF_SOME(key, mappedOverrideKey) {
        KJ_IF_SOME(fn, globalScope.getConnectOverride(key)) {
          return fn(js, kj::mv(options));
        }
      }
    }
    actualFetcher = newServiceStub(
        js, ServiceTarget(IoContext::NULL_CLIENT_CHANNEL, Fetcher::RequiresHostAndProtocol::YES));
  }

  CfProperty cf;
  kj::Own<WorkerInterface> client = KJ_ASSERT_NONNULL(actualFetcher)
                                        .getServiceTarget()
                                        .getClient(ioContext, cf.serialize(js), "connect"_kjc);

  if (udp) {
    KJ_IF_SOME(gate, ioContext.waitForOutputLocksIfNecessary()) {
      client = newPromisedWorkerInterface(
          kj::mv(gate).then([client = kj::mv(client)]() mutable { return kj::mv(client); }));
    }
    auto opened = kj::newPromiseAndFulfiller<kj::Own<DatagramChannel>>();
    auto event =
        kj::refcounted<UdpEgressCustomEvent>(kj::str(addressStr), kj::mv(opened.fulfiller));
    kj::Rc<WorkerInterface> owner(kj::mv(client));
    auto status = owner->customEventReportingFailure(*event)
                      .attach(owner.addRef())
                      .then([](auto) -> kj::Maybe<kj::Exception> {
      return kj::none;
    }, [](kj::Exception&& exception) -> kj::Maybe<kj::Exception> { return kj::mv(exception); });
    auto channel = opened.promise.then(
        [owner = kj::mv(owner)](auto channel) mutable { return channel.attach(kj::mv(owner)); });
    return setupDatagramSocket(js, kj::heap<PromisedDatagramChannel>(kj::mv(channel)),
        kj::mv(addressStr), kj::none, kj::mv(status));
  }

  // Set up the connection.
  auto headers = kj::heap<kj::HttpHeaders>(ioContext.getHeaderTable());
  kj::HttpConnectSettings httpConnectSettings = {.useTls = false};
  SecureTransportKind secureTransport = SecureTransportKind::OFF;
  KJ_IF_SOME(opts, options) {
    secureTransport = parseSecureTransport(opts);
    httpConnectSettings.useTls = secureTransport == SecureTransportKind::ON;
  }
  // Whoever serves the CONNECT can fill the slot in for as long as its call is pending. The
  // connection owns that call, so the connection keeps the slot alive along with the Socket: a
  // request can end, taking its Socket with it, while the connection is still in use, by a
  // response body for instance.
  auto tlsStarter = kj::rc<kj::TlsStarterCallback>();
  if (secureTransport == SecureTransportKind::STARTTLS) {
    // Offer the slot only on a socket that can actually act on it: startTls() insists on
    // 'starttls'. Whoever serves the CONNECT reads the slot's presence as a promise that this
    // socket is prepared to upgrade, and may wait to be told that it has.
    httpConnectSettings.tlsStarter = *tlsStarter;
  }

  KJ_IF_SOME(promise, ioContext.waitForOutputLocksIfNecessary()) {
    // Wrap the real WorkerInterface in a promised interface that defers connect
    // until the DO output gate clears.
    client = newPromisedWorkerInterface(
        kj::mv(promise).then([client = kj::mv(client)]() mutable { return kj::mv(client); }));
  }

  auto settlement = kj::rc<ConnectSettlement>();
  auto httpClient = asHttpClientForConnect(kj::mv(client), settlement.addRef());
  auto request = httpClient->connect(addressStr, *headers, httpConnectSettings);
  request.connection = request.connection.attach(kj::mv(httpClient), tlsStarter.addRef());
  auto result = setupSocket(js, kj::mv(request.connection), kj::mv(addressStr),
      kj::none /* localAddress */, kj::none /* tls */, kj::mv(options), tlsStarter.toOwn(),
      secureTransport, SocketProtocol::TCP, kj::mv(domain), isDefaultFetchPort,
      kj::none /* maybeOpenedPrPair */);
  result->setConnectSettlement(kj::mv(settlement));
  // `handleProxyStatus` needs an initialized refcount to use `JSG_THIS`, hence it cannot be
  // called in Socket's constructor. Also it's only necessary when creating a Socket as a result of
  // a `connect`.
  result->handleProxyStatus(js, kj::mv(request.status));
  return result;
}

namespace {

// Maximum time EOF teardown waits for a downstream WorkerInterface::connect() handler to settle
// after both directions have reached EOF before dropping the connection anyway. Keeps a hanging
// peer handler from holding request metrics or actor keepalives open indefinitely.
constexpr kj::Duration CONNECT_EOF_DRAIN_TIMEOUT = 5 * kj::SECONDS;

// Wraps a WorkerInterface as a kj::HttpService so a caller of HttpClient::connect() can observe
// when the downstream WorkerInterface::connect() promise ends (resolves, rejects, or is canceled).
class ConnectTrackingService final: public kj::HttpService {
 public:
  ConnectTrackingService(kj::Own<WorkerInterface> inner, kj::Rc<ConnectSettlement> settlement)
      : inner(kj::mv(inner)),
        settlement(kj::mv(settlement)) {}

  ~ConnectTrackingService() noexcept(false) {
    KJ_IF_SOME(s, settlement) {
      s->markSettled();
    }
  }

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    return inner->request(method, url, headers, requestBody, response);
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_IF_SOME(pending, settlement) {
      auto s = kj::mv(pending);
      settlement = kj::none;
      auto onCancel = kj::defer([s = s.addRef()]() mutable { s->markSettled(); });
      auto onSuccessRef = s.addRef();
      auto onErrorRef = kj::mv(s);
      return inner->connect(host, headers, connection, response, kj::mv(settings))
          .then([s = kj::mv(onSuccessRef)]() mutable -> kj::Promise<void> {
        s->markSettled();
        return kj::READY_NOW;
      }, [s = kj::mv(onErrorRef)](kj::Exception&& e) mutable -> kj::Promise<void> {
        s->markSettled();
        return kj::mv(e);
      }).attach(kj::mv(onCancel));
    }
    return inner->connect(host, headers, connection, response, kj::mv(settings));
  }

 private:
  kj::Own<WorkerInterface> inner;
  kj::Maybe<kj::Rc<ConnectSettlement>> settlement;
};

}  // namespace

kj::Own<kj::HttpClient> asHttpClientForConnect(
    kj::Own<WorkerInterface> workerInterface, kj::Rc<ConnectSettlement> settlement) {
  auto service = kj::heap<ConnectTrackingService>(kj::mv(workerInterface), kj::mv(settlement));
  return kj::newHttpClient(*service).attach(kj::mv(service));
}

void Socket::setConnectSettlement(kj::Rc<ConnectSettlement> settlement) {
  KJ_IF_SOME(data, connectionData) {
    data->connectSettlement = kj::mv(settlement);
  }
}

void Socket::closeConnection() {
  // Only UDP has a channel to close. Check the protocol before dereferencing the connection data:
  // a TCP socket can be closed from a request other than the one that created it, which can't
  // dereference it, while close() rejects that up front for UDP.
  if (protocol == SocketProtocol::UDP) {
    KJ_IF_SOME(data, connectionData) {
      KJ_IF_SOME(channel, data->connectionStream.tryGet<kj::Rc<DatagramChannel>>()) {
        channel->close();
      }
    }
  }
  { auto _ = kj::mv(connectionData); }
  connectionData = kj::none;
  { auto _ = kj::mv(drainingConnection); }
  drainingConnection = kj::none;
}

void Socket::releaseConnectionAfterEof() {
  kj::Maybe<IoOwn<ConnectionData>> dataMaybe = kj::mv(connectionData);
  connectionData = kj::none;
  KJ_IF_SOME(data, dataMaybe) {
    KJ_IF_SOME(connData, data.tryGet()) {
      // Cancel the disconnect watcher first so its wait-until task ends immediately even if we wait
      // below for the downstream connect() handler to finish.
      connData.watchForDisconnectTask = kj::none;
      auto settlementMaybe = kj::mv(connData.connectSettlement);
      connData.connectSettlement = kj::none;
      KJ_IF_SOME(settlement, settlementMaybe) {
        KJ_IF_SOME(settled, settlement->whenSettled()) {
          if (connData.connectionStream.is<kj::Rc<kj::AsyncIoStream>>()) {
            auto& ioContext = IoContext::current();
            drainingConnection = ioContext.createObject<kj::Promise<void>>(
                kj::mv(settled)
                    .exclusiveJoin(ioContext.afterLimitTimeout(CONNECT_EOF_DRAIN_TIMEOUT))
                    .catch_([](kj::Exception&&) {})
                    .then([held = kj::Maybe<ConnectionData>(kj::mv(connData))]() mutable {
              // Explicitly drop the connection and its attached client/metrics now rather
              // than waiting for the task to be destroyed on close() or GC.
              held = kj::none;
            }).eagerlyEvaluate([](kj::Exception&&) {}));
          }
        }
      }
    }
  }
}

namespace {

// Resolves with the reason `promise` rejects with, or with kj::none if it resolves, so that a
// continuation runs whatever the outcome.
jsg::Promise<kj::Maybe<jsg::Value>> captureRejection(jsg::Lock& js, jsg::Promise<void> promise) {
  return promise.then(js, [](jsg::Lock&) -> kj::Maybe<jsg::Value> { return kj::none; },
      [](jsg::Lock&, jsg::Value reason) -> kj::Maybe<jsg::Value> { return kj::mv(reason); });
}

}  // namespace

jsg::Promise<void> Socket::close(jsg::Lock& js) {
  // Check ownership before changing teardown state, even when a close is already pending.
  if (protocol == SocketProtocol::UDP) {
    KJ_IF_SOME(data, connectionData) {
      static_cast<void>(*data);
    }
  }
  if (isClosing) {
    // Drop any post-relay EOF drain immediately when close() is called explicitly.
    { auto _ = kj::mv(drainingConnection); }
    drainingConnection = kj::none;
    return closedPromiseCopy.whenResolved(js);
  }

  isClosing = true;
  failPendingAcceptance(js);
  kj::Maybe<jsg::Promise<void>> datagramClose;
  if (protocol == SocketProtocol::UDP) {
    // Value streams have a normal close queue, rather than the byte controller's flush and
    // pending-closure hooks. Queue close now so subsequent writes fail and prior packets drain.
    datagramClose = writable.forceClose(js);
    KJ_ASSERT_NONNULL(datagramClose).markAsHandled(js);
  } else {
    writable.setPendingClosure(js);
    readable.setPendingClosure(js);
  }

  // Cancel TCP reads before flushing, so a pending read() settles without waiting for it.
  // UDP waits for its value-stream close: a failed write must still error pending reads.
  // Cancelling can throw, e.g. when close() is called from a request other than
  // the one that created the socket; turn that into a rejection that the chain below reports.
  // The chain only subscribes once the flush is done, so mark it handled to avoid reporting the
  // rejection as unhandled in the meantime.
  auto cancelPromise = protocol == SocketProtocol::UDP ? js.resolvedPromise() : js.tryCatch([&] {
    return readable.forceCancel(js, js.typeError("This socket has been closed."_kj));
  }, [&](jsg::Value error) { return js.rejectedPromise<void>(kj::mv(error)); });
  cancelPromise.markAsHandled(js);

  // Wait until the socket connects (successfully or otherwise), then flush the writable.
  // Note: `self` (jsg::Ref) is captured in each continuation to prevent GC from collecting
  // this object while the promise chain is pending. Without it, the bare `this` pointer dangles.
  auto flushed = openedPromiseCopy.whenResolved(js).then(
      js, [self = JSG_THIS, datagramClose = kj::mv(datagramClose)](jsg::Lock& js) mutable {
    KJ_IF_SOME(closed, datagramClose) {
      return kj::mv(closed);
    }
    if (!self->writable.isClosedOrClosing(js)) {
      return self->writable.forceFlush(js);
    }
    return js.resolvedPromise();
  });

  // The rest of the teardown runs even if the flush fails, as it does when the connection failed
  // and can while a pipe is writing to the writable. The first failure is reported through `closed`
  // once the connection is gone.
  return captureRejection(js, kj::mv(flushed))
      .then(js,
          [self = JSG_THIS, cancelPromise = kj::mv(cancelPromise)](
              jsg::Lock& js, kj::Maybe<jsg::Value> flushError) mutable {
    // Forcibly abort the writable stream. Operations still queued on it (a pipe's pending
    // close, for instance) are rejected with this reason, so it must be a real error rather
    // than the undefined that a reasonless abort() produces.
    auto reason = js.typeError("This socket has been closed."_kj);
    // If a UDP send failed, leave the readable alone: cancelling it would end a pending read()
    // cleanly, while closing the channel below errors it, as a failed write must.
    if (self->protocol == SocketProtocol::UDP && flushError == kj::none) {
      JSG_TRY(js) {
        cancelPromise = self->readable.forceCancel(js, reason);
      }
      JSG_CATCH(error) {
        cancelPromise = js.rejectedPromise<void>(kj::mv(error));
      }
    }
    auto abortPromise = [&] {
      JSG_TRY(js) {
        return self->writable.forceAbort(js, reason);
      }
      JSG_CATCH(error) {
        return js.rejectedPromise<void>(kj::mv(error));
      }
    }();
    // Nothing subscribes to abortPromise until cancelPromise resolves, and nothing ever does if
    // cancelPromise rejects. Mark it handled so that a rejection in the meantime isn't reported
    // as unhandled; if cancelPromise resolves, the rejection still propagates through the chain.
    abortPromise.markAsHandled(js);

    // The below is effectively `Promise.all(cancelPromise, abortPromise)`
    auto streamsClosed =
        cancelPromise.then(js, [abortPromise = kj::mv(abortPromise)](jsg::Lock& js) mutable {
      return kj::mv(abortPromise);
    });
    return captureRejection(js, kj::mv(streamsClosed))
        .then(js,
            [flushError = kj::mv(flushError)](
                jsg::Lock&, kj::Maybe<jsg::Value> streamsError) mutable -> kj::Maybe<jsg::Value> {
      KJ_IF_SOME(error, flushError) {
        return kj::mv(error);
      }
      return kj::mv(streamsError);
    });
  }).then(js, [self = JSG_THIS](jsg::Lock& js, kj::Maybe<jsg::Value> error) mutable {
    // Destroy the connection stream to close the connection.
    self->closeConnection();

    KJ_IF_SOME(e, error) {
      if (self->protocol == SocketProtocol::UDP) {
        // A pipelined send failure may first surface when ending the send stream. Reject both
        // `closed` and close() itself.
        self->closedResolver.reject(js, e.getHandle(js));
        js.throwException(kj::mv(e));
      }
      self->errorHandler(js, kj::mv(e));
    } else {
      self->resolveFulfiller(js, kj::none);
    }
  });
}

void ConnectAcceptance::accept() {
  KJ_IF_SOME(failed, state.tryGet<Failed>()) {
    JSG_FAIL_REQUIRE(Error, failed.reason);
  }
  KJ_IF_SOME(pending, state.tryGet<Pending>()) {
    // Settle the state before answering, so that nothing the answer sets off can answer again.
    auto& response = pending.response;
    state = Accepted{};
    response.accept(200, "OK", headers);
    accepted.signal();
  }
}

void ConnectAcceptance::setFailed(kj::StringPtr reason) {
  state = Failed{kj::str(reason)};
  accepted.reject(JSG_KJ_EXCEPTION(DISCONNECTED, Error, reason));
}

void ConnectAcceptance::fail(kj::StringPtr reason) {
  KJ_IF_SOME(pending, state.tryGet<Pending>()) {
    auto& response = pending.response;
    setFailed(reason);
    // The peer learns only that the connection failed: Socket::handleProxyStatus() reports every
    // unsuccessful status the same way.
    response.reject(502, "Bad Gateway", headers, static_cast<uint64_t>(0));
  }
}

bool ConnectAcceptance::abandon(kj::StringPtr reason) {
  if (isPending()) {
    setFailed(reason);
    return true;
  }
  return false;
}

void Socket::setAcceptance(IoOwn<ConnectAcceptance> pendingAcceptance) {
  acceptance = kj::mv(pendingAcceptance);
}

void Socket::setConnectHandlerPromise(jsg::Lock& js, jsg::JsPromise promise) {
  connectHandlerPromise = jsg::JsRef<jsg::JsPromise>(js, promise);
}

bool Socket::isConnectHandlerFinished(jsg::Lock& js) {
  KJ_IF_SOME(promise, connectHandlerPromise) {
    return promise.getHandle(js).state() != jsg::PromiseState::PENDING;
  }
  // The handler hasn't returned yet.
  return false;
}

void Socket::accept(jsg::Lock& js) {
  auto& a = JSG_REQUIRE_NONNULL(acceptance, TypeError,
      "accept() can only be called on the socket passed to a connect() handler whose peer "
      "requested secureTransport 'on'.");
  // JavaScript that runs after the handler has finished, such as a microtask the handler queued,
  // can't accept the connection, even though the runtime has yet to abandon it.
  if (a->isPending() && isConnectHandlerFinished(js)) {
    JSG_FAIL_REQUIRE(Error, ConnectAcceptance::UNACCEPTED_REASON);
  }
  a->accept();
}

void Socket::failPendingAcceptance(jsg::Lock& js) {
  KJ_IF_SOME(a, acceptance) {
    if (!isConnectHandlerFinished(js)) {
      a->fail("The connect() handler's socket closed before it accepted the connection."_kj);
    }
  }
}

void ConnectHandlerRelay::start(kj::Promise<void> promise) {
  KJ_REQUIRE(!handlerFinished, "connect() handler already finished");
  KJ_REQUIRE(relay == kj::none, "connect() handler's socket is already relayed");
  relay = kj::mv(promise);
}

kj::Promise<void> ConnectHandlerRelay::whenEnded() {
  markHandlerFinished();
  KJ_IF_SOME(r, relay) {
    auto result = kj::mv(r);
    relay = kj::none;
    return result;
  }
  return kj::READY_NOW;
}

void Socket::setHandlerRelay(IoOwn<ConnectHandlerRelay> relay) {
  handlerRelay = kj::mv(relay);
}

void Socket::requireRelayable(jsg::Lock& js) {
  JSG_REQUIRE(protocol == SocketProtocol::TCP, TypeError,
      "proxyTo() is not supported for datagram sockets.");
  constexpr auto closedMessage = "proxyTo() cannot relay a socket that is closed or closing.";
  // Checked before isRelayed, so that the sockets of a relay that has ended report being closed.
  JSG_REQUIRE(connectionData != kj::none && !isClosing, TypeError, closedMessage);
  JSG_REQUIRE(!isRelayed, TypeError, "The socket is already being relayed by proxyTo().");
  // Checked before the checks below, which a finished handler's socket also fails once its
  // neutered connection is seen to have disconnected, so that the refusal doesn't depend on when
  // that is.
  KJ_IF_SOME(h, handlerRelay) {
    JSG_REQUIRE(!h->isHandlerFinished(), TypeError,
        "proxyTo() cannot relay the socket passed to a connect() handler once the handler has "
        "finished, since its connection closes then.");
  }
  // A socket can also be done without close(): its peer disconnected, its connection attempt
  // failed, or its writable was closed, by the app on a half-open socket or on reaching EOF without
  // allowHalfOpen. Relaying it would fail at once and tear down the other socket.
  JSG_REQUIRE(!isDisconnected && !writable.isClosedOrClosing(js), TypeError, closedMessage);
  JSG_REQUIRE(!readable.isLocked(js) && !writable.isLocked(js), TypeError,
      "proxyTo() cannot relay a socket whose readable or writable is locked.");
}

void Socket::endRelay(jsg::Lock& js, kj::Maybe<jsg::Value> error) {
  // close() settles `closed` itself, once it has finished tearing the connection down.
  if (isClosing) return;
  isClosing = true;

  KJ_IF_SOME(e, error) {
    failPendingAcceptance(js);
    // The other direction may still be running, so stop it.
    auto reason = jsg::JsValue(e.getHandle(js));
    readable.forceCancel(js, reason).markAsHandled(js);
    writable.forceAbort(js, reason).markAsHandled(js);
    closedResolver.reject(js, e.getHandle(js));
    closeConnection();
  } else {
    // Both directions have ended, so the streams are already closed.
    closedResolver.resolve(js);
    releaseConnectionAfterEof();
  }
}

void Socket::proxyTo(jsg::Lock& js, jsg::Ref<Socket> other, jsg::Optional<ProxyToOptions> options) {
  JSG_REQUIRE(other.get() != this, TypeError, "A socket cannot be proxied to itself.");
  // Check both before starting either direction, so that a socket that can't be relayed is
  // reported before anything has been taken from the other.
  requireRelayable(js);
  other->requireRelayable(js);

  kj::Maybe<JsAbortSignal> signal;
  KJ_IF_SOME(o, options) {
    signal = kj::mv(o.signal);
  }
  // A single signal aborts both directions.
  auto pipeOptions = [&js, &signal]() {
    return PipeToOptions{
      .signal = signal.map([&js](JsAbortSignal& s) { return s.addRef(js); }),
    };
  };

  // Set before either pipe starts, so that reaching EOF doesn't close the socket's write side
  // under the opposite direction. See maybeCloseWriteSide().
  isRelayed = true;
  other->isRelayed = true;
  auto fromThem = other->readable.pipeTo(js, writable, pipeOptions());
  auto toThem = readable.pipeTo(js, other->writable, pipeOptions());

  // Resolves once the relay has ended, whatever its outcome: both sockets' `closed` report that.
  auto otherOnFailure = other.addRef();
  auto relay =
      whenBothResolved(js, kj::mv(fromThem), kj::mv(toThem))
          .then(js,
              JSG_VISITABLE_LAMBDA((self = JSG_THIS, other = other.addRef()), (self, other),
                  (jsg::Lock& js) {
                    self->endRelay(js, kj::none);
                    other->endRelay(js, kj::none);
                    return js.resolvedPromise();
                  }),
              JSG_VISITABLE_LAMBDA((self = JSG_THIS, other = kj::mv(otherOnFailure)), (self, other),
                  (jsg::Lock& js, jsg::Value error) {
                    self->endRelay(js, error.addRef(js));
                    other->endRelay(js, kj::mv(error));
                    return js.resolvedPromise();
                  }));

  // A connect() handler's connection stays open until the relay ends, however soon the handler
  // finishes. Any other relay is kept going as a ctx.waitUntil() task would be, since proxyTo()
  // returns nothing that the application could pass to waitUntil() itself.
  auto& context = IoContext::current();
  bool keptByHandler = false;
  for (Socket* socket: {this, other.get()}) {
    KJ_IF_SOME(h, socket->handlerRelay) {
      h->start(context.awaitJs(js, relay.whenResolved(js)));
      keptByHandler = true;
    }
  }
  if (!keptByHandler) {
    context.addWaitUntil(context.awaitJs(js, kj::mv(relay)));
  }
}

jsg::Ref<Socket> Socket::startTls(jsg::Lock& js, jsg::Optional<TlsOptions> tlsOptions) {
  JSG_REQUIRE(
      secureTransport != SecureTransportKind::ON, TypeError, "Cannot startTls on a TLS socket.");
  auto& connData = JSG_REQUIRE_NONNULL(
      connectionData, TypeError, "The connection was closed before startTls could be started.");
  // Dereference connectionData before writable.flush() so calling startTls() from a different
  // IoContext throws immediately rather than registering a flush continuation that later runs in
  // the owning request.
  kj::Maybe<kj::Rc<ConnectSettlement>> connectSettlement;
  KJ_IF_SOME(settlement, connData->connectSettlement) {
    connectSettlement = settlement.addRef();
  }
  // TODO(cleanup): Error message is misleading when startTls() is used in the connect handler as
  // its socket is passed in and no starttls option can be set there - provide more descriptive
  // error message.
  auto invalidOptKindMsg =
      "The `secureTransport` socket option must be set to 'starttls' for startTls to be used.";
  JSG_REQUIRE(secureTransport == SecureTransportKind::STARTTLS, TypeError, invalidOptKindMsg);
  JSG_REQUIRE(domain != kj::none, TypeError,
      "startTls has already been called on this socket, or the socket was transferred over RPC.");
  JSG_REQUIRE(
      !isRelayed, TypeError, "startTls() cannot be called on a socket relayed by proxyTo().");

  KJ_IF_SOME(opts, tlsOptions) {
    if (opts.expectedServerHostname != kj::none) {
      if (util::Autogate::isEnabled(util::AutogateKey::STARTTLS_REJECT_EXPECTED_SERVER_HOSTNAME)) {
        JSG_FAIL_REQUIRE(
            TypeError, "The expectedServerHostname option is not currently supported in startTls.");
      } else {
        LOG_ERROR_PERIODICALLY(
            "NOSENTRY startTls called with unsupported expectedServerHostname option");
      }
    }
  }

  // The current socket's writable buffers need to be flushed. The socket's WritableStream is backed
  // by an AsyncIoStream which doesn't implement any buffering, so we don't need to worry about
  // flushing. But the JS WritableStream holds a queue so some data may still be buffered. This
  // means we need to flush the WritableStream.
  //
  // Detach the AsyncIoStream from the Writable/Readable streams and make them unusable.
  //
  // We pass the upgrade continuation directly to 3-argument `awaitJs()` so the upgraded stream
  // promise is handed straight to KJ in one microtask without parking an `IoOwn` on the V8 heap.
  // Because the continuation is a `JSG_VISITABLE_LAMBDA`, `awaitJs()` stores it in the JS handler
  // so V8 GC can trace `self` and `openedResolver` and collect reference cycles if `flush()` never
  // settles. If the returned upgraded socket and its streams are all garbage-collected before
  // `flush()` completes, `awaitJs()` skips the continuation, leaving the original socket intact
  // and usable as plaintext.
  auto& context = IoContext::current();
  auto openedPrPair = js.newPromiseAndResolver<SocketInfo>();
  auto secureStreamPromise = context.awaitJs(js, writable.flush(js),
      // The openedResolver is a jsg::Promise::Resolver. It should be gc visited here in
      // case the opened promise it resolves captures a circular references to itself in
      // JavaScript (which is most likely). This prevents a possible memory leak.
      // We also capture a strong reference to the original Socket instance that is being
      // upgraded in order to prevent it from being GC'd while we are waiting for the
      // flush to complete. While it is unlikely to be GC'd while we are waiting because
      // the user code *likely* is holding a active reference to it at this point, we
      // don't want to take any chances. This prevents a possible UAF.
      // `kj::TlsStarterCallback` currently reports only handshake completion and not
      // negotiated TLS metadata (e.g. SNI/ALPN), so we clone any pre-upgrade `tls` metadata
      // here and forward it into `openedResolver` (for a plaintext-to-TLS upgrade this is
      // `kj::none`). Once the starter returns handshake metadata, populate `SocketInfo.tls`
      // from that result instead.
      JSG_VISITABLE_LAMBDA(
          (self = JSG_THIS, domain = kj::heapString(KJ_ASSERT_NONNULL(domain)),
              tlsOptions = kj::mv(tlsOptions), openedResolver = openedPrPair.resolver.addRef(js),
              remoteAddress = remoteAddress.clone(), localAddress = localAddress.clone(),
              tls = tls.clone()),
          (self, openedResolver),
          (jsg::Lock & js) mutable->kj::Promise<kj::Own<kj::AsyncIoStream>> {
            auto& context = IoContext::current();

            self->detachStreams(js);

            // We should set this before closedResolver.resolve() in order to give the user
            // the option to check if the closed promise is resolved due to upgrade or not.
            self->upgraded = true;
            self->closedResolver.resolve(js);

            auto acceptedHostname = domain.asPtr();
            KJ_IF_SOME(s, tlsOptions) {
            KJ_IF_SOME(expectedHost, s.expectedServerHostname) {
            acceptedHostname = expectedHost;
            } else {
            }  // Needed to avoid compiler error/warning
            } else {
            }  // Needed to avoid compiler error/warning

            // All non-secure sockets should have `connectionData`, which will have a
            // `tlsStarter` if startTls is supported.
            // Though since it's inside an IoOwn, if the request's IoContext has ended
            // then `connectionData` will be null. This can happen if the flush operation is taking
            // a particularly long time (EW-8538), so we throw a JSG error if that's the case.
            auto& connData = JSG_REQUIRE_NONNULL(self->connectionData, TypeError,
                "The connection was closed before startTls completed.");

            auto& tlsStarter = connData->tlsStarter;

            // The tlsStarter is an output parameter, filled in by whichever layer actually
            // handled the CONNECT request. That layer leaves it empty when it has no way to
            // perform a TLS handshake on the connection. There is nothing we can do about it at
            // this point, so surface it to the application instead of failing an internal
            // assert.
            if (*tlsStarter == kj::none) {
            openedResolver.reject(js, js.error("startTls() is not supported on this connection."));
            JSG_FAIL_REQUIRE(Error, "startTls() is not supported on this connection.");
            }

            // Fork the starter promise because we need to create two separate things waiting
            // on it below. The first is resolving the openedResolver with a JS promise that
            // wraps one branch, the second is the kj::Promise that we use to resolve the
            // secureStream for the promised stream. This keeps us from having to bounce in and
            // out of the JS isolate lock.
            auto forkedPromise = KJ_ASSERT_NONNULL(*tlsStarter)(acceptedHostname).fork();
            IoContext::AwaitIoOperation traceOperation(context, "socket_start_tls"_kj);

            openedResolver.resolve(js,
                context.awaitIo(js, forkedPromise.addBranch(),
                    [remoteAddress = kj::mv(remoteAddress), localAddress = kj::mv(localAddress),
                        tls = kj::mv(tls)](jsg::Lock& js) mutable -> SocketInfo {
              return SocketInfo{
                .remoteAddress = kj::mv(remoteAddress),
                .localAddress = kj::mv(localAddress),
                .tls = kj::mv(tls),
              };
            }));

            // Move the stream out of the plain text socket, to ensure the stream is properly
            // destroyed when the socket is closed. startTls() is only reachable for TCP
            // sockets (UDP sockets always have secureTransport == OFF), so the connection is
            // guaranteed to be a stream here.
            kj::Own<kj::AsyncIoStream> stream =
                KJ_ASSERT_NONNULL(connData->connectionStream.tryGet<kj::Rc<kj::AsyncIoStream>>())
                    .addRef()
                    .toOwn();
            self->connectionData = kj::none;

            return forkedPromise.addBranch().then(
                [stream = kj::mv(stream)]() mutable { return kj::mv(stream); });
          }));

  // The existing tlsStarter gets consumed and we won't need it again. Pass in an empty tlsStarter
  // to `setupSocket`. The starter currently reports completion but no negotiated metadata, so the
  // returned socket preserves metadata supplied by the original transport. A future starter that
  // reports handshake metadata should replace this value instead.
  auto newTlsStarter = kj::heap<kj::TlsStarterCallback>();
  auto newSocket = setupSocket(js, kj::newPromisedStream(kj::mv(secureStreamPromise)),
      remoteAddress.clone(), localAddress.clone(), tls.clone(), kj::mv(options),
      kj::mv(newTlsStarter), SecureTransportKind::ON, protocol, kj::mv(domain), isDefaultFetchPort,
      kj::mv(openedPrPair));
  KJ_IF_SOME(settlement, connectSettlement) {
    newSocket->setConnectSettlement(kj::mv(settlement));
  }
  return newSocket;
}

namespace {

kj::Maybe<kj::StringPtr> proxyErrorTypeErrno(kj::ArrayPtr<const char> type) {
  if (type == "connection_refused"_kj.asArray()) return "ECONNREFUSED"_kj;
  if (type == "connection_timeout"_kj.asArray()) return "ETIMEDOUT"_kj;
  if (type == "dns_error"_kj.asArray() || type == "dns_timeout"_kj.asArray()) {
    return "ENOTFOUND"_kj;
  }
  if (type == "destination_unavailable"_kj.asArray() ||
      type == "destination_ip_unroutable"_kj.asArray()) {
    return "EHOSTUNREACH"_kj;
  }
  return kj::none;
}

kj::Maybe<kj::StringPtr> proxyStatusErrno(kj::StringPtr proxyStatus) {
  // Proxy-Status is a structured-field list of proxies, each with parameters, e.g.
  // `Cloudflare-Proxy;error=connection_refused`. Only a top-level `error` parameter counts, so
  // quoted strings (such as a `details` value) are skipped rather than searched.
  size_t start = 0;
  bool quoted = false;
  for (size_t i = 0; i <= proxyStatus.size(); i++) {
    if (i < proxyStatus.size()) {
      char c = proxyStatus[i];
      if (quoted) {
        if (c == '\\') {
          i++;
        } else if (c == '"') {
          quoted = false;
        }
        continue;
      }
      if (c == '"') {
        quoted = true;
        continue;
      }
      if (c != ';' && c != ',') continue;
    }
    auto item = proxyStatus.slice(start, i);
    start = i + 1;
    while (item.size() > 0 && (item.front() == ' ' || item.front() == '\t')) {
      item = item.slice(1);
    }
    while (item.size() > 0 && (item.back() == ' ' || item.back() == '\t')) {
      item = item.first(item.size() - 1);
    }
    if (!item.startsWith("error="_kj.asArray())) continue;
    auto value = item.slice("error="_kj.size());
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
      value = value.slice(1, value.size() - 1);
    }
    return proxyErrorTypeErrno(value);
  }
  return kj::none;
}

}  // namespace

namespace {

// The errno name for an OS error code of the platform this process runs on, which is the one
// that produced the failure.
kj::Maybe<kj::StringPtr> osErrorErrnoName(int code) {
#if _WIN32
  switch (code) {
    case 10061:  // WSAECONNREFUSED
      return "ECONNREFUSED"_kj;
    case 10054:  // WSAECONNRESET
      return "ECONNRESET"_kj;
    case 10060:  // WSAETIMEDOUT
      return "ETIMEDOUT"_kj;
    case 10065:  // WSAEHOSTUNREACH
      return "EHOSTUNREACH"_kj;
    case 10051:  // WSAENETUNREACH
      return "ENETUNREACH"_kj;
    case 11001:  // WSAHOST_NOT_FOUND
    case 11004:  // WSANO_DATA
      return "ENOTFOUND"_kj;
    case 11002:  // WSATRY_AGAIN
      return "EAI_AGAIN"_kj;
  }
#else
  switch (code) {
    case ECONNREFUSED:
      return "ECONNREFUSED"_kj;
    case ECONNRESET:
      return "ECONNRESET"_kj;
    case EPIPE:
      return "EPIPE"_kj;
    case ETIMEDOUT:
      return "ETIMEDOUT"_kj;
    case EHOSTUNREACH:
      return "EHOSTUNREACH"_kj;
    case ENETUNREACH:
      return "ENETUNREACH"_kj;
  }
#endif
  return kj::none;
}

}  // namespace

kj::Maybe<kj::StringPtr> connectErrnoName(const kj::Exception& exception) {
  KJ_IF_SOME(status, exception.getDetail(UDP_PROXY_STATUS_DETAIL_ID)) {
    KJ_IF_SOME(name, proxyStatusErrno(kj::str(status.asChars()))) return name;
  }
  auto description = exception.getDescription();
  // A failure raised through Rust's std::io::Error ends in "(os error N)" with the platform's
  // error code, which is classified by number. Otherwise the description carries the
  // strerror()/gai_strerror() text, from KJ ("connect(): ...", "DNS lookup failed.") or from
  // Rust's resolver ("failed to lookup address information: ...").
  KJ_IF_SOME(pos, description.find("(os error "_kj)) {
    auto digits = description.slice(pos + "(os error "_kj.size());
    size_t i = 0;
    while (i < digits.size() && digits[i] >= '0' && digits[i] <= '9') {
      i++;
    }
    if (i > 0 && i < digits.size() && digits[i] == ')') {
      KJ_IF_SOME(code, kj::str(digits.first(i)).tryParseAs<int>()) {
        KJ_IF_SOME(name, osErrorErrnoName(code)) return name;
      }
    }
  }
  if (description.contains("Connection refused"_kj)) return "ECONNREFUSED"_kj;
  if (description.contains("Connection reset by peer"_kj)) return "ECONNRESET"_kj;
  if (description.contains("Broken pipe"_kj)) return "EPIPE"_kj;
  // Linux and macOS spellings of strerror(ETIMEDOUT).
  if (description.contains("Connection timed out"_kj) ||
      description.contains("Operation timed out"_kj)) {
    return "ETIMEDOUT"_kj;
  }
  if (description.contains("No route to host"_kj)) return "EHOSTUNREACH"_kj;
  if (description.contains("Network is unreachable"_kj)) return "ENETUNREACH"_kj;
  if (description.contains("DNS lookup failed"_kj) || description.contains("getaddrinfo"_kj) ||
      description.contains("failed to lookup address information"_kj)) {
    // gai_strerror(EAI_AGAIN) on glibc and musl respectively.
    if (description.contains("Temporary failure in name resolution"_kj) ||
        description.contains("Try again"_kj)) {
      return "EAI_AGAIN"_kj;
    }
    return "ENOTFOUND"_kj;
  }
  return kj::none;
}

kj::Maybe<kj::StringPtr> connectErrnoName(const kj::HttpHeaders& responseHeaders) {
  kj::Maybe<kj::StringPtr> result;
  responseHeaders.forEach([&](kj::StringPtr name, kj::StringPtr value) {
    if (result == kj::none && strcaseeq(name, "proxy-status"_kj)) {
      result = proxyStatusErrno(value);
    }
  });
  return result;
}

void Socket::handleProxyStatus(
    jsg::Lock& js, kj::Promise<kj::HttpClient::ConnectRequest::Status> status) {
  auto& context = IoContext::current();
  using Status = kj::HttpClient::ConnectRequest::Status;
  // A rejected status becomes a synthetic 500; only the errno name of its cause is kept.
  struct Outcome {
    Status status;
    kj::Maybe<kj::StringPtr> errnoName;
  };
  auto outcome = status.then(
      [](Status&& status) { return Outcome{kj::mv(status), kj::none}; }, [](kj::Exception&& e) {
    // Let's not log errors when we have a disconnected exception.
    // If we don't filter this out, whenever connect() fails, we'll
    // have noisy errors even though the user catches the error on JS side.
    if (e.getType() != kj::Exception::Type::DISCONNECTED &&
        e.getDetail(jsg::EXCEPTION_IS_USER_ERROR) == kj::none) {
      LOG_ERROR_PERIODICALLY("Socket proxy disconnected abruptly", e);
    }
    return Outcome{Status(500, nullptr, kj::Own<kj::HttpHeaders>()), connectErrnoName(e)};
  });
  auto func = [self = JSG_THIS](jsg::Lock& js, Outcome&& outcome) mutable -> void {
    auto& status = outcome.status;
    if (status.statusCode < 200 || status.statusCode >= 300) {
      // If the status indicates an unsuccessful connection we need to reject the `closeFulfiller`
      // with an exception. This will reject the socket's `closed` promise.
      auto msg = kj::str("proxy request failed, cannot connect to the specified address");
      if (self->isDefaultFetchPort) {
        msg = kj::str(msg, ". It looks like you might be trying to connect to a HTTP-based service",
            " — consider using fetch instead");
      } else if (self->remoteAddress.orDefault(kj::String()).contains(".hyperdrive.local"_kj)) {
        // No attempts to connect to Hyperdrive should end up here, since they go through the other
        // version of handleProxyStatus. If they end up here somehow, log about it to get some
        // context that can aid in debugging.
        LOG_WARNING_PERIODICALLY(
            "attempt to connect to Hyperdrive failed to trigger connectOverride",
            self->remoteAddress, status.statusCode, status.statusText);
      } else if (self->remoteAddress.orDefault(kj::String()).contains(".workers.alt"_kj)) {
        // No attempts to connect to Hyperdrive should end up here, since they go through the other
        // version of handleProxyStatus. If they end up here somehow, log about it to get some
        // context that can aid in debugging.
        LOG_WARNING_PERIODICALLY(
            "attempt to use connectionStringOverride failed to trigger connectOverride",
            self->remoteAddress, status.statusCode, status.statusText);
      }
      self->connectErrno = outcome.errnoName;
      if (self->connectErrno == kj::none && status.headers.get() != nullptr) {
        self->connectErrno = connectErrnoName(*status.headers);
      }
      self->handleProxyError(js, JSG_KJ_EXCEPTION(FAILED, Error, msg));
    } else {
      // For outbound sockets we have no useful local address to expose. Inbound sockets (produced
      // by the `connect()` handler dispatch path) populate `localAddress` with the CONNECT
      // authority that the peer targeted.
      self->openedResolver.resolve(js,
          SocketInfo{
            .remoteAddress = self->remoteAddress.clone(),
            .localAddress = self->localAddress.clone(),
            .tls = self->tls.clone(),
          });
    }
  };
  IoContext::AwaitIoOperation traceOperation(context, "socket_connect"_kj);
  auto result = context.awaitIo(js, kj::mv(outcome), kj::mv(func));
  result.markAsHandled(js);
}

void Socket::handleProxyStatus(jsg::Lock& js, kj::Promise<kj::Maybe<kj::Exception>> connectResult) {
  // It's kind of weird to take a promise that resolves to a Maybe<Exception> but we can't just use
  // a Promise<void> and put our logic in the error handler because awaitIo doesn't provide the
  // jsg::Lock for void promises or to errorFunc implementations, only non-void success callbacks,
  // but we need the lock in our callback here.
  // TODO(cleanup): Extend awaitIo to provide the jsg::Lock in more cases.
  auto& context = IoContext::current();
  auto errorHandler = [](kj::Exception&& e) -> kj::Maybe<kj::Exception> {
    if (e.getType() != kj::Exception::Type::DISCONNECTED &&
        e.getDetail(jsg::EXCEPTION_IS_USER_ERROR) == kj::none) {
      LOG_ERROR_PERIODICALLY("Socket proxy disconnected abruptly", e);
    }
    return kj::mv(e);
  };
  auto func = [self = JSG_THIS](jsg::Lock& js, kj::Maybe<kj::Exception> result) mutable -> void {
    KJ_IF_SOME(e, result) {
      self->connectErrno = connectErrnoName(e);
      self->handleProxyError(js,
          self->protocol == SocketProtocol::UDP
              ? kj::mv(e)
              : JSG_KJ_EXCEPTION(FAILED, Error, "connection attempt failed"));
    } else {
      // For outbound sockets we have no useful local address to expose. Inbound sockets (produced
      // by the `connect()` handler dispatch path) populate `localAddress` with the CONNECT
      // authority that the peer targeted.
      self->openedResolver.resolve(js,
          SocketInfo{
            .remoteAddress = self->remoteAddress.clone(),
            .localAddress = self->localAddress.clone(),
            .tls = self->tls.clone(),
          });
    }
  };
  IoContext::AwaitIoOperation traceOperation(context, "socket_connect"_kj);
  auto result = context.awaitIo(js, connectResult.catch_(kj::mv(errorHandler)), kj::mv(func));
  result.markAsHandled(js);
}

void Socket::handleProxyError(jsg::Lock& js, kj::Exception e) {
  isDisconnected = true;
  resolveFulfiller(js, e.clone());
  openedResolver.reject(js, e.clone());
  readable.forceCancel(js, kj::none).markAsHandled(js);
  auto error = protocol == SocketProtocol::UDP ? js.exceptionToJsValue(e.clone()).getHandle(js)
                                               : js.error(e.getDescription());
  writable.forceAbort(js, error).markAsHandled(js);
}

void Socket::trackOpenedState(jsg::Lock& js) {
  // whenResolved() creates a fresh branch off the `opened` promise without consuming
  // `openedPromiseCopy` (which `close()` relies on).
  //
  // This branch merely observes `opened`; it does not settle in lockstep with it. Continuations run
  // in registration order per-promise, so other consumers of `openedPromiseCopy` (e.g. `close()`,
  // the writable opened-gate) may run before this branch updates `openedState`. That is harmless:
  // the only reader of `openedState` is serialize(), which is invoked synchronously from user code
  // (after the user awaits `socket.opened`), never from a continuation of this promise. So there is
  // no re-entrant reader that could observe a stale PENDING value.
  // The continuations hold the Socket weakly. If its request ends before `opened` settles,
  // `opened` never settles, and a strong hold would keep the Socket and its streams alive until
  // the isolate is torn down. A Socket that has been collected has no reader left for
  // `openedState`, so there is nothing to record.
  openedPromiseCopy.whenResolved(js).then(js, [self = JSG_THIS_WEAK(js)](jsg::Lock& js) mutable {
    KJ_IF_SOME(socket, self.tryAddRef(js)) {
      socket->openedState = OpenedState::OPENED;
    }
  }, [self = JSG_THIS_WEAK(js)](jsg::Lock& js, jsg::Value&&) mutable {
    // Drop the error: it is already reported on `socket.opened`, and rethrowing it here would
    // report the same failure a second time.
    KJ_IF_SOME(socket, self.tryAddRef(js)) {
      socket->openedState = OpenedState::FAILED;
    }
  });
}

void Socket::wireClosedToDisconnect(jsg::Lock& js, kj::Promise<bool> disconnected) {
  auto& context = IoContext::current();
  // The continuations hold the Socket weakly: holding it strongly would keep it alive until the
  // peer disconnects, which for a long-lived connection means it is never collected and the
  // connection is never closed by GC.
  //
  // They hold `closed`'s resolver strongly, on the other hand: it keeps `closed` alive, and with it
  // whatever awaits `closed`. An application that awaits `closed` and refers to the Socket keeps
  // the Socket alive until the peer disconnects, as it expects, while a Socket that nothing
  // awaits can still be collected, since nothing `closed` leads to refers back to it. If nothing
  // held the resolver, the Socket, `closed` and its awaiter would form a cycle that nothing
  // roots: GC would collect it, cancel the watch for the disconnect, and the awaiter would never
  // resume.
  IoContext::AwaitIoOperation traceOperation(context, "socket_disconnect"_kj);
  context.awaitIo(js, kj::mv(disconnected))
      .then(js,
          [self = JSG_THIS_WEAK(js), resolver = closedResolver.addRef(js)](
              jsg::Lock& js, bool canceled) mutable {
    // Silently ignore the canceled case without resolving anything: the Socket was GC'd or closed,
    // or maybeCloseWriteSide() has already settled `closed`.
    if (canceled) return;
    KJ_IF_SOME(socket, self.tryAddRef(js)) {
      socket->isDisconnected = true;
      // A relay settles `closed` itself once it ends, with its outcome. See proxyTo().
      if (socket->isRelayed) return;
    }
    resolver.resolve(js);
  },
          [self = JSG_THIS_WEAK(js), resolver = closedResolver.addRef(js)](
              jsg::Lock& js, jsg::Value exception) mutable {
    KJ_IF_SOME(socket, self.tryAddRef(js)) {
      socket->isDisconnected = true;
      if (socket->isRelayed) return;
    }
    resolver.reject(js, exception.getHandle(js));
  }).markAsHandled(js);
}

void Socket::handleReadableEof(jsg::Lock& js, jsg::Promise<void> onEof) {
  KJ_ASSERT(!getAllowHalfOpen(options));
  // Listen for EOF on the ReadableStream.
  onEof
      .then(
          js,
          JSG_VISITABLE_LAMBDA(
              (ref = JSG_THIS), (ref), (jsg::Lock& js) { return ref->maybeCloseWriteSide(js); }))
      .markAsHandled(js);
}

jsg::Promise<void> Socket::maybeCloseWriteSide(jsg::Lock& js) {
  // When `allowHalfOpen` is set to true then we do not automatically close the write side on EOF.
  // This code shouldn't even run since we don't set up a callback which calls it unless
  // `allowHalfOpen` is false.
  KJ_ASSERT(!getAllowHalfOpen(options));

  // A relay ends each direction on its own, closing this socket's write side once the opposite
  // direction has ended, and settles `closed` once both have. See proxyTo().
  if (isRelayed) {
    return js.resolvedPromise();
  }

  // The writable is closed, or has a close() or a flush() (from startTls() or
  // internalNewHttpClient()) queued, so don't close it again. In the last two cases its write side
  // hasn't been shut down yet. The readable has reached the peer's EOF, so resolve `closed`, and
  // cancel the disconnect watcher, whose only job is to settle it. Keep the connection: the queued
  // operation still needs it, startTls() and internalNewHttpClient() take it over, and close()
  // destroys it.
  //
  // TODO(soon): STOR-6005 follow-up. On a half-closed socket the connection stays open until
  // close() or garbage collection. Release it once the writable's close() has completed.
  if (writable.isClosedOrClosing(js)) {
    cancelDisconnectWatcher();
    closedResolver.resolve(js);
    return js.resolvedPromise();
  }

  // We want to close the socket, but only after its WritableStream has been flushed. We do this
  // below by calling `close` on the WritableStream which ensures that any data pending on it
  // is flushed. Then once the `close` either completes or fails we can be sure that any data has
  // been flushed.
  return writable.forceClose(js).then(js,
      JSG_VISITABLE_LAMBDA((ref = JSG_THIS), (ref),
          (jsg::Lock& js) {
            ref->closedResolver.resolve(js);
            // Both directions have ended: the readable has reached the peer's EOF, and forceClose()
            // has flushed what was queued on the writable and shut its write side down. Release the
            // connection once any downstream connect() handler has finished observing our EOF,
            // instead of leaving it to garbage collection or IoContext teardown.
            ref->releaseConnectionAfterEof();
          }),
      JSG_VISITABLE_LAMBDA((ref = JSG_THIS), (ref), (jsg::Lock& js, jsg::Value&& exc) {
        ref->closedResolver.reject(js, exc.getHandle(js));
        // forceClose() failed, so no clean write-side EOF was sent; tear down the connection
        // immediately rather than waiting for the peer connect() handler to finish.
        ref->closeConnection();
      }));
}

void Socket::cancelDisconnectWatcher() {
  // The watcher can't be left to finish on its own: on an in-process pipe, whenWriteDisconnected()
  // never resolves once the local write side has been shut down. Canceling it resolves
  // `disconnected` as canceled (see handleDisconnected()), so the task that awaits it in
  // wireClosedToDisconnect() finishes. The connection itself stays open, so the close() or flush()
  // still queued on the writable completes, and the peer sees it before the connection goes away.
  KJ_IF_SOME(data, connectionData) {
    data->watchForDisconnectTask = kj::none;
  }
}

void Socket::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  auto& handler = JSG_REQUIRE_NONNULL(
      serializer.getExternalHandler(), DOMDataCloneError, "Socket can only be serialized for RPC.");
  auto externalHandler = dynamic_cast<RpcSerializerExternalHandler*>(&handler);
  JSG_REQUIRE(
      externalHandler != nullptr, DOMDataCloneError, "Socket can only be serialized for RPC.");

  // The RPC transfer mechanism below (readable/writable serialize()) pumps through byte-oriented
  // capnp ByteStream plumbing that has no message-boundary concept, so it cannot preserve datagram
  // boundaries. Rather than silently corrupting a UDP socket's semantics on the other end, reject
  // the transfer outright.
  JSG_REQUIRE(protocol == SocketProtocol::TCP, DOMDataCloneError,
      "Transferring a UDP socket over RPC is not yet supported.");

  // serialize() is synchronous and cannot await `opened`, so we require the caller to have already
  // done so. This guarantees the connection is established and the SocketInfo (remote/local address)
  // written below is authoritative, and avoids transferring a socket whose connection failed.
  switch (openedState) {
    case OpenedState::PENDING:
      JSG_FAIL_REQUIRE(DOMDataCloneError,
          "A Socket can only be serialized after it has opened. Await `socket.opened` before "
          "transferring the socket over RPC.");
    case OpenedState::FAILED:
      JSG_FAIL_REQUIRE(DOMDataCloneError, "A Socket whose connection failed cannot be serialized.");
    case OpenedState::OPENED:
      break;
  }
  // Only the handler that received the connection can answer its peer.
  KJ_IF_SOME(a, acceptance) {
    JSG_REQUIRE(!a->isPending(), DOMDataCloneError,
        "A Socket can only be serialized after its connection has been accepted. Call "
        "`socket.accept()` before transferring the socket over RPC.");
  }

  // Serialize the socket metadata, referencing the stream externals
  // The call to write is synchronous, so capturing this is safe.
  externalHandler->write(
      [this, remoteAddr = kj::str(remoteAddress), localAddr = localAddress.clone(),
          tls = tls.clone(), transport = toRpcSecureTransport(secureTransport),
          allowHalfOpen = getAllowHalfOpen(options)](
          rpc::JsValue::External::Builder builder) mutable {
    auto socket = builder.initSocket();
    socket.setRemoteAddress(remoteAddr);
    socket.setSecureTransport(transport);
    socket.setIsDefaultFetchPort(isDefaultFetchPort);
    socket.setAllowHalfOpen(allowHalfOpen);
    KJ_IF_SOME(local, localAddr) {
      socket.setLocalAddress(local);
    }
    KJ_IF_SOME(info, tls) {
      info.toCapnp(socket.initTls());
    }
  });

  // Serialize the readable and writable streams as separate externals
  readable.serialize(js, serializer);

  writable.serialize(js, serializer);
}

jsg::Ref<Socket> Socket::deserialize(jsg::Lock& js,
    rpc::SerializationTag tag,
    jsg::Deserializer& deserializer,
    const jsg::TypeHandler<jsg::Ref<Socket>>& socketHandler) {
  auto& handler = JSG_REQUIRE_NONNULL(deserializer.getExternalHandler(), DOMDataCloneError,
      "Socket can only be deserialized from RPC.");
  auto externalHandler = dynamic_cast<RpcDeserializerExternalHandler*>(&handler);
  JSG_REQUIRE(
      externalHandler != nullptr, DOMDataCloneError, "Socket can only be deserialized from RPC.");

  // Hydrated before the graph read; unwrapping reads the wrapper's CppHeap pointer only, so no JS
  // executes here (forbidden under the deserializer's no-JS scope).
  auto prebuilt = externalHandler->claimPrebuiltSocket();
  return KJ_ASSERT_NONNULL(socketHandler.tryUnwrap(js, prebuilt.getHandle(js)),
      "hydrated socket slot did not hold a Socket");
}

jsg::Ref<Socket> hydrateRpcSocket(jsg::Lock& js,
    IoContext& ioContext,
    rpc::JsValue::External::Reader socketExternal,
    rpc::JsValue::External::Reader readableExternal,
    rpc::JsValue::External::Reader writableExternal) {
  // The externals arrive in the order Socket::serialize() wrote them: (1) socket metadata,
  // (2) the readable stream, (3) the writable stream. The stream externals are consumed here
  // directly (rather than via ReadableStream/WritableStream::deserialize) so that we recover the
  // raw kj half-streams and can rebuild a real AsyncIoStream backing the Socket.

  // (1) Socket metadata.
  JSG_REQUIRE(socketExternal.isSocket(), DOMDataCloneError,
      "external table slot type doesn't match serialization tag");
  auto socketData = socketExternal.getSocket();
  auto remoteAddr = kj::str(socketData.getRemoteAddress());
  SecureTransportKind secureTransport = fromRpcSecureTransport(socketData.getSecureTransport());
  bool allowHalfOpen = socketData.getAllowHalfOpen();
  // An empty localAddress means the origin socket had none (the common case for outbound sockets).
  kj::Maybe<kj::String> localAddr;
  {
    auto localText = socketData.getLocalAddress();
    if (localText.size() > 0) {
      localAddr = kj::str(localText);
    }
  }
  kj::Maybe<SocketTlsInfo> tls;
  if (socketData.hasTls()) {
    tls = SocketTlsInfo::fromCapnp(socketData.getTls());
  }

  // (2) Readable side: recover the raw input stream from the pushed ByteStream (mirrors
  // the readable stream's own hydration).
  JSG_REQUIRE(readableExternal.isReadableStream(), DOMDataCloneError,
      "external table slot type doesn't match serialization tag");
  auto rs = readableExternal.getReadableStream();
  // Socket streams are always identity-encoded; newSystemMultiStream() assumes IDENTITY.
  KJ_REQUIRE(rs.getEncoding() == StreamEncoding::IDENTITY,
      "transferred socket readable must use identity encoding");
  kj::Own<kj::AsyncInputStream> input = ioContext.getExternalPusher()->unwrapStream(rs.getStream());

  // (3) Writable side: recover the raw output stream from the peer's ByteStream (mirrors
  // the writable stream's own hydration).
  JSG_REQUIRE(writableExternal.isWritableStream(), DOMDataCloneError,
      "external table slot type doesn't match serialization tag");
  auto ws = writableExternal.getWritableStream();
  KJ_REQUIRE(ws.getEncoding() == StreamEncoding::IDENTITY,
      "transferred socket writable must use identity encoding");
  kj::Own<capnp::ExplicitEndOutputStream> output =
      ioContext.getByteStreamFactory().capnpToKjExplicitEnd(ws.getByteStream());

  // Combine the two half-streams into a real AsyncIoStream (used for the connection stream, e.g. by
  // startTls/takeConnectionStream) and derive the readable/writable sources from it.
  kj::Own<kj::AsyncIoStream> asyncIoStream =
      kj::heap<TransferredSocketStream>(kj::mv(input), kj::mv(output));
  kj::Rc<kj::AsyncIoStream> refcountedConnection(kj::mv(asyncIoStream));
  auto sysStreams = newSystemMultiStream(refcountedConnection.addRef(), ioContext);
  // The underlying streams are bound to this IoContext (they disconnect when the RPC session's
  // JsRpcCustomEvent is canceled), so their pumpTo() must not be deferred past the context's
  // lifetime.
  sysStreams.readable = newNoDeferredProxyReadableStream(ioContext, kj::mv(sysStreams.readable));
  auto readable = JsReadableStream::create(js, ioContext, kj::mv(sysStreams.readable));

  // Preserve the origin socket's half-open semantics: when allowHalfOpen is false, the write side is
  // auto-closed once the read side reaches EOF. onEof() must be captured before `readable` is moved
  // into the Socket below; the resulting promise is handed to handleReadableEof() after allocation.
  kj::Maybe<jsg::Promise<void>> eofPromise;
  if (!allowHalfOpen) {
    eofPromise = readable.onEof(js);
  }

  auto closedPrPair = js.newPromiseAndResolver<void>();
  closedPrPair.promise.markAsHandled(js);
  auto openedPrPair = js.newPromiseAndResolver<SocketInfo>();
  openedPrPair.promise.markAsHandled(js);

  // No opened-gate on the writable: the connection is already established (opened resolves below),
  // and passing a gate is unnecessary here, so the high-water-mark and closure-waitable arguments
  // are left at their defaults.
  auto writable = JsWritableStream::create(js, ioContext, kj::mv(sysStreams.writable),
      ioContext.getMetrics().tryCreateWritableByteStreamObserver());

  // The connection is already established (the origin socket's `opened` was awaited before it could
  // be serialized), so resolve `opened` immediately with the transferred SocketInfo. resolve() only
  // schedules the settlement (handlers run later as microtasks), so it is safe under the deserialize
  // scope.
  openedPrPair.resolver.resolve(js,
      SocketInfo{
        .remoteAddress = kj::str(remoteAddr),
        .localAddress = localAddr.clone(),
        .tls = tls.clone(),
      });

  // Set up disconnection detection now. This part is pure kj and safe under the deserialize scope;
  // the JS wiring that resolves `closed` (wireClosedToDisconnect()) is attached in the deferred
  // microtask below, since it cannot run where JS execution is disallowed.
  auto [disconnected, watchForDisconnectTask] = watchForDisconnect(*refcountedConnection);

  // No real TLS starter exists for a transferred socket, so startTls is unsupported.
  auto tlsStarter = kj::heap<kj::TlsStarterCallback>();

  // default fetch port
  auto isDefaultFetchPort = socketData.getIsDefaultFetchPort();

  // Reconstruct the subset of SocketOptions that affects the transferred socket's runtime behavior.
  // Only allowHalfOpen is carried across transfer; getAllowHalfOpen() and the handleReadableEof()
  // asserts rely on this reflecting the origin socket's setting.
  SocketOptions options{.allowHalfOpen = allowHalfOpen};

  // Socket::serialize() rejects UDP sockets, so only TCP sockets ever reach here. The protocol is
  // hardcoded rather than carried across the wire, since the RPC schema has no field for it.
  auto socket = js.alloc<Socket>(js, ioContext, kj::mv(refcountedConnection), kj::str(remoteAddr),
      kj::mv(localAddr), kj::mv(tls), kj::mv(readable), kj::mv(writable), kj::mv(closedPrPair),
      kj::mv(watchForDisconnectTask), kj::mv(options), kj::mv(tlsStarter), secureTransport,
      SocketProtocol::TCP, kj::none /* domain */, isDefaultFetchPort, kj::mv(openedPrPair));

  // handleReadableEof() and wireClosedToDisconnect() both attach jsg `.then()` continuations,
  // which invoke V8 -- forbidden when this body runs as Socket::deserialize()'s in-place
  // fallback inside the deserialize scope (JS execution is disallowed there). Defer them to
  // microtasks that run once readValue() returns and JS is permitted again; wrapping and
  // enqueuing don't themselves invoke JS. (The jsg promise deferral primitives can't be used:
  // they construct a jsg promise synchronously, invoking V8 and aborting under the disallow
  // scope.) The hydration path runs with JS allowed and shares this body; the deferral is
  // equally correct there. The kj-side signals were already set up, so no event can be missed
  // while the microtasks pend.
  //
  // The bodies touch IoContext-bound state, but the isolate's microtask queue can in principle be
  // drained with no active IoContext, so both bail out early if there is no current context (the
  // socket is being torn down, so there is nothing to wire up). The wiring runs JS that can throw
  // with no user code on the stack, so each body is wrapped in JSG_TRY/JSG_CATCH and reports via
  // js.reportError() (matching the queueMicrotask() pattern in global-scope.c++).
  auto disconnectedOwn = ioContext.createObject<kj::Promise<bool>>(kj::mv(disconnected));
  js.v8Context()->GetMicrotaskQueue()->EnqueueMicrotask(js.v8Isolate,
      js.wrapSimpleFunction(js.v8Context(),
          JSG_VISITABLE_LAMBDA((self = socket.addRef(), disconnected = kj::mv(disconnectedOwn)),
              (self),
              (jsg::Lock & js, const v8::FunctionCallbackInfo<v8::Value>& args) mutable {
                if (!IoContext::hasCurrent()) return;
                JSG_TRY(js) {
                self.get()->wireClosedToDisconnect(js, kj::mv(*disconnected));
                }
                JSG_CATCH(exception) {
                js.reportError(jsg::JsValue(exception.getHandle(js)));
                }
              }),
          jsg::Once::YES));
  KJ_IF_SOME(p, eofPromise) {
    js.v8Context()->GetMicrotaskQueue()->EnqueueMicrotask(js.v8Isolate,
        js.wrapSimpleFunction(js.v8Context(),
            JSG_VISITABLE_LAMBDA((self = socket.addRef(), eof = kj::mv(p)), (self, eof),
                (jsg::Lock & js, const v8::FunctionCallbackInfo<v8::Value>& args) mutable {
                  if (!IoContext::hasCurrent()) return;
                  JSG_TRY(js) {
                  self.get()->handleReadableEof(js, kj::mv(eof));
                  }
                  JSG_CATCH(exception) {
                  js.reportError(jsg::JsValue(exception.getHandle(js)));
                  }
                }),
            jsg::Once::YES));
  }

  // `opened` was resolved synchronously above, so the transferred socket is immediately in the
  // OPENED state and can itself be re-serialized for a further RPC hop.
  socket.get()->openedState = Socket::OpenedState::OPENED;
  return socket;
}

jsg::Ref<Socket> SocketsModule::connect(
    jsg::Lock& js, AnySocketAddress address, jsg::Optional<SocketOptions> options) {
  return connectImpl(js, kj::none, kj::mv(address), kj::mv(options));
}

jsg::Optional<kj::StringPtr> SocketsModule::getCallerDnsOverride(
    jsg::Lock& js, kj::String hostname) {
  auto& ioContext = IoContext::current();
  return ioContext.getCurrentLock().getGlobalScope().getDnsOverride(hostname);
}

jsg::Optional<kj::StringPtr> SocketsModule::getConnectFailureCode(
    jsg::Lock& js, jsg::Ref<Socket> socket) {
  return socket->getConnectErrno();
}

namespace {
kj::Maybe<jsg::Ref<Socket>> tryUnwrapSocket(jsg::Lock& js, jsg::JsValue value) {
  KJ_IF_SOME(object, value.tryCast<jsg::JsObject>()) {
    return object.tryUnwrapAs<Socket>(js);
  }
  return kj::none;
}
}  // namespace

jsg::Optional<kj::StringPtr> SocketsModule::getReadFailureCode(jsg::Lock& js, jsg::JsValue socket) {
  KJ_IF_SOME(s, tryUnwrapSocket(js, socket)) {
    return s->getReadErrno();
  }
  return kj::none;
}

jsg::Optional<kj::StringPtr> SocketsModule::getWriteFailureCode(
    jsg::Lock& js, jsg::JsValue socket) {
  KJ_IF_SOME(s, tryUnwrapSocket(js, socket)) {
    return s->getWriteErrno();
  }
  return kj::none;
}

bool Socket::isOwnedByCurrentIoContext() {
  KJ_IF_SOME(data, connectionData) {
    return data.tryGet() != kj::none;
  }
  return false;
}

jsg::Promise<void> Socket::closeDatagramFlow(jsg::Lock& js) {
  KJ_IF_SOME(lifecycle, datagramLifecycle) {
    lifecycle->readCanceled.fulfill();
    if (!isOwnedByCurrentIoContext() && IoContext::hasCurrent()) {
      return IoContext::current().awaitIo(js, lifecycle->closed.addWaiter());
    }
  }
  return js.resolvedPromise();
}

bool SocketsModule::isOwnedByCurrentIoContext(jsg::Lock& js, jsg::JsValue socket) {
  KJ_IF_SOME(s, tryUnwrapSocket(js, socket)) {
    return s->isOwnedByCurrentIoContext();
  }
  return false;
}

jsg::Promise<void> SocketsModule::closeDatagramFlow(jsg::Lock& js, jsg::JsValue socket) {
  KJ_IF_SOME(s, tryUnwrapSocket(js, socket)) {
    return s->closeDatagramFlow(js);
  }
  return js.resolvedPromise();
}

kj::Array<SocketsModule::InboundListener> SocketsModule::getInboundListeners(jsg::Lock& js) {
  auto listeners = Worker::Api::current().getInboundListeners();
  return KJ_MAP(l, listeners) {
    return InboundListener{
      .protocol = kj::str(l.protocol),
      .address = kj::str(l.address),
      .port = l.port,
    };
  };
}

void Socket::detachStreams(jsg::Lock& js) {
  writable.detach(js);

  // Detaching leaves this socket's readable neutralized, which is all we want: nothing reads the
  // detached copy. Cancel it rather than just dropping it. Under the TypeScript streams
  // implementation the copy is a JavaScript object, and until it is garbage-collected its native
  // source would hold a reference to the connection, so the connection would stay open after its
  // new owner closes it. Canceling the source only abandons this socket's own reads; it does not
  // touch the connection.
  readable.detach(js, IgnoreDisturbed::YES).forceCancel(js, kj::none).markAsHandled(js);
}

kj::Own<kj::AsyncIoStream> Socket::takeConnectionStream(jsg::Lock& js) {
  // Set this so that if `close` is called after this, that no closure steps are taken and instead
  // the `close` is a no-op.
  isClosing = true;

  // We do not care if the socket was disturbed, we require the user to ensure the socket is not
  // being used.
  detachStreams(js);

  // Move the stream out of the socket, to ensure the stream is properly destroyed when the
  // caller is done with it.
  auto& dataConn = JSG_REQUIRE_NONNULL(
      connectionData, TypeError, "The socket connection is closed or was already taken.");
  auto& stream = JSG_REQUIRE_NONNULL(dataConn->connectionStream.tryGet<kj::Rc<kj::AsyncIoStream>>(),
      TypeError, "takeConnectionStream() is not supported for datagram sockets.");
  // Attach tlsStarter to the wrapper so it survives as long as the connection stream
  // and is destroyed before the stream itself.
  auto wrapper = stream.addRef().toOwn().attach(kj::mv(dataConn->tlsStarter));
  connectionData = kj::none;
  closedResolver.resolve(js);
  return wrapper;
}

// Implementation of the custom factory for creating WorkerInterface instances from a socket
class StreamOutgoingFactory final: public Fetcher::OutgoingFactory, public kj::Refcounted {
 public:
  StreamOutgoingFactory(kj::Own<kj::AsyncIoStream> stream,
      kj::EntropySource& entropySource,
      const kj::HttpHeaderTable& headerTable)
      : stream(kj::mv(stream)),
        httpClient(
            kj::newHttpClient(headerTable, *this->stream, {.entropySource = entropySource})) {}

  Result newSingleUseClient(
      kj::Maybe<kj::String> cfStr, MakeUserSpanParent makeUserSpanParent) override;

 private:
  kj::Own<kj::AsyncIoStream> stream;
  kj::Own<kj::HttpClient> httpClient;
  friend class StreamWorkerInterface;
};

// Definition of the StreamWorkerInterface class
class StreamWorkerInterface final: public WorkerInterface {
 public:
  StreamWorkerInterface(kj::Own<StreamOutgoingFactory> factory): factory(kj::mv(factory)) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    // Parse the URL to extract the path
    auto parsedUrl = KJ_REQUIRE_NONNULL(kj::Url::tryParse(url, kj::Url::Context::HTTP_PROXY_REQUEST,
                                            {.percentDecode = false, .allowEmpty = true}),
        "invalid url", url);

    // We need to convert the URL from proxy format (full URL in request line) to host format
    // (path in request line, hostname in Host header).
    auto newHeaders = headers.cloneShallow();
    newHeaders.setPtr(kj::HttpHeaderId::HOST, parsedUrl.host);
    auto noHostUrl = parsedUrl.toString(kj::Url::Context::HTTP_REQUEST);

    // Create a new HTTP service from the client
    auto service = kj::newHttpService(*factory->httpClient);

    // Forward the request to the service
    co_await service->request(method, noHostUrl, newHeaders, requestBody, response);
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    JSG_FAIL_REQUIRE(TypeError,
        "connect is not something that can be done on a fetcher converted from a socket");
  }

  kj::Promise<void> prewarm(kj::StringPtr url) override {
    KJ_UNIMPLEMENTED("prewarm() not supported on StreamWorkerInterface");
  }

  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    KJ_UNIMPLEMENTED("runScheduled() not supported on StreamWorkerInterface");
  }

  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    KJ_UNIMPLEMENTED("runAlarm() not supported on StreamWorkerInterface");
  }

  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override {
    KJ_UNIMPLEMENTED("abandonAlarm() not supported on StreamWorkerInterface");
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    return event->notSupported();
  }

 private:
  kj::Own<StreamOutgoingFactory> factory;
};

Fetcher::OutgoingFactory::Result StreamOutgoingFactory::newSingleUseClient(
    kj::Maybe<kj::String> cfStr, MakeUserSpanParent makeUserSpanParent) {
  // This factory creates no operation span.
  JSG_ASSERT(stream.get() != nullptr, Error,
      "Fetcher created from internalNewHttpClient can only be used once");
  // Create a WorkerInterface that wraps the stream, routing through getSubrequestNoChecks to apply
  // external memory adjustment for GC pressure.
  auto client = IoContext::current().getSubrequestNoChecks(
      [&](auto& tracing, auto& channelFactory) -> kj::Own<WorkerInterface> {
    makeUserSpanParent(tracing);
    return kj::heap<StreamWorkerInterface>(kj::addRef(*this));
  }, {.inHouse = false, .wrapMetrics = false}, CountSubrequest::YES);
  return {.client = kj::mv(client), .spanParents = kj::none};
}

jsg::Promise<ServiceStub> SocketsModule::internalNewHttpClient(
    jsg::Lock& js, jsg::Ref<Socket> socket) {

  // TODO(soon) check for nothing to read, this will require things using a promise so this function
  // must remain returning a jsg::Promise waiting on a TODO for releaseLock

  // Flush the writable stream before taking the connection stream to ensure all data is written
  // before the stream is detatched
  return socket->getWritable(js).flush(js).then(
      js, JSG_VISITABLE_LAMBDA((socket = kj::mv(socket)), (socket), (jsg::Lock & js) mutable {
        auto& ioctx = IoContext::current();

        // Create our custom factory that will create client instances from this socket
        kj::Own<Fetcher::OutgoingFactory> outgoingFactory = kj::refcounted<StreamOutgoingFactory>(
            socket->takeConnectionStream(js), ioctx.getEntropySource(), ioctx.getHeaderTable());

        // Create a service stub that uses our custom factory
        return newServiceStub(js,
            ServiceTarget(
                ioctx.addObject(kj::mv(outgoingFactory)), Fetcher::RequiresHostAndProtocol::YES));
      }));
}
}  // namespace workerd::api

namespace workerd {

namespace {

// Mirrors NeuterableIoStreamImpl (src/workerd/util/stream-utils.c++).
class NeuterableDatagramChannelImpl final: public NeuterableDatagramChannel {
 public:
  NeuterableDatagramChannelImpl(DatagramChannel& inner): inner(&inner) {}

  void close() override {
    KJ_IF_SOME(channel, inner.tryGet<DatagramChannel*>()) {
      channel->close();
    }
    neuter(JSG_KJ_EXCEPTION(DISCONNECTED, Error, "This socket has been closed."));
  }

  void neuter(kj::Exception reason) override {
    if (inner.is<DatagramChannel*>()) {
      inner = reason.clone();
      if (!canceler.isEmpty()) {
        canceler.cancel(kj::mv(reason));
      }
    }
  }

  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    return canceler.wrap(getChannel().receive());
  }

  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> datagram) override {
    return canceler.wrap(getChannel().send(datagram));
  }
  kj::Promise<void> end() override {
    return canceler.wrap(getChannel().end());
  }

 private:
  kj::OneOf<DatagramChannel*, kj::Exception> inner;
  kj::Canceler canceler;

  DatagramChannel& getChannel() {
    KJ_SWITCH_ONEOF(inner) {
      KJ_CASE_ONEOF(channel, DatagramChannel*) {
        return *channel;
      }
      KJ_CASE_ONEOF(exception, kj::Exception) {
        kj::throwException(exception.clone());
      }
    }
    KJ_UNREACHABLE;
  }
};

}  // namespace

kj::Rc<NeuterableDatagramChannel> newNeuterableDatagramChannel(DatagramChannel& inner) {
  return kj::rc<NeuterableDatagramChannelImpl>(inner);
}

}  // namespace workerd
