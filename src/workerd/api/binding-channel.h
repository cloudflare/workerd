// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/service-stub.h>
#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/io-own.h>
#include <workerd/jsg/jsg.h>

#include <kj/compat/http.h>
#include <kj/one-of.h>

namespace workerd {
class IoContext;
class TraceContext;
}  // namespace workerd

namespace workerd::api {

// The channel a binding implemented by the runtime, such as KV or R2, sends its requests on: a
// numbered subrequest channel from the worker's configuration, or a live channel when the binding
// is carried as a capability (e.g. in ctx.props). Requests on either are in-house.
class BindingChannel {
 public:
  explicit BindingChannel(uint channel): channel(channel) {}
  explicit BindingChannel(IoOwn<IoChannelFactory::SubrequestChannel> channel)
      : channel(kj::mv(channel)) {}

  KJ_DISALLOW_COPY(BindingChannel);
  BindingChannel(BindingChannel&&) = default;
  BindingChannel& operator=(BindingChannel&&) = default;

  // The channel a Frankenvalue capability carries: a live channel when decoding dynamic ctx.props,
  // which joins the current IoContext, or a numbered one when decoding a dynamic isolate's env.
  // kj::none for any other capability.
  static kj::Maybe<BindingChannel> tryFromCap(Frankenvalue::CapTableEntry& cap);

  // An HTTP client for one request on the channel, attributed to `traceContext`.
  kj::Own<kj::HttpClient> getHttpClient(IoContext& context, TraceContext& traceContext) const;

  // A service stub on the channel, for calling the service's RPC methods.
  ServiceStub newServiceStub(jsg::Lock& js) const;

  // A service stub on the channel as the C++ Fetcher, the type Rust holds service stubs as, for
  // the FFI of a binding implemented in Rust (see newServiceStub() in service-stub.h).
  jsg::Ref<Fetcher> newFetcher(jsg::Lock& js) const;

  // The channel's number, when it is a numbered channel. A live channel belongs to one IoContext,
  // so only a numbered channel can transfer through a startup snapshot.
  kj::Maybe<uint> tryGetNumber() const;

 private:
  // Mutable because a live channel's IoOwn is dereferenced only as non-const, though using the
  // channel does not change which channel this is.
  mutable kj::OneOf<uint, IoOwn<IoChannelFactory::SubrequestChannel>> channel;

  // The in-house target of a stub on the channel.
  ServiceTarget newServiceTarget() const;
};

}  // namespace workerd::api
