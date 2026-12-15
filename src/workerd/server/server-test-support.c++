// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "server-test-support.h"

#include <workerd/server/server-test/support.rs.h>
#include <workerd/server/workerd.capnp.h>
#include <workerd/util/autogate.h>
#include <workerd/util/capnp-mock.h>

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/filesystem.h>
#include <kj/mutex.h>

namespace workerd::server::test {
namespace {

// The disk, as it was before any test changed the working directory.
kj::Filesystem& disk() {
  static auto fs = kj::newDiskFilesystem();
  return *fs;
}

}  // namespace

class TestIo::MockAddress final: public kj::NetworkAddress {
 public:
  MockAddress(TestIo& io, kj::String address): io(io), address(kj::mv(address)) {}

  kj::Promise<kj::Own<kj::AsyncIoStream>> connect() override {
    return io.host->connect(::rust::Str(address.begin(), address.size()));
  }
  kj::Own<kj::ConnectionReceiver> listen() override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Own<kj::NetworkAddress> clone() override {
    return kj::heap<MockAddress>(io, kj::str(address));
  }
  kj::String toString() override {
    return kj::str(address);
  }

 private:
  TestIo& io;
  kj::String address;
};

// The network the factory's own clients dial through (the debug port): every address is a name
// the server or the test listens on.
class TestIo::MockNetwork final: public kj::Network {
 public:
  explicit MockNetwork(TestIo& io): io(io) {}

  kj::Promise<kj::Own<kj::NetworkAddress>> parseAddress(
      kj::StringPtr addr, kj::uint portHint = 0) override {
    return kj::Own<kj::NetworkAddress>(kj::heap<MockAddress>(io, kj::str(addr)));
  }
  kj::Own<kj::NetworkAddress> getSockaddr(const void* sockaddr, kj::uint len) override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Own<kj::Network> restrictPeers(
      kj::ArrayPtr<const kj::StringPtr> allow, kj::ArrayPtr<const kj::StringPtr> deny) override {
    return kj::heap<MockNetwork>(io);
  }

 private:
  TestIo& io;
};

TestIo::TestIo(::rust::Box<NetworkHost> host)
    : host(kj::mv(host)),
      timer(kj::origin<kj::TimePoint>()),
      network(kj::heap<MockNetwork>(*this)) {
  disk();
}

TestIo::~TestIo() noexcept(false) = default;

kj::Rc<LoopIo> TestIo::loopIo() {
  return addRefToThis();
}

FactoryIo TestIo::get() {
  return FactoryIo{
    .timer = timer,
    .monotonicClock = timer,
    .network = *network,
    .entropySource = *this,
    .fs = disk(),
  };
}

kj::Promise<void> TestIo::afterDelay(uint64_t seconds) {
  return timer.afterDelay(seconds * kj::SECONDS);
}

bool TestIo::advanceToNextEvent() {
  KJ_IF_SOME(next, timer.nextEvent()) {
    timer.advanceTo(next);
    return true;
  }
  return false;
}

void TestIo::generate(kj::ArrayPtr<kj::byte> buffer) {
  kj::byte random = 4;  // chosen by fair die roll by Randall Munroe in 2007.
                        // guaranteed to be random.
  buffer.fill(random);
}

kj::Rc<TestIo> test_io_new(::rust::Box<NetworkHost> host) {
  return kj::rc<TestIo>(kj::mv(host));
}

kj::Rc<LoopIo> test_io_loop_io(const TestIo& io) {
  return const_cast<TestIo&>(io).loopIo();
}

kj::Promise<void> test_io_after_delay(const TestIo& io, uint64_t seconds) {
  return const_cast<TestIo&>(io).afterDelay(seconds);
}

bool test_io_advance_to_next_event(const TestIo& io) {
  return const_cast<TestIo&>(io).advanceToNextEvent();
}

::rust::Vec<uint64_t> parse_config(::rust::Str text) {
  capnp::MallocMessageBuilder builder;
  auto root = builder.initRoot<config::Config>();
  TEXT_CODEC.decode(kj::str(kj::arrayPtr(text.data(), text.size())), root);
  util::Autogate::initAutogate(root.asReader().getAutogates());
  auto words = capnp::messageToFlatArray(builder);
  ::rust::Vec<uint64_t> result;
  result.reserve(words.size());
  for (auto& word: words) {
    uint64_t value;
    memcpy(&value, &word, sizeof(value));
    result.push_back(value);
  }
  return result;
}

namespace {

struct LoggedErrors {
  kj::MutexGuarded<kj::Vector<kj::String>> errors;
};

// The KJ test runner's TestExceptionCallback, recording instead of printing: an ERROR fails the
// test.
class ErrorRecorder final: public kj::ExceptionCallback {
 public:
  explicit ErrorRecorder(LoggedErrors& logged): logged(logged) {}

  void logMessage(kj::LogSeverity severity,
      const char* file,
      int line,
      int contextDepth,
      kj::String&& text) override {
    if (severity == kj::LogSeverity::ERROR || severity == kj::LogSeverity::FATAL) {
      logged.errors.lockExclusive()->add(kj::str(kj::repeat('_', contextDepth), file, ':', line,
          ": ", text.size() == 0 ? "expectation failed"_kj : text.asPtr()));
    }
    // Printed as before.
    kj::ExceptionCallback::logMessage(severity, file, line, contextDepth, kj::mv(text));
  }

  kj::Function<void(kj::Function<void()>)> getThreadInitializer() override {
    return [&logged = logged](kj::Function<void()> func) {
      ErrorRecorder recorder(logged);
      func();
    };
  }

 private:
  LoggedErrors& logged;
};

}  // namespace

::rust::Vec<::rust::String> run_test(::rust::Box<TestBody> body) {
  LoggedErrors logged;
  {
    ErrorRecorder recorder(logged);
    test_body_run(kj::mv(body));
  }
  ::rust::Vec<::rust::String> result;
  for (auto& error: *logged.errors.lockExclusive()) {
    result.push_back(::rust::String(error.begin(), error.size()));
  }
  return result;
}

kj::Own<EagerTask> eagerly_evaluate(::rust::Box<LoopTask> task) {
  return kj::heap<EagerTask>(
      loop_task_run(kj::mv(task)).eagerlyEvaluate([](kj::Exception&& e) { KJ_LOG(ERROR, e); }));
}

}  // namespace workerd::server::test
