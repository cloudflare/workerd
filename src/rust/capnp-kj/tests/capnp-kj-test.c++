// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Calls between C++ and Rust over capnp-kj, in both directions, on one KJ event loop.

#include <workerd/rust/capnp-kj/ffi.h>
#include <workerd/rust/capnp-kj/tests/ffi.rs.h>
#include <workerd/util/strong-bool.h>

#include <kj-rs/kj-rs.h>
#include <rust/capnp-kj/tests/test.capnp.h>

#include <capnp/capability.h>
#include <capnp/membrane.h>
#include <capnp/message.h>
#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/async.h>
#include <kj/test.h>

namespace workerd::rust::capnp_kj::test {

// Whether a test server's calls may be canceled. Outside the anonymous namespace, where the
// macro's unused stringifier would fail -Wunused-function.
WD_STRONG_BOOL(Cancelable);

namespace {

using capnp_kj::clientFromRust;
using capnp_kj::clientToRust;

// A C++ TestEcho server, the counterpart of EchoServer in lib.rs.
class CxxEcho final: public TestEcho::Server {
 public:
  CxxEcho(kj::String prefix, kj::uint& hangStarts, kj::uint& hangDrops)
      : prefix(kj::mv(prefix)),
        hangStarts(hangStarts),
        hangDrops(hangDrops) {}

  kj::Promise<void> echo(EchoContext context) override {
    context.getResults().setText(kj::str(prefix, context.getParams().getText()));
    return kj::READY_NOW;
  }

  kj::Promise<void> fail(FailContext context) override {
    auto description = context.getParams().getDescription();
    kj::Exception exception(kj::Exception::Type::FAILED, __FILE__, __LINE__, kj::str(description));
    exception.setDetail(TEST_DETAIL_ID, kj::heapArray(description.asBytes()));
    return kj::mv(exception);
  }

  kj::Promise<void> child(ChildContext context) override {
    context.getResults().setChild(
        kj::heap<CxxEcho>(kj::str(prefix, context.getParams().getPrefix()), hangStarts, hangDrops));
    return kj::READY_NOW;
  }

  kj::Promise<void> callBack(CallBackContext context) override {
    auto params = context.getParams();
    auto request = params.getCallee().echoRequest();
    request.setText(params.getText());
    auto response = co_await request.send();
    context.getResults().setText(response.getText());
  }

  kj::Promise<void> write(WriteContext context) override {
    auto data = context.getParams().getData();
    if (data == "hang"_kj.asBytes()) {
      return hangForever();
    }
    writtenData.addAll(data);
    return kj::READY_NOW;
  }

  kj::Promise<void> written(WrittenContext context) override {
    context.getResults().setData(writtenData.asPtr());
    return kj::READY_NOW;
  }

  kj::Promise<void> noop(NoopContext context) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> tailEcho(TailEchoContext context) override {
    auto params = context.getParams();
    auto request = params.getCallee().echoRequest();
    request.setText(params.getText());
    // echo()'s results have the same layout as tailEcho()'s, so they can answer for it.
    return capnp::CallContextHook::from(context).tailCall(
        capnp::RequestHook::from(kj::mv(request)));
  }

  kj::Promise<void> hang(HangContext context) override {
    return hangForever();
  }

  kj::Promise<void> hangCancelable(HangCancelableContext context) override {
    return hangForever();
  }

  kj::Promise<void> bounce(BounceContext context) override {
    context.getResults().setData(context.getParams().getData());
    return kj::READY_NOW;
  }

 private:
  // Counts a start, and a drop when the promise is destroyed.
  kj::Promise<void> hangForever() {
    ++hangStarts;
    struct Guard {
      kj::uint& drops;
      ~Guard() {
        ++drops;
      }
    };
    return kj::Promise<void>(kj::NEVER_DONE).attach(kj::heap<Guard>(hangDrops));
  }

  kj::String prefix;
  kj::uint& hangStarts;
  kj::uint& hangDrops;
  kj::Vector<kj::byte> writtenData;
};

kj::String echoText(TestEcho::Client& echo, kj::StringPtr text, kj::WaitScope& waitScope) {
  auto request = echo.echoRequest();
  request.setText(text);
  return kj::str(request.send().wait(waitScope).getText());
}

kj::String toString(::rust::String s) {
  return kj::str(kj::arrayPtr(s.data(), s.size()));
}

struct Fixture {
  kj::EventLoop loop;
  kj::WaitScope waitScope{loop};
  kj::uint cxxHangStarts = 0;
  kj::uint cxxHangDrops = 0;

  TestEcho::Client rustEcho(kj::StringPtr prefix) {
    return clientFromRust<TestEcho>(new_echo_server(::rust::Str(prefix.begin(), prefix.size())));
  }
  TestEcho::Client cxxEcho(kj::StringPtr prefix) {
    return kj::heap<CxxEcho>(kj::str(prefix), cxxHangStarts, cxxHangDrops);
  }
};

// A two-party RPC connection over an in-memory pipe, whose server end serves `bootstrap`.
struct RpcConnection {
  explicit RpcConnection(capnp::Capability::Client bootstrap,
      capnp::ReaderOptions serverOptions = {},
      capnp::ReaderOptions clientOptions = {})
      : serverNetwork(*pipe.ends[1], capnp::rpc::twoparty::Side::SERVER, serverOptions),
        clientNetwork(*pipe.ends[0], capnp::rpc::twoparty::Side::CLIENT, clientOptions),
        server(capnp::makeRpcServer(serverNetwork, kj::mv(bootstrap))),
        client(capnp::makeRpcClient(clientNetwork)) {}

  TestEcho::Client echo() {
    capnp::MallocMessageBuilder hostId;
    hostId.initRoot<capnp::rpc::twoparty::VatId>().setSide(capnp::rpc::twoparty::Side::SERVER);
    return client.bootstrap(hostId.getRoot<capnp::rpc::twoparty::VatId>()).castAs<TestEcho>();
  }

  kj::TwoWayPipe pipe = kj::newTwoWayPipe();
  capnp::TwoPartyVatNetwork serverNetwork;
  capnp::TwoPartyVatNetwork clientNetwork;
  capnp::RpcSystem<capnp::rpc::twoparty::VatId> server;
  capnp::RpcSystem<capnp::rpc::twoparty::VatId> client;
};

// A membrane that lets every call through, so that calls through it carry its own call contexts.
class OpenMembrane final: public capnp::MembranePolicy {
 public:
  kj::Maybe<capnp::Capability::Client> inboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return kj::none;
  }
  kj::Maybe<capnp::Capability::Client> outboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return kj::none;
  }
};

TestEcho::Client throughMembrane(TestEcho::Client client) {
  return capnp::membrane(kj::mv(client), kj::rc<OpenMembrane>());
}

// A membrane that fails every call as it is made, before it is sent, with a DISCONNECTED
// exception that has a `TEST_DETAIL_ID` detail.
class DisconnectedMembrane final: public capnp::MembranePolicy {
 public:
  kj::Maybe<capnp::Capability::Client> inboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    auto exception = KJ_EXCEPTION(DISCONNECTED, "the membrane is disconnected");
    exception.setDetail(TEST_DETAIL_ID, kj::heapArray("membrane detail"_kj.asBytes()));
    kj::throwFatalException(kj::mv(exception));
  }
  kj::Maybe<capnp::Capability::Client> outboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return kj::none;
  }
};

// Returns the exception that `promise` fails with.
kj::Exception failure(auto promise, kj::WaitScope& waitScope) {
  KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() { (void)promise.wait(waitScope); })) {
    return kj::mv(exception);
  }
  KJ_FAIL_ASSERT("the promise did not fail");
}

// Returns the `TEST_DETAIL_ID` detail of `exception`.
kj::String testDetail(const kj::Exception& exception) {
  auto detail = KJ_ASSERT_NONNULL(exception.getDetail(TEST_DETAIL_ID), exception);
  return kj::str(detail.asChars());
}

