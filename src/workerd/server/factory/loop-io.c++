// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "loop-io.h"

#include <workerd/util/entropy.h>

#include <kj-rs-io/async-io.h>
#include <kj-rs-tokio/tokio-event-port.h>

#include <kj/compat/http.h>
#include <kj/filesystem.h>
#include <kj/time.h>

namespace workerd::server {
namespace {

class EntropySourceImpl final: public kj::EntropySource {
 public:
  void generate(kj::ArrayPtr<kj::byte> buffer) override {
    getEntropy(buffer);
  }
};

// Members are declared in construction order, which is the reverse of destruction.
class LoopIoImpl final: public LoopIo {
 public:
  explicit LoopIoImpl(kj_rs_tokio::TokioAsyncIoContext& loop)
      : timer(loop.getTimer()),
        monotonicClock(kj::systemPreciseMonotonicClock()),
        provider(loop.getTimer()) {}

  FactoryIo get() override {
    return FactoryIo{
      .timer = timer,
      .monotonicClock = monotonicClock,
      .network = provider.getNetwork(),
      .entropySource = entropySource,
      .fs = *fs,
    };
  }

 private:
  kj::Own<kj::Filesystem> fs = kj::newDiskFilesystem();
  EntropySourceImpl entropySource;
  kj::Timer& timer;
  // The loop's monotonic clock, consistent with `timer`.
  const kj::MonotonicClock& monotonicClock;
  // The tokio-backed kj::Network over the loop.
  kj_rs_io::TokioAsyncIoProvider provider;
};

class BorrowedLoopIo final: public LoopIo {
 public:
  explicit BorrowedLoopIo(FactoryIo io): io(io) {}

  FactoryIo get() override {
    return io;
  }

 private:
  FactoryIo io;
};

}  // namespace

kj::Rc<LoopIo> LoopIo::borrow(FactoryIo io) {
  return kj::rc<BorrowedLoopIo>(io);
}

kj::Rc<LoopIo> LoopIo::start(kj_rs_tokio::TokioAsyncIoContext& loop) {
  return kj::rc<LoopIoImpl>(loop);
}

}  // namespace workerd::server
