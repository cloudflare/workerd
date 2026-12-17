// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "binding-channel.h"

#include <workerd/api/http.h>
#include <workerd/api/service-target.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>

namespace workerd::api {

kj::Maybe<BindingChannel> BindingChannel::tryFromCap(Frankenvalue::CapTableEntry& cap) {
  KJ_IF_SOME(channel, kj::tryDowncast<IoChannelFactory::SubrequestChannel>(cap)) {
    return BindingChannel(IoContext::current().addObject(channel.addRef()));
  } else KJ_IF_SOME(channel, kj::tryDowncast<IoChannelCapTableEntry>(cap)) {
    return BindingChannel(channel.getChannelNumber(IoChannelCapTableEntry::Type::SUBREQUEST));
  }
  return kj::none;
}

kj::Own<kj::HttpClient> BindingChannel::getHttpClient(
    IoContext& context, TraceContext& traceContext) const {
  KJ_SWITCH_ONEOF(channel) {
    KJ_CASE_ONEOF(number, uint) {
      return context.getHttpClient(number, true, kj::none, traceContext);
    }
    KJ_CASE_ONEOF(live, IoOwn<IoChannelFactory::SubrequestChannel>) {
      auto worker = context.getSubrequest(
          [&](TraceContext& tracing, IoChannelFactory&) {
        return live->startRequest({
          .cfBlobJson = kj::none,
          .parentSpan = tracing.getInternalSpanParent(),
          .userSpanParent = tracing.getUserSpanParent(),
        });
      },
          {
            .inHouse = true,
            .wrapMetrics = false,
            .existingTraceContext = traceContext,
          });
      return asHttpClient(kj::mv(worker));
    }
  }
  KJ_UNREACHABLE;
}

ServiceStub BindingChannel::newServiceStub(jsg::Lock& js) const {
  return api::newServiceStub(js, newServiceTarget());
}

jsg::Ref<Fetcher> BindingChannel::newFetcher(jsg::Lock& js) const {
  return js.alloc<Fetcher>(newServiceTarget());
}

ServiceTarget BindingChannel::newServiceTarget() const {
  KJ_SWITCH_ONEOF(channel) {
    KJ_CASE_ONEOF(number, uint) {
      return ServiceTarget(number, ServiceTarget::RequiresHostAndProtocol::NO, InHouse::YES);
    }
    KJ_CASE_ONEOF(live, IoOwn<IoChannelFactory::SubrequestChannel>) {
      return ServiceTarget(IoContext::current().addObject(live->addRef()),
          ServiceTarget::RequiresHostAndProtocol::NO, InHouse::YES);
    }
  }
  KJ_UNREACHABLE;
}

kj::Maybe<uint> BindingChannel::tryGetNumber() const {
  KJ_IF_SOME(number, channel.tryGet<uint>()) {
    return number;
  }
  return kj::none;
}

}  // namespace workerd::api