::rust::String rs(kj::StringPtr s) {
  return ::rust::String(s.begin(), s.size());
}

KJ_TEST("C++ calls a Rust server") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  KJ_EXPECT(echoText(echo, "hello", f.waitScope) == "rust:hello");
}

KJ_TEST("Rust calls a C++ server") {
  Fixture f;
  auto result = rust_echo(clientToRust(f.cxxEcho("cxx:")), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "cxx:hello");
}

KJ_TEST("Rust calls a Rust server through KJ") {
  Fixture f;
  auto result = rust_echo(clientToRust(f.rustEcho("rust:")), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "rust:hello");
}

KJ_TEST("C++ pipelines on a capability a Rust server returns") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto childRequest = echo.childRequest();
  childRequest.setPrefix("child:");
  auto child = childRequest.send().getChild();
  KJ_EXPECT(echoText(child, "hello", f.waitScope) == "rust:child:hello");
}

KJ_TEST("Rust pipelines on a capability a C++ server returns") {
  Fixture f;
  auto result =
      rust_child_echo(clientToRust(f.cxxEcho("cxx:")), rs("child:"), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "cxx:child:hello");
}

KJ_TEST("Rust pipelines on a capability a Rust server returns") {
  Fixture f;
  auto result = rust_child_echo(clientToRust(f.rustEcho("rust:")), rs("child:"), rs("hello"))
                    .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "rust:child:hello");
}

KJ_TEST("a Rust server calls a capability that Rust passed in params") {
  Fixture f;
  auto viaCxx = rust_call_back(
      clientToRust(f.rustEcho("rust:")), clientToRust(f.cxxEcho("cxx:")), rs("hello"))
                    .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaCxx)) == "cxx:hello");
  auto viaRust = rust_call_back(
      clientToRust(f.rustEcho("rust:")), clientToRust(f.rustEcho("callee:")), rs("hello"))
                     .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaRust)) == "callee:hello");
}

KJ_TEST("Rust reads the empty results of a server that writes none") {
  Fixture f;
  rust_noop(clientToRust(f.cxxEcho("cxx:"))).wait(f.waitScope);
  rust_noop(clientToRust(f.rustEcho("rust:"))).wait(f.waitScope);
}

KJ_TEST("C++ reads the empty results of a Rust server that writes none") {
  Fixture f;
  f.rustEcho("rust:").noopRequest().send().wait(f.waitScope);
}

KJ_TEST("a C++ server answers a call from Rust with a tail call") {
  Fixture f;
  auto toCxx = rust_tail_echo(
      clientToRust(f.cxxEcho("outer:")), clientToRust(f.cxxEcho("cxx:")), rs("hello"))
                   .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(toCxx)) == "cxx:hello");
  auto toRust = rust_tail_echo(
      clientToRust(f.cxxEcho("outer:")), clientToRust(f.rustEcho("rust:")), rs("hello"))
                    .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(toRust)) == "rust:hello");
}

KJ_TEST("a Rust server calls a C++ capability passed in params") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto request = echo.callBackRequest();
  request.setCallee(f.cxxEcho("cxx:"));
  request.setText("hello");
  KJ_EXPECT(request.send().wait(f.waitScope).getText() == "cxx:hello");
}

KJ_TEST("a C++ server calls a Rust capability that Rust passed in params") {
  Fixture f;
  auto result = rust_call_back(
      clientToRust(f.cxxEcho("cxx:")), clientToRust(f.rustEcho("rust:")), rs("hello"))
                    .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "rust:hello");
}

KJ_TEST("C++ streams to a Rust server") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  for (const auto& chunk: {"one,"_kj, "two,"_kj, "three"_kj}) {
    auto request = echo.writeRequest();
    request.setData(chunk.asBytes());
    request.send().wait(f.waitScope);
  }
  auto response = echo.writtenRequest().send().wait(f.waitScope);
  KJ_EXPECT(kj::str(response.getData().asChars()) == "one,two,three");
}

// A failed `-> stream` call fails every later call to the capability, as KJ's LocalClient does
// for C++ servers, whether the server fails when dispatched or after it waits.
KJ_TEST("a Rust server's failed streaming call fails the calls after it") {
  for (const auto& failure: {"fail"_kj, "fail later"_kj}) {
    Fixture f;
    auto echo = f.rustEcho("rust:");
    auto failing = echo.writeRequest();
    failing.setData(failure.asBytes());
    auto failed = failing.send();
    auto next = echo.writeRequest();
    next.setData("two"_kj.asBytes());
    auto queued = next.send();
    KJ_EXPECT_THROW_MESSAGE("write failed", failed.wait(f.waitScope));
    KJ_EXPECT_THROW_MESSAGE("write failed", queued.wait(f.waitScope));
    KJ_EXPECT_THROW_MESSAGE("write failed", echo.writtenRequest().send().wait(f.waitScope));
  }
}

// A panic before the server first waits fails the call through its promise, as a later panic
// does, so that a streaming call that panics fails the calls queued behind it.
KJ_TEST("a Rust server's panic fails its call, and a streaming call's later calls") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto request = echo.echoRequest();
  request.setText("panic");
  KJ_EXPECT_THROW_MESSAGE("echo panicked", request.send().wait(f.waitScope));
  KJ_EXPECT(echoText(echo, "hello", f.waitScope) == "rust:hello");

  auto panicking = echo.writeRequest();
  panicking.setData("panic"_kj.asBytes());
  auto panicked = panicking.send();
  auto next = echo.writeRequest();
  next.setData("two"_kj.asBytes());
  auto queued = next.send();
  KJ_EXPECT_THROW_MESSAGE("write panicked", panicked.wait(f.waitScope));
  KJ_EXPECT_THROW_MESSAGE("write panicked", queued.wait(f.waitScope));
}

// capnpc-rust's methods return their futures, so a method can panic before it has one. That
// fails the call through its promise, as a panic in the future does.
KJ_TEST("a Rust server's panic before it returns its future fails its call") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto request = echo.echoRequest();
  request.setText("panic at once");
  KJ_EXPECT_THROW_MESSAGE("panic in Rust future: echo panicked before returning its future",
      request.send().wait(f.waitScope));
  KJ_EXPECT(echoText(echo, "hello", f.waitScope) == "rust:hello");
}

KJ_TEST("a Rust server's streaming call that panics after it waits fails the calls after it") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto panicking = echo.writeRequest();
  panicking.setData("panic later"_kj.asBytes());
  auto panicked = panicking.send();
  auto next = echo.writeRequest();
  next.setData("two"_kj.asBytes());
  auto queued = next.send();
  KJ_EXPECT_THROW_MESSAGE("write panicked later", panicked.wait(f.waitScope));
  KJ_EXPECT_THROW_MESSAGE("write panicked later", queued.wait(f.waitScope));
}

KJ_TEST("a panic in a Rust server's Cancellation fails the call") {
  Fixture f;
  auto echo = clientFromRust<TestEcho>(new_panicking_cancellation_echo_server("rust:"));
  auto request = echo.echoRequest();
  request.setText("hello");
  KJ_EXPECT_THROW_MESSAGE("the Cancellation panicked", request.send().wait(f.waitScope));
}

KJ_TEST("a Rust server that keeps its results past the end of the call fails the call") {
  Fixture f;
  auto echo = clientFromRust<TestEcho>(new_results_keeping_server());
  KJ_EXPECT_THROW_MESSAGE("the server kept its results past the end of the call",
      echo.noopRequest().send().wait(f.waitScope));
  drop_kept_results();
}

KJ_TEST("a Rust server that keeps its results and completes after it waits fails the call") {
  Fixture f;
  auto echo = clientFromRust<TestEcho>(new_results_keeping_server());
  auto request = echo.echoRequest();
  request.setText("hello");
  KJ_EXPECT_THROW_MESSAGE(
      "the server kept its results past the end of the call", request.send().wait(f.waitScope));
  drop_kept_results();
}

