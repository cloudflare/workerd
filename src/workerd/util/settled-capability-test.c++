// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "settled-capability.h"

#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/test.h>

namespace workerd {
namespace {

// Records the method ID of every call it receives.
class RecordingServer final: public capnp::Capability::Server {
 public:
  explicit RecordingServer(kj::Vector<uint16_t>& calls): calls(calls) {}

  DispatchCallResult dispatchCall(uint64_t interfaceId,
      uint16_t methodId,
      capnp::CallContext<capnp::AnyPointer, capnp::AnyPointer> context) override {
    calls.add(methodId);
    return {.promise = kj::READY_NOW, .isStreaming = false, .allowCancellation = true};
  }

 private:
  kj::Vector<uint16_t>& calls;
};

constexpr uint64_t TEST_INTERFACE_ID = 0x8f6ad2c1e7b3a495ull;

// A vat that exports `bootstrap`, and the capability another vat gets by asking for it.
struct ExportedCapability {
  explicit ExportedCapability(capnp::Capability::Client bootstrap)
      : pipe(kj::newTwoWayPipe()),
        server(kj::mv(bootstrap)),
        serverTask(server.accept(*pipe.ends[0])),
        client(*pipe.ends[1]),
        imported(client.bootstrap()) {}

  // Whether the importing vat has been told that the capability is a promise.
  bool importedAsPromise() {
    auto hook = capnp::ClientHook::from(kj::cp(imported));
    for (;;) {
      KJ_IF_SOME(resolved, hook->getResolved()) {
        hook = resolved.addRef();
      } else {
        break;
      }
    }
    return hook->whenMoreResolved() != kj::none;
  }

  kj::Promise<void> call(uint16_t methodId) {
    return imported.typelessRequest(TEST_INTERFACE_ID, methodId, kj::none, {}).sendIgnoringResult();
  }

  kj::TwoWayPipe pipe;
  capnp::TwoPartyServer server;
  kj::Promise<void> serverTask;
  capnp::TwoPartyClient client;
  capnp::Capability::Client imported;
};

KJ_TEST("a promise capability is exported as a promise") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto paf = kj::newPromiseAndFulfiller<capnp::Capability::Client>();
  ExportedCapability exported(kj::mv(paf.promise));
  waitScope.poll();

  KJ_EXPECT(exported.importedAsPromise());
}

KJ_TEST("settledCapability() exports a promise capability as a settled one") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto paf = kj::newPromiseAndFulfiller<capnp::Capability::Client>();
  ExportedCapability exported(settledCapability(capnp::Capability::Client(kj::mv(paf.promise))));
  waitScope.poll();

  KJ_EXPECT(!exported.importedAsPromise());
}

KJ_TEST("settledCapability() delivers calls in order once the promise settles") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  kj::Vector<uint16_t> calls;
  auto paf = kj::newPromiseAndFulfiller<capnp::Capability::Client>();
  ExportedCapability exported(settledCapability(capnp::Capability::Client(kj::mv(paf.promise))));

  auto first = exported.call(1);
  auto second = exported.call(2);
  waitScope.poll();
  KJ_EXPECT(calls.size() == 0);

  paf.fulfiller->fulfill(kj::heap<RecordingServer>(calls));
  auto third = exported.call(3);
  first.wait(waitScope);
  second.wait(waitScope);
  third.wait(waitScope);

  KJ_ASSERT(calls.size() == 3);
  KJ_EXPECT(calls[0] == 1);
  KJ_EXPECT(calls[1] == 2);
  KJ_EXPECT(calls[2] == 3);
  KJ_EXPECT(!exported.importedAsPromise());
}

KJ_TEST("settledCapability() fails calls with the exception its promise was rejected with") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto paf = kj::newPromiseAndFulfiller<capnp::Capability::Client>();
  ExportedCapability exported(settledCapability(capnp::Capability::Client(kj::mv(paf.promise))));

  auto before = exported.call(1);
  paf.fulfiller->reject(KJ_EXCEPTION(FAILED, "the session did not start"));
  auto after = exported.call(2);

  KJ_EXPECT_THROW_MESSAGE("the session did not start", before.wait(waitScope));
  KJ_EXPECT_THROW_MESSAGE("the session did not start", after.wait(waitScope));
}

}  // namespace
}  // namespace workerd
