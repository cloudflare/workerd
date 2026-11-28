// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests what JsRpcSessionCustomEvent::receiveRpc() returns `topLevel` as, a promise or a settled
// capability, with and without the autogate jsrpc-settled-top-level.

#include "worker-rpc.h"

#include <workerd/io/frankenvalue.h>
#include <workerd/io/worker-interface.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/autogate.h>
#include <workerd/util/strong-bool.h>

#include <capnp/compat/byte-stream.h>
#include <capnp/compat/http-over-capnp.h>
#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/test.h>

namespace workerd::api {

WD_STRONG_BOOL(SettledTopLevel);

namespace {

// Turns jsrpc-settled-top-level on or off until the returned object is destroyed, whatever the
// test variant.
auto setSettledTopLevel(SettledTopLevel enabled) {
  if (enabled) {
    util::Autogate::initAutogateNamesForTest(
        {"jsrpc-settled-top-level"_kj}, util::IgnoreAllAutogatesEnv::YES);
  } else {
    util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  }
  return kj::defer([]() { util::Autogate::deinitAutogate(); });
}

// Receives each session with receiveRpc(), on the worker that `newWorker` returns.
class Receiver final: public rpc::EventDispatcher::Server {
 public:
  explicit Receiver(kj::Function<kj::Own<WorkerInterface>()> newWorker)
      : newWorker(kj::mv(newWorker)) {}

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    return JsRpcSessionCustomEvent::receiveRpc(context, newWorker());
  }

 private:
  kj::Function<kj::Own<WorkerInterface>()> newWorker;
};

// A peer whose jsRpcSession() never returns.
class SilentPeer final: public rpc::EventDispatcher::Server {
 public:
  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    return kj::NEVER_DONE;
  }
};

// A `Receiver` reached over a connection.
struct ReceiverConnection {
  explicit ReceiverConnection(kj::Function<kj::Own<WorkerInterface>()> newWorker)
      : server(kj::heap<Receiver>(kj::mv(newWorker))),
        serverTask(server.accept(*pipe.ends[0]).eagerlyEvaluate(nullptr)),
        client(*pipe.ends[1]),
        receiver(client.bootstrap().castAs<rpc::EventDispatcher>()) {}

  // Starts a session and returns whether the caller was sent `topLevel` as a promise.
  bool startSessionWithPromise(kj::WaitScope& waitScope) {
    auto response = receiver.jsRpcSessionRequest().send().wait(waitScope);
    auto topLevel = capnp::ClientHook::from(response.getTopLevel());
    return topLevel->whenMoreResolved() != kj::none;
  }

  kj::TwoWayPipe pipe = kj::newTwoWayPipe();
  capnp::TwoPartyServer server;
  kj::Promise<void> serverTask;
  capnp::TwoPartyClient client;
  rpc::EventDispatcher::Client receiver;
};

kj::Own<WorkerInterface> newWorkerThatNeverStarts() {
  return newPromisedWorkerInterface(kj::Promise<kj::Own<WorkerInterface>>(kj::NEVER_DONE));
}

KJ_TEST("the capability of a session that has not started is returned as a promise") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto gate = setSettledTopLevel(SettledTopLevel::NO);
  ReceiverConnection connection(newWorkerThatNeverStarts);

  KJ_EXPECT(connection.startSessionWithPromise(waitScope));
}

KJ_TEST("jsrpc-settled-top-level returns the capability of a session that has not started as "
        "settled") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto gate = setSettledTopLevel(SettledTopLevel::YES);
  ReceiverConnection connection(newWorkerThatNeverStarts);

  KJ_EXPECT(!connection.startSessionWithPromise(waitScope));
}

// What a `Receiver` needs to forward its sessions to a peer.
struct Forwarding {
  kj::Own<WorkerInterface> newWorker() {
    return kj::heap<RpcWorkerInterface>(
        httpOverCapnpFactory, byteStreamFactory, getUnsupportedFrankenvalueHandler(), peer);
  }

  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory{byteStreamFactory,
    capnp::HttpOverCapnpFactory::HeaderIdBundle(headerTableBuilder),
    capnp::HttpOverCapnpFactory::LEVEL_2};
  kj::Own<kj::HttpHeaderTable> headerTable = headerTableBuilder.build();
  rpc::EventDispatcher::Client peer = kj::heap<SilentPeer>();
};

KJ_TEST("the capability of a session forwarded to an RPC peer is returned as a promise") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto gate = setSettledTopLevel(SettledTopLevel::NO);
  Forwarding forwarding;
  ReceiverConnection connection([&]() { return forwarding.newWorker(); });

  // The forwarded capability is pipelined on the peer's jsRpcSession(), which has not returned.
  KJ_EXPECT(connection.startSessionWithPromise(waitScope));
}

KJ_TEST("jsrpc-settled-top-level returns the capability of a session forwarded to an RPC peer as "
        "settled") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto gate = setSettledTopLevel(SettledTopLevel::YES);
  Forwarding forwarding;
  ReceiverConnection connection([&]() { return forwarding.newWorker(); });

  KJ_EXPECT(!connection.startSessionWithPromise(waitScope));
}

KJ_TEST("the capability of a session whose event has started is returned as settled") {
  TestFixture fixture;
  auto gate = setSettledTopLevel(SettledTopLevel::NO);
  ReceiverConnection connection([&]() { return fixture.makeWorkerEntrypoint(); });

  // The worker ran the event before receiveRpc() took the capability, so it is the one that the
  // event serves, and there is no promise for the autogate to hide.
  KJ_EXPECT(!connection.startSessionWithPromise(fixture.getWaitScope()));
}

}  // namespace
}  // namespace workerd::api