// A call context of a call to TestEcho, which counts how often its results are asked for and
// records when it is destroyed.
class CountingCallContext final: public capnp::CallContextHook {
 public:
  CountingCallContext(kj::uint& resultsRequests, bool& destroyed)
      : resultsRequests(resultsRequests),
        destroyed(destroyed) {
    params.initRoot<TestEcho::EchoParams>().setText("hello");
  }
  ~CountingCallContext() {
    destroyed = true;
  }

  capnp::AnyPointer::Reader getParams() override {
    return params.getRoot<capnp::AnyPointer>().asReader();
  }
  void releaseParams() override {}
  capnp::AnyPointer::Builder getResults(kj::Maybe<capnp::MessageSize> sizeHint) override {
    ++resultsRequests;
    return results.getRoot<capnp::AnyPointer>();
  }
  kj::Promise<void> tailCall(kj::Own<capnp::RequestHook>&& request) override {
    KJ_UNIMPLEMENTED("tail calls are not supported");
  }
  void setPipeline(kj::Rc<capnp::PipelineHook> pipeline) override {}
  kj::Promise<capnp::AnyPointer::Pipeline> onTailCall() override {
    return kj::NEVER_DONE;
  }
  capnp::ClientHook::VoidPromiseAndPipeline directTailCall(
      kj::Own<capnp::RequestHook>&& request) override {
    KJ_UNIMPLEMENTED("tail calls are not supported");
  }

 private:
  kj::uint& resultsRequests;
  bool& destroyed;
  capnp::MallocMessageBuilder params;
  capnp::MallocMessageBuilder results;
};

// However a call ends, the C++ call context is released immediately and results its server kept
// and drops later don't reach the call.
KJ_TEST("results a Rust server drops after its call ended don't reach the call") {
  Fixture f;
  auto echo = new_results_keeping_server();
  struct Case {
    uint16_t methodId;
    kj::StringPtr failure;
  };
  // `noop()` (@7) keeps its results at once, and `echo()` (@0) after it waits, which fails the
  // call; `fail()` (@1) keeps them and then panics after it waits.
  for (auto [methodId, failure]: {
         Case{7, "the server kept its results past the end of the call"_kj},
         Case{0, "the server kept its results past the end of the call"_kj},
         Case{1, "the results keeper panicked"_kj},
       }) {
    kj::uint resultsRequests = 0;
    bool destroyed = false;
    {
      auto context = kj::rc<CountingCallContext>(resultsRequests, destroyed);
      auto call = echo->call(
          capnp::typeId<TestEcho>(), methodId, kj::mv(context), {.noPromisePipelining = true});
      KJ_EXPECT_THROW_MESSAGE(failure, call.promise.wait(f.waitScope));
    }
    KJ_EXPECT(destroyed, methodId);
    auto requests = resultsRequests;
    drop_kept_results();
    KJ_EXPECT(resultsRequests == requests, methodId, requests, resultsRequests);
  }

  // `hang()` (@6) keeps its results and waits until its call is canceled.
  kj::uint resultsRequests = 0;
  bool destroyed = false;
  {
    auto context = kj::rc<CountingCallContext>(resultsRequests, destroyed);
    auto call =
        echo->call(capnp::typeId<TestEcho>(), 6, kj::mv(context), {.noPromisePipelining = true});
    f.waitScope.poll();
    call.promise = nullptr;
  }
  KJ_EXPECT(destroyed);
  auto requests = resultsRequests;
  drop_kept_results();
  KJ_EXPECT(resultsRequests == requests, requests, resultsRequests);
}

// Dropping an in-flight cancelable `-> stream` call to a local capability drops the server's
// future synchronously inside the dropper's poll and breaks the capability with DISCONNECTED
// instead of dispatching queued calls.
KJ_TEST("dropping an in-flight stream call cancels it synchronously and breaks queued calls") {
  Fixture f;
  auto echo = clientFromRust<TestEcho>(new_self_streaming_server());
  auto request = echo.callBackRequest();
  request.setCallee(echo);
  request.setText("");
  KJ_EXPECT(request.send().wait(f.waitScope).getText() ==
      "dropped while dropping: true, second disconnected: true, written disconnected: true, "
      "written: ");
}

KJ_TEST("Rust pipelining on a path that leads to no capability gets a broken capability") {
  Fixture f;
  auto error =
      toString(rust_pipeline_through_cap(clientToRust(f.cxxEcho("cxx:"))).wait(f.waitScope));
  KJ_EXPECT(error.contains("non-struct pointer"), error);
}

KJ_TEST("Rust waits for a C++ promise capability to resolve, and pipelines through it") {
  Fixture f;
  auto paf = kj::newPromiseAndFulfiller<TestEcho::Client>();
  auto result = rust_resolve_echo(
      clientToRust(TestEcho::Client(kj::mv(paf.promise))), rs("child:"), rs("hello"))
                    .eagerlyEvaluate(nullptr);
  f.waitScope.poll();
  KJ_EXPECT(!result.poll(f.waitScope));
  paf.fulfiller->fulfill(f.cxxEcho("cxx:"));
  KJ_EXPECT(toString(result.wait(f.waitScope)) == "cxx:child:hello");
}

KJ_TEST("Rust streams to a C++ server") {
  Fixture f;
  ::rust::Vec<::rust::String> chunks;
  chunks.push_back(rs("one,"));
  chunks.push_back(rs("two,"));
  chunks.push_back(rs("three"));
  auto result = rust_write(clientToRust(f.cxxEcho("cxx:")), kj::mv(chunks)).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "one,two,three");
}

KJ_TEST("Rust's streaming calls reach a C++ server in the order Rust sent them") {
  Fixture f;
  auto result = rust_write_awaited_in_reverse(clientToRust(f.cxxEcho("cxx:"))).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "one,two");
}

KJ_TEST("Rust's streaming calls reach a Rust server in the order Rust sent them") {
  Fixture f;
  auto result = rust_write_awaited_in_reverse(clientToRust(f.rustEcho("rust:"))).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "one,two");
}

KJ_TEST("a Rust server's error reaches C++, with its details") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto request = echo.failRequest();
  request.setDescription("rust failure");
  auto exception = failure(request.send(), f.waitScope);
  KJ_EXPECT(exception.getDescription() == "rust failure", exception);
  KJ_EXPECT(testDetail(exception) == "rust failure");
}

KJ_TEST("a C++ server's error reaches Rust, and comes back to C++ with its details") {
  Fixture f;
  auto exception =
      failure(rust_fail(clientToRust(f.cxxEcho("cxx:")), rs("cxx failure")), f.waitScope);
  KJ_EXPECT(exception.getDescription() == "cxx failure", exception);
  KJ_EXPECT(testDetail(exception) == "cxx failure");
}

KJ_TEST("a C++ server's error passes through a Rust server to C++ with its details") {
  Fixture f;
  auto request = f.rustEcho("rust:").forwardFailRequest();
  request.setCallee(f.cxxEcho("cxx:"));
  request.setDescription("cxx failure");
  auto exception = failure(request.send(), f.waitScope);
  KJ_EXPECT(exception.getDescription() == "cxx failure", exception);
  KJ_EXPECT(testDetail(exception) == "cxx failure");
}

KJ_TEST("a C++ server's error description passes through a Rust server whole") {
  Fixture f;
  auto request = f.rustEcho("rust:").forwardFailRequest();
  request.setCallee(f.cxxEcho("cxx:"));
  // An embedded NUL, and a byte that isn't UTF-8, which becomes U+FFFD.
  request.setDescription("before\0after\xff"_kj);
  auto exception = failure(request.send(), f.waitScope);
  KJ_EXPECT(exception.getDescription() == "before\0after\xef\xbf\xbd"_kj, exception);
}

