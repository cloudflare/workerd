// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// What the Rust server tests (server-test.rs) need of C++: the KJ objects Rust can't implement,
// and the test runner's rule that a logged error fails the test. Bound in server-test/support.rs.
//
// Do not include workerd/server/server-test/support.rs.h here: it includes this header.

#include <workerd/rust/kj/ffi.h>
#include <workerd/server/factory/loop-io.h>

#include <rust/cxx.h>

#include <kj/async-io.h>
#include <kj/async.h>
#include <kj/compat/http.h>
#include <kj/timer.h>

namespace workerd::server::test {

struct LoopTask;
struct NetworkHost;
struct TestBody;

// The I/O a test's server runs on: a timer only the test moves, which is the server's monotonic
// clock too; a network whose every address is a name the server or the test listens on (through
// `NetworkHost`); entropy that is the same byte; and the disk as it was when the first `TestIo` was
// made, before any test changed the working directory. It is the `LoopIo` of the test's factories,
// which keep it alive.
class TestIo final: public LoopIo, private kj::EntropySource {
 public:
  explicit TestIo(::rust::Box<NetworkHost> host);
  ~TestIo() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(TestIo);

  // This object, as the `LoopIo` of a factory.
  kj::Rc<LoopIo> loopIo();

  FactoryIo get() override;

  kj::Promise<void> afterDelay(uint64_t seconds);

  // Jumps the timer to its next event. Returns false if there is none.
  bool advanceToNextEvent();

 private:
  class MockAddress;
  class MockNetwork;

  ::rust::Box<NetworkHost> host;
  kj::TimerImpl timer;
  kj::Own<kj::Network> network;

  void generate(kj::ArrayPtr<kj::byte> buffer) override;
};

kj::Rc<TestIo> test_io_new(::rust::Box<NetworkHost> host);
// Rust holds a `TestIo` while futures it made are pending, so it hands the object over shared; the
// object itself is never const.
kj::Rc<LoopIo> test_io_loop_io(const TestIo& io);
kj::Promise<void> test_io_after_delay(const TestIo& io, uint64_t seconds);
bool test_io_advance_to_next_event(const TestIo& io);

// `text`, a `Config` struct in Cap'n Proto's text format, as an encoded message (segment table,
// then segments, in 8-byte words). Initializes the autogates from the config's, as the process of
// `workerd serve` does.
::rust::Vec<uint64_t> parse_config(::rust::Str text);

// The two halves of a stream, for Rust's bindings of each (src/rust/kj/io.rs).
inline kj::AsyncInputStream& stream_input(kj::AsyncIoStream& stream) {
  return stream;
}
inline kj::AsyncOutputStream& stream_output(kj::AsyncIoStream& stream) {
  return stream;
}

// Runs `body` with an exception callback that records every ERROR (or FATAL) the thread logs, and
// those of the threads it starts, as the KJ test runner does; returns them. KJ_EXPECT and friends
// log at ERROR, as do the server and the factory on failures a test should notice.
::rust::Vec<::rust::String> run_test(::rust::Box<TestBody> body);

// `task`, polled by the event loop as the KJ promise it is (`eagerlyEvaluate()`) until the object
// is destroyed, which destroys `task`. A failure is logged as an ERROR.
class EagerTask {
 public:
  explicit EagerTask(kj::Promise<void> promise): promise(kj::mv(promise)) {}

 private:
  kj::Promise<void> promise;
};

kj::Own<EagerTask> eagerly_evaluate(::rust::Box<LoopTask> task);

}  // namespace workerd::server::test
