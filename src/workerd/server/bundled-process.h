// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>

#include <kj/map.h>
#include <kj/mutex.h>
#include <kj/refcount.h>
#include <kj/string.h>

#include <atomic>

namespace workerd::server {

// Atomic test-clock offset in milliseconds, shared across all threads for one service name.
struct SharedClockSkew {
  mutable std::atomic<double> ms{0.0};
};

// Process-wide state shared by bundled server Workers across worker threads in --multithreaded
// mode: one process UUID and a per-service atomic test-clock skew in milliseconds.
class BundledProcessState final {
 public:
  BundledProcessState();
  KJ_DISALLOW_COPY_AND_MOVE(BundledProcessState);

  kj::StringPtr getProcessId() const {
    return processId;
  }

  kj::Arc<SharedClockSkew> getClockSkew(kj::StringPtr serviceName) const;

 private:
  kj::String processId;
  kj::MutexGuarded<kj::HashMap<kj::String, kj::Arc<SharedClockSkew>>> clockSkews;
};

// Resolved per-service handle into `BundledProcessState`, passed to `WorkerdApi` and
// `WorkerdApi::newWorkerdModuleRegistry` when a Worker loads at least one bundled module (or uses a
// module fallback service that may load bundled modules dynamically).
struct BundledProcessConfig {
  kj::String processId;
  kj::Arc<SharedClockSkew> clockSkew;

  BundledProcessConfig clone() const {
    return BundledProcessConfig{
      .processId = kj::str(processId),
      .clockSkew = clockSkew.addRef(),
    };
  }
};

// Default export of the synthetic `workerd:bundled` module, available only to Workers that include
// a `Worker.Module.bundled` module.
class BundledProcess final: public jsg::Object {
 public:
  BundledProcess(kj::String processId, kj::Arc<SharedClockSkew> clockSkew)
      : processId(kj::mv(processId)),
        clockSkew(kj::mv(clockSkew)) {}

  kj::StringPtr getProcessId() {
    return processId;
  }

  double getClockSkew() {
    return clockSkew->ms.load(std::memory_order_relaxed);
  }

  void advanceClock(double deltaMs);

  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override;

  JSG_RESOURCE_TYPE(BundledProcess) {
    JSG_READONLY_PROTOTYPE_PROPERTY(processId, getProcessId);
    JSG_READONLY_PROTOTYPE_PROPERTY(clockSkew, getClockSkew);
    JSG_METHOD(advanceClock);
  }

 private:
  kj::String processId;
  kj::Arc<SharedClockSkew> clockSkew;
};

}  // namespace workerd::server

#define EW_BUNDLED_PROCESS_ISOLATE_TYPES workerd::server::BundledProcess