// A call from Rust that fails before it is sent fails its pipelined capabilities' calls with the
// call's exception, of its type and with its details.
KJ_TEST("a capability pipelined on a Rust call that failed to send keeps the failure's type") {
  Fixture f;
  auto echo = capnp::membrane(f.cxxEcho("cxx:"), kj::rc<DisconnectedMembrane>());
  auto exception =
      failure(rust_child_echo(clientToRust(kj::mv(echo)), rs("child:"), rs("hello")), f.waitScope);
  KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED, exception);
  KJ_EXPECT(exception.getDescription() == "the membrane is disconnected", exception);
  KJ_EXPECT(testDetail(exception) == "membrane detail");
}

// A streaming call from Rust that fails before it is sent fails with the call's exception, of its
// type and with its details, rather than panicking.
KJ_TEST("a Rust streaming call that fails to send keeps the failure's type") {
  Fixture f;
  auto echo = capnp::membrane(f.cxxEcho("cxx:"), kj::rc<DisconnectedMembrane>());
  ::rust::Vec<::rust::String> chunks;
  chunks.push_back(rs("one"));
  auto exception = failure(rust_write(clientToRust(kj::mv(echo)), kj::mv(chunks)), f.waitScope);
  KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED, exception);
  KJ_EXPECT(exception.getDescription() == "the membrane is disconnected", exception);
  KJ_EXPECT(testDetail(exception) == "membrane detail");
}

KJ_TEST("a Rust client that capnp_kj::new_client didn't make fails, saying what to use") {
  Fixture f;
  KJ_EXPECT_THROW_MESSAGE("make Rust servers' clients with capnp_kj::new_client, "
                          "not capnp_rpc::new_client",
      rust_call_back_foreign(clientToRust(f.cxxEcho("cxx:"))).wait(f.waitScope));
}

KJ_TEST("Rust calls C++ and Rust servers over RPC") {
  Fixture f;
  RpcConnection toCxx(f.cxxEcho("cxx:"));
  auto viaCxx = rust_echo(clientToRust(toCxx.echo()), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaCxx)) == "cxx:hello");
  RpcConnection toRust(f.rustEcho("rust:"));
  auto viaRust = rust_echo(clientToRust(toRust.echo()), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaRust)) == "rust:hello");
}

KJ_TEST("C++ calls a Rust server over RPC") {
  Fixture f;
  RpcConnection connection(f.rustEcho("rust:"));
  auto echo = connection.echo();
  KJ_EXPECT(echoText(echo, "hello", f.waitScope) == "rust:hello");
}

KJ_TEST("Rust passes and pipelines on capabilities over RPC") {
  Fixture f;
  RpcConnection toRust(f.rustEcho("rust:"));
  auto calledBack =
      rust_call_back(clientToRust(toRust.echo()), clientToRust(f.cxxEcho("cxx:")), rs("hello"))
          .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(calledBack)) == "cxx:hello");
  RpcConnection toCxx(f.cxxEcho("cxx:"));
  auto child =
      rust_child_echo(clientToRust(toCxx.echo()), rs("child:"), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(child)) == "cxx:child:hello");
}

KJ_TEST("Rust streams to a Rust server over RPC") {
  Fixture f;
  RpcConnection connection(f.rustEcho("rust:"));
  ::rust::Vec<::rust::String> chunks;
  chunks.push_back(rs("one,"));
  chunks.push_back(rs("two"));
  auto result = rust_write(clientToRust(connection.echo()), kj::mv(chunks)).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "one,two");
}

KJ_TEST("Rust calls C++ and Rust servers through a membrane") {
  Fixture f;
  auto viaCxx =
      rust_echo(clientToRust(throughMembrane(f.cxxEcho("cxx:"))), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaCxx)) == "cxx:hello");
  auto viaRust =
      rust_echo(clientToRust(throughMembrane(f.rustEcho("rust:"))), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaRust)) == "rust:hello");
  auto child =
      rust_child_echo(clientToRust(throughMembrane(f.rustEcho("rust:"))), rs("child:"), rs("hello"))
          .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(child)) == "rust:child:hello");
}

KJ_TEST("C++ calls a Rust server through a membrane") {
  Fixture f;
  auto echo = throughMembrane(f.rustEcho("rust:"));
  KJ_EXPECT(echoText(echo, "hello", f.waitScope) == "rust:hello");
  auto request = echo.callBackRequest();
  request.setCallee(f.cxxEcho("cxx:"));
  request.setText("hello");
  KJ_EXPECT(request.send().wait(f.waitScope).getText() == "cxx:hello");
}

KJ_TEST("canceling a call to a Rust server leaves it running, as KJ does by default") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto startsBefore = hang_starts();
  auto dropsBefore = hang_drops();
  {
    auto promise = echo.hangRequest().send();
    f.waitScope.poll();
    KJ_ASSERT(hang_starts() == startsBefore + 1);
  }
  f.waitScope.poll();
  KJ_EXPECT(hang_drops() == dropsBefore);
}

KJ_TEST("canceling a call to a Rust server that allows cancellation drops its future") {
  Fixture f;
  auto echo = clientFromRust<TestEcho>(new_cancelable_echo_server("rust:"));
  auto startsBefore = hang_starts();
  auto dropsBefore = hang_drops();
  {
    auto promise = echo.hangRequest().send();
    f.waitScope.poll();
    KJ_ASSERT(hang_starts() == startsBefore + 1);
  }
  f.waitScope.poll();
  KJ_EXPECT(hang_drops() == dropsBefore + 1);
}

// Starts a `hang()` call to `echo`, cancels it, and returns whether that dropped the Rust server's
// future.
bool cancelingHangDropsIt(TestEcho::Client& echo, kj::WaitScope& waitScope) {
  auto startsBefore = hang_starts();
  auto dropsBefore = hang_drops();
  {
    auto promise = echo.hangRequest().send();
    waitScope.poll();
    KJ_ASSERT(hang_starts() == startsBefore + 1);
  }
  waitScope.poll();
  return hang_drops() != dropsBefore;
}

KJ_TEST("a Rust server can allow cancellation for some of its methods") {
  Fixture f;
  auto echo = clientFromRust<TestEcho>(new_per_method_echo_server("rust:", true));
  KJ_EXPECT(cancelingHangDropsIt(echo, f.waitScope));
  // The other methods still work.
  KJ_EXPECT(echoText(echo, "hello", f.waitScope) == "rust:hello");
}

KJ_TEST("a Rust server can run some of its methods to completion") {
  Fixture f;
  auto echo = clientFromRust<TestEcho>(new_per_method_echo_server("rust:", false));
  KJ_EXPECT(!cancelingHangDropsIt(echo, f.waitScope));
}

// A Rust server served through a RevocableServer, as the JS RPC session serves its top-level
// target.
using RevocableEcho = RevocableRustServer<TestEcho>;

kj::Own<CapabilityServer> rustEchoServer(
    kj::StringPtr prefix, Cancelable cancelable = Cancelable::NO) {
  return new_echo_capability_server(
      ::rust::Str(prefix.begin(), prefix.size()), cancelable.toBool());
}

constexpr kj::StringPtr REVOKED = "capability was revoked (RevocableServer was destroyed)"_kj;

KJ_TEST("C++ calls a Rust server through a RevocableServer") {
  Fixture f;
  RevocableEcho echo(rustEchoServer("rust:"));
  auto client = echo.getClient();
  KJ_EXPECT(echoText(client, "hello", f.waitScope) == "rust:hello");
  auto request = client.childRequest();
  request.setPrefix("child:");
  auto child = request.send().getChild();
  KJ_EXPECT(echoText(child, "hello", f.waitScope) == "rust:child:hello");
  auto result = rust_echo(clientToRust(client), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(result)) == "rust:hello");
}

// How a test revokes a RevocableEcho or a `capnp::RevocableServer<TestEcho>`.
enum class Revocation {
  // revoke(), which fails calls with RevocableServer's FAILED exception.
  DEFAULT,
  // revoke() with DISCONNECTED "the session ended".
  WITH_REASON,
  // Destroying it, which revokes it as revoke() does.
  DESTRUCTION,
};

constexpr Revocation REVOCATIONS[] = {
  Revocation::DEFAULT, Revocation::WITH_REASON, Revocation::DESTRUCTION};

