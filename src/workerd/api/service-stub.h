// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>
#include <workerd/util/strong-bool.h>

#include <kj/one-of.h>

namespace workerd::api {

class DurableObject;
class DurableObjectId;
class Fetcher;
class JsRpcPromise;
class JsRpcProperty;
class ServiceTarget;
class ServiceTargetHolder;

// Whether a stub's virtual host ignores the socket options passed to `connect()` for it, rather
// than forwarding them to the stub. See Fetcher::mapVirtualHost() in http.h.
WD_STRONG_BOOL(IgnoreSocketOptions);

namespace servicestub {

// A service stub of any kind (service binding, connection-string binding, Durable Object stub,
// `ctx.exports` loopback stub), as C++ holds one and as C++ JSG signatures take and return one.
// Code that only needs where the stub sends requests uses this rather than the C++ class of the
// stub, so that it accepts stubs of every kind and keeps the stub alive while it uses the target.
//
// Every stub today is a C++ `api::Fetcher` (or a subclass). Each kind of stub may instead be
// implemented by another JSG resource, held here as another alternative of `impl`.
//
// The class is named after the type users know, and lives in a namespace of its own, so that
// JSG's conversion errors name the type as before ('Fetcher'). RTTI describes it as the C++
// Fetcher, so the generated TypeScript types do not change. Elsewhere, use the `ServiceStub`
// alias below. Debugger output, type names in logs and grep show this class and `api::Fetcher`,
// the C++ class of a plain stub, by the same name; the namespace tells them apart.
class Fetcher {
 public:
  using JsgRttiDelegate = jsg::Ref<api::Fetcher>;

  // Defined out of line, in service-stub.c++, because the C++ Fetcher is incomplete here.
  explicit Fetcher(jsg::Ref<api::Fetcher> stub);
  Fetcher(Fetcher&& other);
  Fetcher& operator=(Fetcher&& other);
  ~Fetcher() noexcept(false);
  KJ_DISALLOW_COPY(Fetcher);

  // `value` as a service stub, if it is one, as JSG converts an argument of this type.
  static kj::Maybe<Fetcher> tryUnwrap(jsg::Lock& js, jsg::JsValue value);

  // `object` as a service stub if it, or an object on its prototype chain, is one, as
  // `instanceof` tells.
  static kj::Maybe<Fetcher> tryUnwrapInstance(jsg::Lock& js, jsg::JsObject object);
  static bool isInstance(jsg::Lock& js, jsg::JsObject object);

  Fetcher addRef();

  // The JavaScript object.
  jsg::JsObject getHandle(jsg::Lock& js);

  // Where requests made through the stub go. Valid as long as this reference to the stub.
  ServiceTarget& getServiceTarget();

  // A JS RPC method of the stub, without the `fetcher_rpc` compatibility gate that the stub's
  // wildcard property applies, for bindings implemented over a service stub.
  kj::Maybe<jsg::Ref<JsRpcProperty>> getRpcMethodInternal(jsg::Lock& js, kj::String name);

  // Calls the JS RPC method `name` of the stub with `args`, as `stub[name](...args)` would, for
  // bindings implemented over a service stub: without a JavaScript property lookup, so that
  // nothing user code sets on the stub's prototype intercepts it, and, as getRpcMethodInternal(),
  // without the compatibility gate. An empty `args` is a call with no arguments.
  jsg::Ref<JsRpcPromise> callRpcMethodInternal(
      jsg::Lock& js, kj::ArrayPtr<const char> name, kj::ArrayPtr<v8::Local<v8::Value>> args);

  // Registers the stub's connection string override (if not already registered) and returns the
  // mapped `host:port`. Shared by ctx.mapVirtualHost() and the internal Hyperdrive binding.
  kj::String mapVirtualHost(jsg::Lock& js, uint16_t port, IgnoreSocketOptions ignoreSocketOptions);

  // A copy of the stub of the same kind for the snapshotClone() of an object that holds it, made
  // outside any isolate or IoContext. None if the stub does not transfer through a startup
  // snapshot as its own kind.
  kj::Maybe<Fetcher> cloneForSnapshot() const;

  // Writes the stub as the SERVICE_STUB it serializes as, for an object that holds it.
  void serialize(jsg::Lock& js, jsg::Serializer& serializer);

  static v8::Local<v8::Value> jsgWrap(auto& typeWrapper,
      jsg::Lock& js,
      v8::Local<v8::Context> context,
      kj::Maybe<v8::Local<v8::Object>> creator,
      Fetcher value) {
    KJ_SWITCH_ONEOF(value.impl) {
      KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
        return typeWrapper.wrap(js, context, creator, kj::mv(cpp));
      }
    }
    KJ_UNREACHABLE;
  }

  static kj::Maybe<Fetcher> jsgTryUnwrap(auto& typeWrapper,
      jsg::Lock& js,
      v8::Local<v8::Context> context,
      v8::Local<v8::Value> handle,
      kj::Maybe<v8::Local<v8::Object>> parentObject) {
    KJ_IF_SOME(cpp,
        typeWrapper.tryUnwrap(
            js, context, handle, static_cast<jsg::Ref<api::Fetcher>*>(nullptr), parentObject)) {
      return Fetcher(kj::mv(cpp));
    }
    return kj::none;
  }

  void visitForGc(jsg::GcVisitor& visitor);

  // Reports the reference to a heap snapshot as an edge from the holder to the stub.
  void trackField(jsg::MemoryTracker& tracker, kj::StringPtr edgeName) const;

 private:
  // The part of the stub that holds its ServiceTarget.
  ServiceTargetHolder& getHolder();

  kj::OneOf<jsg::Ref<api::Fetcher>> impl;
};

}  // namespace servicestub

using ServiceStub = servicestub::Fetcher;

// The kinds of service stub newServiceStub() makes besides a plain one, with what each adds to
// its target.
namespace stubkind {

// A connection-string binding (ExtendedFetcher), which has `host` and `port` properties.
struct Extended {
  uint16_t connectionStringOverridePort;
};

// A Durable Object stub, which has `id` and `name` properties.
struct DurableObject {
  jsg::Ref<DurableObjectId> id;
};

// A `ctx.exports` entry for a stateless entrypoint, which can be called to specialize it with
// props. Its target is always the numbered subrequest channel `channel`.
struct Loopback {
  uint channel;
};

}  // namespace stubkind

// The service stubs that C++ creates are made here, so that the class each kind is implemented by
// is chosen in one place. The exceptions:
// - Deserialization and snapshotClone() make the copy through the class of the stub being copied.
// - The Rust channel-interop FFI (channel-interop/ffi.c++) and the FFI of bindings implemented in
//   Rust (BindingChannel::newFetcher()) make plain stubs as the C++ Fetcher, which is the type Rust
//   holds them as.
// - Embedders make stubs of kinds of their own (subclasses of the C++ Fetcher) themselves.
ServiceStub newServiceStub(jsg::Lock& js, ServiceTarget target);
ServiceStub newServiceStub(jsg::Lock& js, ServiceTarget target, stubkind::Extended kind);
ServiceStub newServiceStub(jsg::Lock& js, stubkind::Loopback kind);

// Durable Object namespaces return their stubs as the JavaScript type DurableObject, so this kind
// is returned as its C++ class.
jsg::Ref<DurableObject> newServiceStub(
    jsg::Lock& js, ServiceTarget target, stubkind::DurableObject kind);

}  // namespace workerd::api
