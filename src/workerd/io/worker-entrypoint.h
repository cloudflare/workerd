// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/access-info.h>
#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/worker.h>
#include <workerd/util/strong-bool.h>

namespace workerd {

class IoChannelFactory;
class LimitEnforcer;
class RequestObserver;
class ThreadContext;
class WorkerInterface;
class BaseTracer;

WD_STRONG_BOOL(IsDynamicDispatch);

namespace tracing {
class InvocationSpanContext;
};

// Create and return a wrapper around a Worker that handles receiving a new event
// from the outside. In particular,
// this handles:
// - Creating a IoContext and making it current.
// - Executing the worker under lock.
// - Catching exceptions and converting them to HTTP error responses.
//   - Or, falling back to proxying if passThroughOnException() was used.
// - Finish waitUntil() tasks.
kj::Own<WorkerInterface> newWorkerEntrypoint(ThreadContext& threadContext,
    kj::Own<const Worker> worker,
    kj::Maybe<kj::String> entrypointName,
    Frankenvalue props,
    kj::Maybe<kj::Own<Worker::Actor>> actor,
    kj::Own<LimitEnforcer> limitEnforcer,
    kj::Own<void> ioContextDependency,
    kj::Rc<IoChannelFactory> ioChannelFactory,
    kj::Own<RequestObserver> metrics,
    kj::TaskSet& waitUntilTasks,
    bool tunnelExceptions,
    kj::Maybe<kj::Rc<BaseTracer>> workerTracer,
    kj::Maybe<kj::String> cfBlobJson,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    // The trigger invocation span may be propagated from other request. If it is provided,
    // the implication is that this worker entrypoint is being created as a subrequest or
    // subtask of another request. If it is kj::none, then this invocation is a top-level
    // invocation.
    kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan = kj::none,
    IsDynamicDispatch isDynamicDispatch = IsDynamicDispatch::NO,
    // Per-request Cloudflare Access info. Supplied by the embedding application; standalone
    // workerd passes kj::none, which causes `ctx.access` to be `undefined` in JS.
    kj::Maybe<kj::Own<AccessInfo>> accessInfo = kj::none,
    kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory = kj::none,
    // `Persistent::YES` if this request was started on a channel reconstructed from a stored
    // ("persistent") stub. The entrypoint re-verifies that the target worker still has the
    // `allow_irrevocable_stub_storage` compat flag enabled and rejects the request otherwise.
    Persistent fromPersistentStub = Persistent::NO,
    // Address of the client as IP:port on whose behalf this event is being delivered.
    kj::Maybe<kj::String> clientAddress = kj::none,
    // TLS metadata associated with the incoming socket, if the transport reported TLS.
    kj::Maybe<SocketTlsInfo> clientTls = kj::none);

}  // namespace workerd