template <typename Revocable>
void revoke(kj::Maybe<Revocable>& echo, Revocation revocation) {
  switch (revocation) {
    case Revocation::DEFAULT:
      KJ_ASSERT_NONNULL(echo).revoke();
      return;
    case Revocation::WITH_REASON:
      KJ_ASSERT_NONNULL(echo).revoke(KJ_EXCEPTION(DISCONNECTED, "the session ended"));
      return;
    case Revocation::DESTRUCTION:
      echo = kj::none;
      return;
  }
  KJ_UNREACHABLE;
}

// Checks that `exception` is the one calls fail with once their server is revoked by
// `revocation`.
void expectRevoked(const kj::Exception& exception, Revocation revocation) {
  if (revocation == Revocation::WITH_REASON) {
    KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED, exception);
    KJ_EXPECT(exception.getDescription() == "the session ended", exception);
  } else {
    KJ_EXPECT(exception.getType() == kj::Exception::Type::FAILED, exception);
    KJ_EXPECT(exception.getDescription() == REVOKED, exception);
  }
}

// How a call that was in flight when its server was revoked failed, and how a call made after.
struct Revoked {
  kj::Exception inFlight;
  kj::Exception later;
  // Whether revoking dropped the in-flight call's server at once, before the event loop ran again.
  bool droppedAtOnce;
};

// Starts a `hang()` call to `echo`, which runs to completion when canceled, revokes `echo` by
// `revocation`, then, unless that destroyed it, revokes it again with another exception, and
// returns how calls failed. `hangDrops` counts the dropped `hang()` calls of `echo`'s server.
// `echo` is a RevocableEcho or a `capnp::RevocableServer<TestEcho>`.
template <typename Revocable, typename HangDrops>
Revoked revokeWhileHanging(kj::Maybe<Revocable>& echo,
    Revocation revocation,
    HangDrops hangDrops,
    kj::WaitScope& waitScope) {
  auto client = KJ_ASSERT_NONNULL(echo).getClient();
  auto inFlight = client.hangRequest().send();
  waitScope.poll();
  auto dropsBefore = hangDrops();
  revoke(echo, revocation);
  bool droppedAtOnce = hangDrops() == dropsBefore + 1;
  KJ_IF_SOME(revocable, echo) {
    // Revoking it again changes nothing: calls still fail with the first revocation's exception.
    revocable.revoke(KJ_EXCEPTION(FAILED, "revoked again"));
  }
  return {
    .inFlight = failure(kj::mv(inFlight), waitScope),
    .later = KJ_ASSERT_NONNULL(
        kj::runCatchingExceptions([&]() { echoText(client, "hello", waitScope); })),
    .droppedAtOnce = droppedAtOnce,
  };
}

// Revoking or destroying a Rust server's RevocableServer fails its calls exactly as for a C++
// server: synchronously, dropping the in-flight call, with RevocableServer's FAILED exception or
// the one passed to the first revoke().
KJ_TEST("revoking a Rust server fails its in-flight and later calls as for a C++ server") {
  for (auto revocation: REVOCATIONS) {
    Fixture f;
    CxxEcho cxxServer(kj::str("cxx:"), f.cxxHangStarts, f.cxxHangDrops);
    kj::Maybe<capnp::RevocableServer<TestEcho>> cxx;
    cxx.emplace(cxxServer);
    auto cxxRevoked =
        revokeWhileHanging(cxx, revocation, [&]() { return f.cxxHangDrops; }, f.waitScope);
    kj::Maybe<RevocableEcho> rust;
    rust.emplace(rustEchoServer("rust:"));
    auto rustRevoked = revokeWhileHanging(rust, revocation, hang_drops, f.waitScope);

    KJ_EXPECT(cxxRevoked.droppedAtOnce);
    KJ_EXPECT(rustRevoked.droppedAtOnce);
    for (auto* revoked: {&cxxRevoked, &rustRevoked}) {
      expectRevoked(revoked->inFlight, revocation);
      expectRevoked(revoked->later, revocation);
    }
  }
}

KJ_TEST("Rust's calls to a revoked Rust server fail with the revocation") {
  Fixture f;
  RevocableEcho echo(rustEchoServer("rust:"));
  auto client = echo.getClient();
  echo.revoke();
  auto exception = KJ_ASSERT_NONNULL(kj::runCatchingExceptions(
      [&]() { rust_echo(clientToRust(client), rs("hello")).wait(f.waitScope); }));
  KJ_EXPECT(exception.getType() == kj::Exception::Type::FAILED, exception);
  KJ_EXPECT(exception.getDescription() == REVOKED, exception);
}

// A caller canceling its call drops the server's future only if the server allows cancellation,
// as without a RevocableServer; revoking drops the future either way.
KJ_TEST("canceling a call to a revocable Rust server follows its Cancellation") {
  Fixture f;
  RevocableEcho runsToCompletion(rustEchoServer("rust:"));
  auto client = runsToCompletion.getClient();
  KJ_EXPECT(!cancelingHangDropsIt(client, f.waitScope));
  auto dropsBefore = hang_drops();
  runsToCompletion.revoke();
  KJ_EXPECT(hang_drops() == dropsBefore + 1);

  RevocableEcho cancelable(rustEchoServer("rust:", Cancelable::YES));
  auto cancelableClient = cancelable.getClient();
  KJ_EXPECT(cancelingHangDropsIt(cancelableClient, f.waitScope));
}

KJ_TEST("C++ streams to a revocable Rust server until it is revoked") {
  Fixture f;
  RevocableEcho echo(rustEchoServer("rust:"));
  auto client = echo.getClient();
  for (const auto& chunk: {"one,"_kj, "two"_kj}) {
    auto request = client.writeRequest();
    request.setData(chunk.asBytes());
    request.send().wait(f.waitScope);
  }
  auto response = client.writtenRequest().send().wait(f.waitScope);
  KJ_EXPECT(kj::str(response.getData().asChars()) == "one,two");
  echo.revoke();
  auto request = client.writeRequest();
  request.setData("three"_kj.asBytes());
  KJ_EXPECT_THROW_MESSAGE(REVOKED, request.send().wait(f.waitScope));
}

// How the calls to a server that was revoked during a `-> stream` call failed: the stream call,
// a call queued behind it, and a call made after.
struct RevokedStream {
  kj::Exception inFlight;
  kj::Exception queued;
  kj::Exception later;
  // Whether revoking dropped the stream call's server at once, before the event loop ran again.
  bool droppedAtOnce;
};

// Writes "hang" to `echo`, which never completes, queues a second write behind it, revokes `echo`
// by `revocation` before the first write completes, and returns how the calls failed.
// `hangStarts` and `hangDrops` count the started and dropped hanging calls of `echo`'s server.
template <typename Revocable, typename HangStarts, typename HangDrops>
RevokedStream revokeWhileStreaming(kj::Maybe<Revocable>& echo,
    Revocation revocation,
    HangStarts hangStarts,
    HangDrops hangDrops,
    kj::WaitScope& waitScope) {
  auto client = KJ_ASSERT_NONNULL(echo).getClient();
  auto write = [&](kj::StringPtr data) {
    auto request = client.writeRequest();
    request.setData(data.asBytes());
    return request.send();
  };
  auto startsBefore = hangStarts();
  auto inFlight = write("hang");
  waitScope.poll();
  KJ_ASSERT(hangStarts() == startsBefore + 1);
  // Dispatched in a turn of the event loop, the second write finds the first in flight and waits
  // for it to complete.
  auto queued = write("two");
  waitScope.poll();
  auto dropsBefore = hangDrops();
  revoke(echo, revocation);
  bool droppedAtOnce = hangDrops() == dropsBefore + 1;
  return {
    .inFlight = failure(kj::mv(inFlight), waitScope),
    .queued = failure(kj::mv(queued), waitScope),
    .later = failure(write("three"), waitScope),
    .droppedAtOnce = droppedAtOnce,
  };
}

