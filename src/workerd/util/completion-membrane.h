#pragma once

#include <capnp/membrane.h>
#include <kj/function.h>

namespace workerd {

// Wraps a capability returned by a redirected call in a detached policy sharing the membrane's
// rootPolicy(), so it still unwraps on round-trip without keeping a CompletionMembrane alive or
// being revoked by a RevokerMembrane.
class DetachedMembraneWrapper {
 public:
  enum class Direction { INBOUND, OUTBOUND };

  DetachedMembraneWrapper(kj::Own<capnp::MembranePolicy> policy, Direction direction)
      : policy(kj::mv(policy)),
        direction(direction) {}

  template <typename ClientType>
  ClientType wrap(ClientType cap) {
    return direction == Direction::INBOUND ? capnp::membrane(kj::mv(cap), policy->addRef())
                                           : capnp::reverseMembrane(kj::mv(cap), policy->addRef());
  }

 private:
  kj::Own<capnp::MembranePolicy> policy;
  Direction direction;
};

// Base MembranePolicy with optional per-method call redirection and a lazily allocated detached
// root policy.
class RedirectingMembranePolicy: public capnp::MembranePolicy {
 public:
  using CallRedirector = kj::Maybe<capnp::Capability::Client> (*)(uint64_t interfaceId,
      uint16_t methodId,
      capnp::Capability::Client target,
      kj::FunctionParam<DetachedMembraneWrapper()> detachResultWrapper);

  explicit RedirectingMembranePolicy(kj::Maybe<CallRedirector> redirector)
      : redirector(redirector) {}

  kj::Maybe<capnp::Capability::Client> inboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return maybeRedirect(
        interfaceId, methodId, kj::mv(target), DetachedMembraneWrapper::Direction::INBOUND);
  }

  kj::Maybe<capnp::Capability::Client> outboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return maybeRedirect(
        interfaceId, methodId, kj::mv(target), DetachedMembraneWrapper::Direction::OUTBOUND);
  }

  capnp::MembranePolicy& rootPolicy() override {
    KJ_IF_SOME(policy, detached) {
      return *policy;
    }
    return *this;
  }

 private:
  class DetachedPolicy final: public capnp::MembranePolicy, public kj::Refcounted {
   public:
    kj::Maybe<capnp::Capability::Client> inboundCall(
        uint64_t, uint16_t, capnp::Capability::Client) override {
      return kj::none;
    }
    kj::Maybe<capnp::Capability::Client> outboundCall(
        uint64_t, uint16_t, capnp::Capability::Client) override {
      return kj::none;
    }
    kj::Own<MembranePolicy> addRef() override {
      return kj::addRef(*this);
    }
  };

  kj::Maybe<capnp::Capability::Client> maybeRedirect(uint64_t interfaceId,
      uint16_t methodId,
      capnp::Capability::Client target,
      DetachedMembraneWrapper::Direction direction) {
    KJ_IF_SOME(redirect, redirector) {
      auto detach = [&]() {
        KJ_IF_SOME(policy, detached) {
          return DetachedMembraneWrapper(policy->addRef(), direction);
        }
        auto& policy = detached.emplace(kj::refcounted<DetachedPolicy>());
        return DetachedMembraneWrapper(policy->addRef(), direction);
      };
      return redirect(interfaceId, methodId, kj::mv(target), detach);
    }
    return kj::none;
  }

  kj::Maybe<CallRedirector> redirector;
  kj::Maybe<kj::Own<capnp::MembranePolicy>> detached;
};

// A membrane applied which detects when no capabilities are held any longer, at which point it
// fulfills a fulfiller.
//
// TODO(cleanup): This is generally useful, should it be part of capnp?
class CompletionMembrane final: public RedirectingMembranePolicy, public kj::Refcounted {
 public:
  CompletionMembrane(
      kj::Own<kj::PromiseFulfiller<void>> doneFulfiller, kj::Maybe<CallRedirector> redirector)
      : RedirectingMembranePolicy(redirector),
        doneFulfiller(kj::mv(doneFulfiller)) {}
  ~CompletionMembrane() noexcept(false) {
    doneFulfiller->fulfill();
  }

  kj::Own<MembranePolicy> addRef() override {
    return kj::addRef(*this);
  }

  void reject(kj::Exception&& e) {
    doneFulfiller->reject(kj::mv(e));
  }

 private:
  kj::Own<kj::PromiseFulfiller<void>> doneFulfiller;
};

// A membrane which revokes when some Promise is fulfilled.
//
// TODO(cleanup): This is generally useful, should it be part of capnp?
class RevokerMembrane final: public RedirectingMembranePolicy, public kj::Refcounted {
 public:
  RevokerMembrane(kj::Promise<void> promise, kj::Maybe<CallRedirector> redirector)
      : RedirectingMembranePolicy(redirector),
        promise(promise.fork()) {}

  // Keeps the revocation promise pending until the membrane and all capabilities crossing it are
  // gone.
  void retainRevoker(kj::Own<kj::PromiseFulfiller<void>> revoker) {
    this->revoker = kj::mv(revoker);
  }

  kj::Own<MembranePolicy> addRef() override {
    return kj::addRef(*this);
  }

  kj::Maybe<kj::Promise<void>> onRevoked() override {
    return promise.addBranch();
  }

 private:
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> revoker;
  kj::ForkedPromise<void> promise;
};

}  // namespace workerd
