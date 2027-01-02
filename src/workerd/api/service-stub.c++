// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "service-stub.h"

#include "actor.h"
#include "export-loopback.h"
#include "http.h"
#include "service-target.h"
#include "worker-rpc.h"

namespace workerd::api {

namespace servicestub {

Fetcher::Fetcher(jsg::Ref<api::Fetcher> stub): impl(kj::mv(stub)) {}
Fetcher::Fetcher(Fetcher&& other) = default;
Fetcher& Fetcher::operator=(Fetcher&& other) = default;
Fetcher::~Fetcher() noexcept(false) = default;

kj::Maybe<Fetcher> Fetcher::tryUnwrap(jsg::Lock& js, jsg::JsValue value) {
  // Fetcher is registered in EW_HTTP_ISOLATE_TYPES.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<api::Fetcher>>(),
      "Fetcher is missing from the isolate type list");
  KJ_IF_SOME(cpp, handler.tryUnwrap(js, value)) {
    return Fetcher(kj::mv(cpp));
  }
  return kj::none;
}

kj::Maybe<Fetcher> Fetcher::tryUnwrapInstance(jsg::Lock& js, jsg::JsObject object) {
  KJ_IF_SOME(cpp, object.tryUnwrapAs<api::Fetcher>(js)) {
    return Fetcher(kj::mv(cpp));
  }
  return kj::none;
}

bool Fetcher::isInstance(jsg::Lock& js, jsg::JsObject object) {
  return object.isInstanceOf<api::Fetcher>(js);
}

Fetcher Fetcher::addRef() {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      return Fetcher(cpp.addRef());
    }
  }
  KJ_UNREACHABLE;
}

jsg::JsObject Fetcher::getHandle(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<api::Fetcher>>(),
          "Fetcher is missing from the isolate type list");
      return jsg::JsObject(handler.wrap(js, cpp.addRef()).As<v8::Object>());
    }
  }
  KJ_UNREACHABLE;
}

ServiceTargetHolder& Fetcher::getHolder() {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      return *cpp;
    }
  }
  KJ_UNREACHABLE;
}

ServiceTarget& Fetcher::getServiceTarget() {
  return getHolder().getServiceTarget();
}

kj::Maybe<jsg::Ref<JsRpcProperty>> Fetcher::getRpcMethodInternal(jsg::Lock& js, kj::String name) {
  // Do not return a method for `then`, otherwise JavaScript decides this is a thenable, i.e. a
  // custom Promise, which will mean a Promise that resolves to this object will attempt to chain
  // with it, which is not what you want!
  if (name == "then"_kj) return kj::none;

  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      return js.alloc<JsRpcProperty>(
          js.alloc<ServiceStubRpcProvider>(cpp.addRef(), getHolder().addServiceTargetHolderPtr()),
          kj::mv(name));
    }
  }
  KJ_UNREACHABLE;
}

jsg::Ref<JsRpcPromise> Fetcher::callRpcMethodInternal(
    jsg::Lock& js, kj::ArrayPtr<const char> name, kj::ArrayPtr<v8::Local<v8::Value>> args) {
  auto method = JSG_REQUIRE_NONNULL(
      getRpcMethodInternal(js, kj::str(name)), Error, "missing ", name, " method");
  return method->callInternal(js, args);
}

kj::String Fetcher::mapVirtualHost(
    jsg::Lock& js, uint16_t port, IgnoreSocketOptions ignoreSocketOptions) {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      return cpp->mapVirtualHost(js, port, ignoreSocketOptions);
    }
  }
  KJ_UNREACHABLE;
}

kj::Maybe<Fetcher> Fetcher::cloneForSnapshot() const {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      KJ_IF_SOME(copy, cpp->cloneForSnapshot()) {
        return Fetcher(kj::mv(copy));
      }
      return kj::none;
    }
  }
  KJ_UNREACHABLE;
}

void Fetcher::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      cpp->serialize(js, serializer);
      return;
    }
  }
  KJ_UNREACHABLE;
}

void Fetcher::visitForGc(jsg::GcVisitor& visitor) {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      visitor.visit(cpp);
    }
  }
}

void Fetcher::trackField(jsg::MemoryTracker& tracker, kj::StringPtr edgeName) const {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::Fetcher>) {
      tracker.trackField(edgeName, cpp);
    }
  }
}

}  // namespace servicestub

ServiceStub newServiceStub(jsg::Lock& js, ServiceTarget target) {
  return ServiceStub(js.alloc<Fetcher>(kj::mv(target)));
}

ServiceStub newServiceStub(jsg::Lock& js, ServiceTarget target, stubkind::Extended kind) {
  return ServiceStub(js.alloc<ExtendedFetcher>(kj::mv(target), kind.connectionStringOverridePort));
}

ServiceStub newServiceStub(jsg::Lock& js, stubkind::Loopback kind) {
  return ServiceStub(js.alloc<LoopbackServiceStub>(kind.channel));
}

jsg::Ref<DurableObject> newServiceStub(
    jsg::Lock& js, ServiceTarget target, stubkind::DurableObject kind) {
  return js.alloc<DurableObject>(kj::mv(kind.id), kj::mv(target));
}

}  // namespace workerd::api