// Revoking a server during a `-> stream` call fails the call at once, and the calls queued behind
// it with the same exception, without passing them to the server, for a Rust server as for a C++
// one.
KJ_TEST("revoking a Rust server during a stream call fails the calls queued behind it") {
  for (auto revocation: REVOCATIONS) {
    Fixture f;
    CxxEcho cxxServer(kj::str("cxx:"), f.cxxHangStarts, f.cxxHangDrops);
    kj::Maybe<capnp::RevocableServer<TestEcho>> cxx;
    cxx.emplace(cxxServer);
    auto cxxRevoked = revokeWhileStreaming(cxx, revocation, [&]() { return f.cxxHangStarts; },
        [&]() { return f.cxxHangDrops; }, f.waitScope);
    kj::Maybe<RevocableEcho> rust;
    rust.emplace(rustEchoServer("rust:"));
    auto rustRevoked = revokeWhileStreaming(rust, revocation, hang_starts, hang_drops, f.waitScope);

    KJ_EXPECT(cxxRevoked.droppedAtOnce);
    KJ_EXPECT(rustRevoked.droppedAtOnce);
    for (auto* revoked: {&cxxRevoked, &rustRevoked}) {
      expectRevoked(revoked->inFlight, revocation);
      expectRevoked(revoked->queued, revocation);
      expectRevoked(revoked->later, revocation);
    }
  }
}

// Revoking a server doesn't revoke the capabilities it returned, while a call pipelined on a call
// that hadn't reached the server fails with the revocation, for a Rust server as for a C++ one.
KJ_TEST("revoking a Rust server fails pipelined calls but leaves what it returned") {
  Fixture f;
  auto check = [&](auto& echo, kj::StringPtr prefix) {
    auto client = echo.getClient();
    auto returnedRequest = client.childRequest();
    returnedRequest.setPrefix("child:");
    auto returned = returnedRequest.send().wait(f.waitScope).getChild();
    auto pipelinedRequest = client.childRequest();
    pipelinedRequest.setPrefix("pipelined:");
    auto pipelined = pipelinedRequest.send().getChild();
    echo.revoke();
    KJ_EXPECT(echoText(returned, "hello", f.waitScope) == kj::str(prefix, "child:hello"));
    KJ_EXPECT_THROW_MESSAGE(REVOKED, echoText(pipelined, "hello", f.waitScope));
  };
  CxxEcho cxxServer(kj::str("cxx:"), f.cxxHangStarts, f.cxxHangDrops);
  capnp::RevocableServer<TestEcho> cxx(cxxServer);
  check(cxx, "cxx:");
  RevocableEcho rust(rustEchoServer("rust:"));
  check(rust, "rust:");
}

// Cast to an interface the Rust server doesn't serve, the client's calls would fail with
// UNIMPLEMENTED; the server is refused when it is handed over instead.
KJ_TEST("a RevocableRustServer refuses a Rust server of another interface, or none") {
  Fixture f;
  KJ_EXPECT_THROW_MESSAGE("capnp-kj: the Rust server serves another interface",
      RevocableRustServer<TestOther>(rustEchoServer("rust:")));
  kj::Own<CapabilityServer> noServer;
  KJ_EXPECT_THROW_MESSAGE(
      "capnp-kj: RevocableRustServer needs a server", RevocableEcho(kj::mv(noServer)));
}

// A RevocableRustServer can't check a server's brand, so it refuses generic interfaces when it is
// compiled, as a constraint, which a requires-expression can test without failing the build.
template <typename T>
concept Servable = requires { typename RevocableRustServer<T>; };
static_assert(Servable<TestEcho>);
static_assert(!Servable<TestGeneric<TestEcho>>);
static_assert(!Servable<TestGeneric<>>);
static_assert(!Servable<TestGenericScope<TestEcho>::Nested>);

// Destroying a RevocableRustServer revokes the clients that remain before it destroys the Rust
// server; with no clients left, it needs no revoking.
KJ_TEST("a RevocableRustServer can be destroyed with or without clients") {
  Fixture f;
  {
    RevocableEcho echo(rustEchoServer("rust:"));
    auto client = echo.getClient();
    KJ_EXPECT(echoText(client, "hello", f.waitScope) == "rust:hello");
  }

  kj::Maybe<RevocableEcho> echo;
  auto client = echo.emplace(rustEchoServer("rust:")).getClient();
  auto inFlight = client.hangRequest().send();
  f.waitScope.poll();
  auto dropsBefore = hang_drops();
  echo = kj::none;
  KJ_EXPECT(hang_drops() == dropsBefore + 1);
  KJ_EXPECT_THROW_MESSAGE(REVOKED, inFlight.wait(f.waitScope));
  KJ_EXPECT_THROW_MESSAGE(REVOKED, echoText(client, "hello", f.waitScope));
}

KJ_TEST("canceling a Rust call to a C++ server leaves the server running") {
  Fixture f;
  {
    // A promise runs only once something waits on it; start this one.
    auto promise = rust_hang(clientToRust(f.cxxEcho("cxx:"))).eagerlyEvaluate(nullptr);
    f.waitScope.poll();
    KJ_ASSERT(f.cxxHangStarts == 1);
  }
  f.waitScope.poll();
  KJ_EXPECT(f.cxxHangDrops == 0);
}

KJ_TEST("canceling a Rust call to a C++ server's method that allows cancellation cancels it") {
  Fixture f;
  {
    auto promise = rust_hang_cancelable(clientToRust(f.cxxEcho("cxx:"))).eagerlyEvaluate(nullptr);
    f.waitScope.poll();
    KJ_ASSERT(f.cxxHangStarts == 1);
  }
  f.waitScope.poll();
  KJ_EXPECT(f.cxxHangDrops == 1);
}

// Sizing a C++ message before copying must refund its traversal against the ReadLimiter; a
// payload above half of `traversalLimitInWords` would fail if sizing and copying double-charged.
KJ_TEST("two-party RPC does not double-charge the traversal limit") {
  Fixture f;
  capnp::ReaderOptions options;
  options.traversalLimitInWords = 2048;  // 16 KiB

  constexpr size_t payloadSize = 12 * 1024;  // 1536 words: >50% of the limit
  auto data = kj::heapArray<kj::byte>(payloadSize);
  for (auto i: kj::indices(data)) {
    data[i] = static_cast<kj::byte>(i & 0xff);
  }

  // C++ client -> Rust server (tests CxxMessage::copy on incoming params).
  {
    RpcConnection connection(f.rustEcho("rust:"), options, options);
    auto request = connection.echo().bounceRequest();
    request.setData(data);
    auto response = request.send().wait(f.waitScope);
    KJ_EXPECT(response.getData() == data.asPtr());
  }

  // Rust client -> C++ server (tests CxxMessage::copy on incoming results).
  {
    RpcConnection connection(f.cxxEcho("cxx:"), options, options);
    ::rust::Vec<uint8_t> rustData;
    rustData.reserve(payloadSize);
    for (auto b: data) {
      rustData.push_back(b);
    }
    auto echoed = rust_bounce(clientToRust(connection.echo()), kj::mv(rustData)).wait(f.waitScope);
    KJ_EXPECT(kj::arrayPtr(echoed.data(), echoed.size()) == data.asPtr());
  }
}

