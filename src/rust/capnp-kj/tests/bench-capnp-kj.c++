// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What capnp-kj adds to a call, and what copying a message costs on its own.
//
// * "call": `TestEcho.bounce()` returns the bytes it was sent, between each pair of C++ and Rust
//   client and server, on one KJ event loop. C++ to C++ is the baseline; the other pairs add the
//   bridge, including its copy of params and results on each crossing.
// * "copy": the bridge's copy alone, of a message holding that many bytes.

#include <workerd/rust/capnp-kj/ffi.h>
#include <workerd/rust/capnp-kj/tests/ffi.rs.h>
#include <workerd/tests/bench-tools.h>

#include <kj-rs/kj-rs.h>
#include <rust/capnp-kj/tests/test.capnp.h>

#include <capnp/capability.h>
#include <capnp/message.h>
#include <kj/async.h>

namespace workerd::rust::capnp_kj::test {
namespace {

// Calls are made in batches so that entering Rust from C++ once per batch doesn't count as part
// of a call.
constexpr uint32_t CALLS_PER_ITERATION = 64;

const auto SIZES = {0, 1024, 16 * 1024, 256 * 1024};

class CxxBounce final: public TestEcho::Server {
 public:
  kj::Promise<void> bounce(BounceContext context) override {
    context.getResults().setData(context.getParams().getData());
    return kj::READY_NOW;
  }
};

enum class Side { CXX, RUST };

TestEcho::Client newServer(Side side) {
  if (side == Side::CXX) {
    return kj::heap<CxxBounce>();
  }
  return capnp_kj::clientFromRust<TestEcho>(new_echo_server(""));
}

kj::Promise<void> cxxBounceN(
    TestEcho::Client client, kj::ArrayPtr<const kj::byte> data, uint32_t count) {
  for (auto i KJ_UNUSED: kj::zeroTo(count)) {
    auto request = client.bounceRequest();
    request.setData(data);
    auto response = co_await request.send();
    KJ_ASSERT(response.getData().size() == data.size());
  }
}

// Calls sampled for allocation counts. Fewer than CALLS_PER_ITERATION, because sampling every
// allocation is slow; entering Rust once per batch is still spread over several calls.
constexpr uint32_t CALLS_PER_ALLOCATION_SAMPLE = 8;

void benchCall(benchmark::State& state, Side client, Side server) {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto size = static_cast<size_t>(state.range(0));
  auto data = kj::heapArray<kj::byte>(size);
  data.asPtr().fill(0x5a);
  auto target = newServer(server);

  auto batch = [&](uint32_t count) {
    if (client == Side::CXX) {
      cxxBounceN(target, data, count).wait(waitScope);
    } else {
      rust_bounce_n(capnp_kj::clientToRust(target), size, count).wait(waitScope);
    }
  };
  for (auto _: state) {
    batch(CALLS_PER_ITERATION);
  }
  state.counters["per_call"] = benchmark::Counter(CALLS_PER_ITERATION,
      benchmark::Counter::kIsIterationInvariantRate | benchmark::Counter::kInvert);

  // Allocations per call, only for empty payloads, where the bridge's fixed costs show.
  if (size == 0) {
    workerd::bench::recordAllocationStats(state, [&]() { batch(CALLS_PER_ALLOCATION_SAMPLE); });
    for (auto name: {"native_allocs/op", "native_bytes/op"}) {
      auto it = state.counters.find(name);
      if (it != state.counters.end()) {
        it->second.value /= CALLS_PER_ALLOCATION_SAMPLE;
      }
    }
  }
}

void benchCopy(benchmark::State& state) {
  auto size = static_cast<size_t>(state.range(0));
  capnp::MallocMessageBuilder source;
  auto data = kj::heapArray<kj::byte>(size);
  data.asPtr().fill(0x5a);
  source.initRoot<TestEcho::BounceParams>().setData(data);
  auto root = source.getRoot<capnp::AnyPointer>().asReader();

  for (auto _: state) {
    auto copy = CxxMessage::copy(root);
    benchmark::DoNotOptimize(copy->getSegment().begin());
  }
}

void addSizes(benchmark::Benchmark* bench) {
  for (auto size: SIZES) {
    bench->Arg(size);
  }
  bench->Unit(benchmark::kNanosecond);
}

BENCHMARK_CAPTURE(benchCall, cxx_to_cxx, Side::CXX, Side::CXX)->Apply(addSizes);
BENCHMARK_CAPTURE(benchCall, cxx_to_rust, Side::CXX, Side::RUST)->Apply(addSizes);
BENCHMARK_CAPTURE(benchCall, rust_to_cxx, Side::RUST, Side::CXX)->Apply(addSizes);
BENCHMARK_CAPTURE(benchCall, rust_to_rust, Side::RUST, Side::RUST)->Apply(addSizes);
BENCHMARK(benchCopy)->Apply(addSizes);

// The same copy into a message with MallocMessageBuilder's default first segment, 1024 zeroed
// words, for comparison with benchCopy, whose CxxMessage::copy() sizes the segment to fit.
void benchDefaultCopy(benchmark::State& state) {
  auto size = static_cast<size_t>(state.range(0));
  capnp::MallocMessageBuilder source;
  auto data = kj::heapArray<kj::byte>(size);
  data.asPtr().fill(0x5a);
  source.initRoot<TestEcho::BounceParams>().setData(data);
  auto root = source.getRoot<capnp::AnyPointer>().asReader();

  for (auto _: state) {
    capnp::MallocMessageBuilder copy;
    copy.setRoot(root);
    benchmark::DoNotOptimize(copy.getSegmentsForOutput().begin());
  }
}

BENCHMARK(benchDefaultCopy)->Apply(addSizes);

}  // namespace
}  // namespace workerd::rust::capnp_kj::test
