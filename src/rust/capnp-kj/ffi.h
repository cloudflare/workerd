// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The C++ half of the capnp-kj bridge: KJ's RPC system as capnp-rust's capability hooks see it.
// See ffi.rs. This header declares what cxx's bridge needs, the opaque types and the functions
// Rust calls, what C++ code that hands capabilities to Rust uses, clientToRust() and
// clientFromRust(), and what it serves a Rust server with, RevocableRustServer; the bridge's
// implementation is in ffi.c++.

#include <rust/cxx.h>

#include <capnp/any.h>
#include <capnp/capability.h>
#include <capnp/message.h>
#include <kj/async.h>
#include <kj/debug.h>
#include <kj/memory.h>
#include <kj/refcount.h>

namespace workerd::rust::capnp_kj {

// Rust types, defined in the generated bridge header (which includes this file).
struct RustMessage;
struct RustServer;
struct SentCall;

// A standalone message with its own capability table, copied from part of another message. Rust
// reads its segments in place and takes a reference to each of its capabilities.
class CxxMessage {
 public:
  // Copies `root`, in one allocation that holds both the message and its first segment, sized to
  // fit the copy.
  static kj::Own<CxxMessage> copy(capnp::AnyPointer::Reader root);

  KJ_DISALLOW_COPY_AND_MOVE(CxxMessage);

  kj::ArrayPtr<const capnp::word> getSegment() const {
    return segment;
  }
  size_t getCapCount() const {
    return caps.getTable().size();
  }
  // Returns a new reference to capability `index`.
  kj::Maybe<kj::Rc<capnp::ClientHook>> getCap(size_t index);

 private:
  class Disposer;

  // `segment` is zeroed, exactly the size of the copy, and outlives the message.
  CxxMessage(capnp::AnyPointer::Reader root, kj::ArrayPtr<capnp::word> segment);

  // A copy of a known size fits one segment exactly, as in capnp's copyToUnchecked(), which
  // FlatMessageBuilder exists for. Unlike MallocMessageBuilder given a first segment, it doesn't
  // zero the segment again when destroyed, just before the segment is freed.
  capnp::FlatMessageBuilder builder;
  mutable capnp::BuilderCapabilityTable caps;
  kj::ArrayPtr<const capnp::word> segment;
};

// A call sent from Rust: its response, copied for Rust to read.
struct CxxCall {
  kj::Promise<kj::Own<CxxMessage>> response;
};

// A pending resolution of a capability, from `ClientHook::whenMoreResolved()`.
struct CxxResolve {
  kj::Promise<kj::Rc<capnp::ClientHook>> resolved;
};

size_t client_ptr(const capnp::ClientHook& hook);
kj::Maybe<kj::Rc<capnp::ClientHook>> client_get_resolved(const capnp::ClientHook& hook);
kj::Maybe<kj::Own<CxxResolve>> client_when_more_resolved(const capnp::ClientHook& hook);
kj::Promise<kj::Rc<capnp::ClientHook>> resolve_wait(kj::Own<CxxResolve> resolve);
kj::Promise<void> client_when_resolved(kj::Rc<capnp::ClientHook> hook);
kj::Rc<capnp::ClientHook> new_broken_cap(kj::Exception exception);

SentCall client_send(const capnp::ClientHook& hook,
    uint64_t interfaceId,
    uint16_t methodId,
    const RustMessage& params);
kj::Promise<void> client_send_streaming(kj::Rc<capnp::ClientHook> hook,
    uint64_t interfaceId,
    uint16_t methodId,
    ::rust::Box<RustMessage> params);

kj::Promise<kj::Own<CxxMessage>> call_response(kj::Own<CxxCall> call);

kj::Rc<capnp::ClientHook> pipeline_get_cap(
    const capnp::PipelineHook& pipeline, ::rust::Slice<const uint16_t> pointerIndices);

::rust::Slice<const uint8_t> message_segment(const CxxMessage& message);
size_t message_cap_count(const CxxMessage& message);
kj::Maybe<kj::Rc<capnp::ClientHook>> message_get_cap(CxxMessage& message, size_t index);

// A Rust server as a capnp server, which capnp_kj::new_server() hands to C++. To serve it under
// revocation, use RevocableRustServer below.
class CapabilityServer: public capnp::Capability::Server {
 public:
  // The id of the interface the Rust server serves: `C` of capnp_kj::new_server().
  uint64_t getInterfaceId() const {
    return interfaceId;
  }