// `RustMessage` starts with a 256-word (2 KiB) first segment; larger payloads force additional
// segments, exercising `convertMultiSegments()`, `RustMessage::segments()`, and `wordCount()`
// across multiple segments, both with raw data and with a capability in the same message.
KJ_TEST("multi-segment Rust messages round-trip payloads and capabilities") {
  Fixture f;

  // 32 KiB bounce from Rust -> C++ and Rust -> Rust.
  constexpr size_t bounceSize = 32 * 1024;
  auto expected = kj::heapArray<kj::byte>(bounceSize);
  ::rust::Vec<uint8_t> payload;
  payload.reserve(bounceSize);
  for (auto i: kj::indices(expected)) {
    auto b = static_cast<kj::byte>((i * 31 + 7) & 0xff);
    expected[i] = b;
    payload.push_back(b);
  }

  auto makePayload = [&]() {
    ::rust::Vec<uint8_t> copy;
    copy.reserve(payload.size());
    for (auto b: payload) {
      copy.push_back(b);
    }
    return copy;
  };

  auto viaCxx = rust_bounce(clientToRust(f.cxxEcho("cxx:")), makePayload()).wait(f.waitScope);
  KJ_EXPECT(kj::arrayPtr(viaCxx.data(), viaCxx.size()) == expected.asPtr());

  auto viaRust = rust_bounce(clientToRust(f.rustEcho("rust:")), makePayload()).wait(f.waitScope);
  KJ_EXPECT(kj::arrayPtr(viaRust.data(), viaRust.size()) == expected.asPtr());

  // 16 KiB text + callee capability in the same multi-segment Rust message.
  constexpr size_t textSize = 16 * 1024;
  auto bigText = kj::heapArray<char>(textSize);
  bigText.asPtr().fill('a');
  auto expectedText = kj::str("callee:", bigText);

  auto cbViaCxx = rust_call_back(clientToRust(f.cxxEcho("cxx:")),
      clientToRust(f.cxxEcho("callee:")), ::rust::String(bigText.begin(), bigText.size()))
                      .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(cbViaCxx)) == expectedText);

  auto cbViaRust = rust_call_back(clientToRust(f.rustEcho("rust:")),
      clientToRust(f.rustEcho("callee:")), ::rust::String(bigText.begin(), bigText.size()))
                       .wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(cbViaRust)) == expectedText);
}

KJ_TEST("Rust calls a server through ClientHook::call()") {
  Fixture f;
  auto viaCxx =
      rust_direct_call_echo(clientToRust(f.cxxEcho("cxx:")), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaCxx)) == "cxx:hello");
  auto viaRust =
      rust_direct_call_echo(clientToRust(f.rustEcho("rust:")), rs("hello")).wait(f.waitScope);
  KJ_EXPECT(toString(kj::mv(viaRust)) == "rust:hello");
}

KJ_TEST("Rust awaits when_more_resolved() and propagates promise rejections") {
  Fixture f;
  {
    auto paf = kj::newPromiseAndFulfiller<TestEcho::Client>();
    auto result = rust_when_more_resolved(
        clientToRust(TestEcho::Client(kj::mv(paf.promise))), rs("child:"), rs("hello"))
                      .eagerlyEvaluate(nullptr);
    f.waitScope.poll();
    KJ_EXPECT(!result.poll(f.waitScope));
    paf.fulfiller->fulfill(f.cxxEcho("cxx:"));
    KJ_EXPECT(toString(result.wait(f.waitScope)) == "cxx:child:hello");
  }
  {
    auto paf = kj::newPromiseAndFulfiller<TestEcho::Client>();
    auto result = rust_when_resolved(clientToRust(TestEcho::Client(kj::mv(paf.promise))))
                      .eagerlyEvaluate(nullptr);
    f.waitScope.poll();
    KJ_EXPECT(!result.poll(f.waitScope));
    auto ex = KJ_EXCEPTION(DISCONNECTED, "promise rejected");
    ex.setDetail(TEST_DETAIL_ID, kj::heapArray("reject detail"_kj.asBytes()));
    paf.fulfiller->reject(kj::mv(ex));
    auto caught = failure(kj::mv(result), f.waitScope);
    KJ_EXPECT(caught.getType() == kj::Exception::Type::DISCONNECTED, caught);
    KJ_EXPECT(caught.getDescription() == "promise rejected", caught);
    KJ_EXPECT(testDetail(caught) == "reject detail");
  }
}

// A C++ ClientHook whose `whenMoreResolved()` throws synchronously, exercising synchronous
// resolution errors across the cxx bridge.
class ThrowingResolveClientHook final: public capnp::ClientHook {
 public:
  capnp::Request<capnp::AnyPointer, capnp::AnyPointer> newCall(uint64_t interfaceId,
      uint16_t methodId,
      kj::Maybe<capnp::MessageSize> sizeHint,
      CallHints hints) override {
    KJ_UNIMPLEMENTED("not used");
  }
  VoidPromiseAndPipeline call(uint64_t interfaceId,
      uint16_t methodId,
      kj::Rc<capnp::CallContextHook> context,
      CallHints hints) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Maybe<capnp::ClientHook&> getResolved() override {
    return kj::none;
  }
  kj::Maybe<kj::Promise<kj::Rc<capnp::ClientHook>>> whenMoreResolved() override {
    auto ex = KJ_EXCEPTION(DISCONNECTED, "sync resolve failure");
    ex.setDetail(TEST_DETAIL_ID, kj::heapArray("sync detail"_kj.asBytes()));
    kj::throwFatalException(kj::mv(ex));
  }
  kj::Maybe<int> getFd() override {
    return kj::none;
  }
};

KJ_TEST("synchronous throws from C++ whenMoreResolved() become Rust errors") {
  Fixture f;
  auto hook = kj::rc<ThrowingResolveClientHook>();
  auto moreErr =
      failure(rust_when_more_resolved(hook.addRef(), rs("child:"), rs("hello")), f.waitScope);
  KJ_EXPECT(moreErr.getType() == kj::Exception::Type::DISCONNECTED, moreErr);
  KJ_EXPECT(moreErr.getDescription() == "sync resolve failure", moreErr);
  KJ_EXPECT(testDetail(moreErr) == "sync detail");

  auto resolvedErr = failure(rust_when_resolved(hook.addRef()), f.waitScope);
  KJ_EXPECT(resolvedErr.getType() == kj::Exception::Type::DISCONNECTED, resolvedErr);
  KJ_EXPECT(resolvedErr.getDescription() == "sync resolve failure", resolvedErr);
  KJ_EXPECT(testDetail(resolvedErr) == "sync detail");
}

// A CallContextHook whose params are backed by a reader with a tiny traversal limit, so
// `CxxMessage::copy(context.getParams())` throws a traversal limit error.
class TinyLimitWriteContext final: public capnp::CallContextHook {
 public:
  TinyLimitWriteContext() {
    auto data = kj::heapArray<kj::byte>(128);
    data.asPtr().fill(0x42);
    builder.initRoot<TestEcho::WriteParams>().setData(data);
    capnp::ReaderOptions options;
    options.traversalLimitInWords = 2;
    reader.emplace(builder.getSegmentsForOutput(), options);
  }

  capnp::AnyPointer::Reader getParams() override {
    return KJ_ASSERT_NONNULL(reader).getRoot<capnp::AnyPointer>();
  }
  void releaseParams() override {
    reader = kj::none;
  }
  capnp::AnyPointer::Builder getResults(kj::Maybe<capnp::MessageSize> sizeHint) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Promise<void> tailCall(kj::Own<capnp::RequestHook>&& request) override {
    KJ_UNIMPLEMENTED("not used");
  }
  void setPipeline(kj::Rc<capnp::PipelineHook> pipeline) override {}
  kj::Promise<capnp::AnyPointer::Pipeline> onTailCall() override {
    return kj::NEVER_DONE;
  }
  capnp::ClientHook::VoidPromiseAndPipeline directTailCall(
      kj::Own<capnp::RequestHook>&& request) override {
    KJ_UNIMPLEMENTED("not used");
  }

 private:
  capnp::MallocMessageBuilder builder;
  kj::Maybe<capnp::SegmentArrayMessageReader> reader;
};

// If copying params fails on a `-> stream` method (e.g. traversal limit exceeded), the call must
// still be reported as streaming so KJ breaks the stream capability and fails queued calls.
KJ_TEST("params copy failure on a streaming method breaks the Rust stream capability") {
  Fixture f;

  // Local capability: every call after the failed stream call fails with the same error.
  {
    auto echo = f.rustEcho("rust:");
    auto hook = capnp::ClientHook::from(echo);
    auto first = hook->call(capnp::typeId<TestEcho>(), 4 /* write */,
        kj::rc<TinyLimitWriteContext>(), {.noPromisePipelining = true});
    auto second = echo.writeRequest();
    second.setData("ok"_kj.asBytes());
    auto secondPromise = second.send();
    auto writtenPromise = echo.writtenRequest().send();

    auto firstErr = failure(kj::mv(first.promise), f.waitScope);
    KJ_EXPECT(firstErr.getDescription().contains("traversal limit"), firstErr);
    auto secondErr = failure(kj::mv(secondPromise), f.waitScope);
    KJ_EXPECT(secondErr.getDescription().contains("traversal limit"), secondErr);
    auto writtenErr = failure(kj::mv(writtenPromise), f.waitScope);
    KJ_EXPECT(writtenErr.getDescription().contains("traversal limit"), writtenErr);
  }

  // Two-party RPC: streaming writes may resolve on the client's send window before the server
  // processes them, so verify the subsequent non-streaming `written()` fails rather than returning
  // `"ok"` from the second chunk.
  {
    capnp::ReaderOptions serverOptions;
    serverOptions.traversalLimitInWords = 256;  // 2 KiB
    RpcConnection connection(f.rustEcho("rust:"), serverOptions);
    auto echo = connection.echo();

    auto oversized = kj::heapArray<kj::byte>(4 * 1024);
    oversized.asPtr().fill(0x42);

    auto first = echo.writeRequest();
    first.setData(oversized);
    auto firstPromise = first.send();

    auto second = echo.writeRequest();
    second.setData("ok"_kj.asBytes());
    auto secondPromise = second.send();

    auto writtenPromise = echo.writtenRequest().send();
    auto writtenErr = failure(kj::mv(writtenPromise), f.waitScope);
    KJ_EXPECT(writtenErr.getDescription().contains("traversal limit"), writtenErr);
    // Drain the stream promises (they may have already resolved on the send window or failed).
    (void)kj::runCatchingExceptions([&]() { firstPromise.wait(f.waitScope); });
    (void)kj::runCatchingExceptions([&]() { secondPromise.wait(f.waitScope); });
  }
}

// A TestEcho whose `fail()` fails and which fulfills `dropped` when it is destroyed.
class DropSignalingEcho final: public TestEcho::Server {
 public:
  explicit DropSignalingEcho(kj::Own<kj::PromiseFulfiller<void>> dropped)
      : dropped(kj::mv(dropped)) {}
  ~DropSignalingEcho() noexcept(false) {
    dropped->fulfill();
  }

  kj::Promise<void> fail(FailContext context) override {
    return KJ_EXCEPTION(FAILED, context.getParams().getDescription());
  }

 private:
  kj::Own<kj::PromiseFulfiller<void>> dropped;
};

// A caller that watches a capability it passed sees the call's result before the capability
// goes, as with a C++ server: the params hold it until the call completes.
KJ_TEST("a capability in a Rust server's params outlives the call's result") {
  Fixture f;
  kj::Vector<kj::StringPtr> events;
  auto paf = kj::newPromiseAndFulfiller<void>();
  auto dropped = paf.promise.then([&]() { events.add("dropped"); }).eagerlyEvaluate(nullptr);
  {
    auto request = f.rustEcho("rust:").forwardFailRequest();
    request.setCallee(kj::heap<DropSignalingEcho>(kj::mv(paf.fulfiller)));
    request.setDescription("boom");
    request.send()
        .then([](auto&&) { KJ_FAIL_EXPECT("forwardFail() succeeded"); }, [&](kj::Exception&& e) {
      // The callee's own failure, not a dispatch failure before it ran.
      KJ_EXPECT(e.getDescription().contains("boom"), e.getDescription());
      events.add("rejected");
    }).wait(f.waitScope);
  }
  dropped.wait(f.waitScope);
  KJ_ASSERT(events.size() == 2);
  KJ_EXPECT(events[0] == "rejected"_kj, events[0]);
}

// A CallContextHook whose `getResults()` throws a kj::Exception with an embedded NUL byte and a
// detail, verifying `context_set_results` failures pass back to C++ untouched.
class ThrowingResultsContext final: public capnp::CallContextHook {
 public:
  explicit ThrowingResultsContext(kj::ArrayPtr<const char> rawDescription)
      : rawDescription(rawDescription) {
    params.initRoot<TestEcho::EchoParams>().setText("hi");
  }
  capnp::AnyPointer::Reader getParams() override {
    return params.getRoot<capnp::AnyPointer>().asReader();
  }
  void releaseParams() override {}
  capnp::AnyPointer::Builder getResults(kj::Maybe<capnp::MessageSize> sizeHint) override {
    kj::Exception e(
        kj::Exception::Type::FAILED, __FILE__, __LINE__, kj::heapString(rawDescription));
    e.setDetail(TEST_DETAIL_ID, kj::heapArray<kj::byte>("detail"_kj.asBytes()));
    kj::throwRecoverableException(kj::mv(e));
    KJ_UNREACHABLE;
  }
  kj::Promise<void> tailCall(kj::Own<capnp::RequestHook>&& request) override {
    KJ_UNIMPLEMENTED("not used");
  }
  void setPipeline(kj::Rc<capnp::PipelineHook> pipeline) override {}
  kj::Promise<capnp::AnyPointer::Pipeline> onTailCall() override {
    return kj::NEVER_DONE;
  }
  capnp::ClientHook::VoidPromiseAndPipeline directTailCall(
      kj::Own<capnp::RequestHook>&& request) override {
    KJ_UNIMPLEMENTED("not used");
  }

 private:
  capnp::MallocMessageBuilder params;
  kj::ArrayPtr<const char> rawDescription;
};

KJ_TEST("a C++ getResults failure crosses a Rust server with its full description bytes") {
  Fixture f;
  auto echo = f.rustEcho("rust:");
  auto hook = capnp::ClientHook::from(echo);
  const char raw[] = {'b', 'a', 'd', '\0', 't', 'a', 'i', 'l'};
  auto rawPtr = kj::arrayPtr(raw, sizeof(raw));
  auto call = hook->call(capnp::typeId<TestEcho>(), 0 /* echo */,
      kj::rc<ThrowingResultsContext>(rawPtr), {.noPromisePipelining = true});
  auto maybeError = kj::runCatchingExceptions([&]() { call.promise.wait(f.waitScope); });
  auto& error = KJ_ASSERT_NONNULL(maybeError);
  KJ_EXPECT(error.getDescription().asBytes() == rawPtr.asBytes());
  auto detail = KJ_ASSERT_NONNULL(error.getDetail(TEST_DETAIL_ID));
  KJ_EXPECT(detail == "detail"_kj.asBytes());
}

// A Rust server method that writes partial results and then returns Err or panics (on either the
// first poll or a later poll) must not copy those partial results into CallContextHook.
KJ_TEST("failed or panicking Rust server calls do not copy partial results") {
  Fixture f;
  auto echo = new_partial_results_server();
  struct Case {
    uint16_t methodId;
    kj::StringPtr failure;
  };
  for (auto [methodId, expected]: {
         Case{0, "failed after writing"_kj},
         Case{2, "failed after waiting"_kj},
         Case{7, "panicked after writing"_kj},
         Case{1, "panicked after waiting"_kj},
       }) {
    kj::uint resultsRequests = 0;
    bool destroyed = false;
    {
      auto context = kj::rc<CountingCallContext>(resultsRequests, destroyed);
      auto call = echo->call(
          capnp::typeId<TestEcho>(), methodId, kj::mv(context), {.noPromisePipelining = true});
      KJ_EXPECT_THROW_MESSAGE(expected, call.promise.wait(f.waitScope));
    }
    KJ_EXPECT(destroyed, methodId);
    KJ_EXPECT(resultsRequests == 0, methodId, resultsRequests);
  }
}

}  // namespace
}  // namespace workerd::rust::capnp_kj::test