 protected:
  explicit CapabilityServer(uint64_t interfaceId): interfaceId(interfaceId) {}

 private:
  uint64_t interfaceId;
};

kj::Own<CapabilityServer> new_rust_server(::rust::Box<RustServer> server, uint64_t interfaceId);
kj::Rc<capnp::ClientHook> server_into_client(kj::Own<CapabilityServer> server);
void context_set_results(const capnp::CallContextHook& context, const RustMessage& results);

// Typed conveniences for C++ code that hands capabilities to Rust or takes them back.

template <typename Client>
kj::Rc<capnp::ClientHook> clientToRust(Client client) {
  return capnp::ClientHook::from(kj::mv(client));
}

template <typename Interface>
Interface::Client clientFromRust(kj::Rc<capnp::ClientHook> hook) {
  return typename Interface::Client(kj::mv(hook));
}

// An interface whose servers RevocableRustServer can check: one that is not generic, nor nested in a
// generic type. A Rust server records only its interface's id, which every brand of a generic
// interface shares, so RevocableRustServer<Foo<B>> would accept a server made for Foo<A>.
// capnpc-c++ declares `specificBrand` in the `_capnpPrivate` of generic types only.
template <typename T>
concept NonGenericInterface = requires { typename T::_capnpPrivate::IsInterface; } &&
    !requires { T::_capnpPrivate::specificBrand; };

// Serves a Rust server of interface `T` through a `capnp::RevocableServer`, as C++ serves its own
// servers when their clients may outlive them: revoking it, or destroying it, fails the server's
// new and in-flight calls at once, dropping the server's futures, with RevocableServer's FAILED
// exception or the one passed to revoke().
//
// It takes care of what serving a Rust server through a RevocableServer by hand gets wrong:
// - `capnp::RevocableServer<T>` takes a `T::Server`, which a Rust server is not, so it has to be a
//   `capnp::RevocableServer<capnp::Capability>`, whose untyped client is cast to `T`. A cast to an
//   interface the server doesn't serve compiles, and fails only at the first call: the dispatch
//   capnpc-rust generates serves the server's own interface and its superclasses, and answers any
//   other with UNIMPLEMENTED. The constructor checks the interface instead, so a mismatch throws
//   when the server is handed over. The check requires `T` to be exactly the interface the Rust
//   server was made for, so it refuses one of that interface's superclasses, which the server
//   would serve; take a `RevocableRustServer` of the exact interface, and cast its typed client to
//   the superclass. `T` can't be generic (see NonGenericInterface), since the check can't tell
//   one brand from another.
// - The RevocableServer only borrows the server, so it has to be destroyed first; destroying the
//   server first would leave clients calling a destroyed server.
//
// It can be neither copied nor moved: a move would replace or free the server while the
// RevocableServer still points at it. Hold it where it is constructed, or behind `kj::heap()` or
// `kj::Maybe::emplace()`.
template <NonGenericInterface T>
class RevocableRustServer {
 public:
  // `server` must not be null.
  explicit RevocableRustServer(kj::Own<CapabilityServer> serverParam)
      : server(checked(kj::mv(serverParam))),
        revocable(*server) {}
  KJ_DISALLOW_COPY_AND_MOVE(RevocableRustServer);

  T::Client getClient() {
    return revocable.getClient().template castAs<T>();
  }

  void revoke() {
    revocable.revoke();
  }
  void revoke(kj::Exception&& reason) {
    revocable.revoke(kj::mv(reason));
  }

 private:
  // Declared before `revocable`, so that it is destroyed after it: ~RevocableServer() revokes the
  // clients that remain, after which no call can reach the server.
  kj::Own<CapabilityServer> server;
  capnp::RevocableServer<capnp::Capability> revocable;

  static kj::Own<CapabilityServer> checked(kj::Own<CapabilityServer> server) {
    KJ_REQUIRE(server.get() != nullptr, "capnp-kj: RevocableRustServer needs a server");
    // What `capnp::typeId<T>()` returns, without including capnp/generated-header-support.h in
    // every file that includes this one.
    constexpr uint64_t interfaceId = T::_capnpPrivate::typeId;
    KJ_REQUIRE(server->getInterfaceId() == interfaceId,
        "capnp-kj: the Rust server serves another interface", server->getInterfaceId(),
        interfaceId);
    return server;
  }
};

}  // namespace workerd::rust::capnp_kj
