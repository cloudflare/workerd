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
#include <cstdint>

namespace workerd::server {

// Atomic test-clock offset in milliseconds, shared across all threads for one service name.
struct SharedClockSkew {
  mutable std::atomic<double> ms{0.0};
};

// Process-wide byte accounting bounding KV `BLOB_CACHE` fills across all worker threads.
// Tracks committed on-disk bytes separately from in-flight PUT reservations so the coordinator's
// periodic sweeper reconciles `committed` without dropping active PUT reservations or letting
// post-sweep PUT failures subtract bytes the sweep never counted.
struct SharedBlobCacheBytes {
  struct State {
    uint64_t committed = 0;
    uint64_t inFlight = 0;
  };
  mutable kj::MutexGuarded<State> state;

  bool tryReserve(uint64_t count, uint64_t maxBytes) const;
  void commit(uint64_t count) const;
  void release(uint64_t count) const;
  void reconcile(uint64_t committedBeforeScan, uint64_t diskBytes) const;
  uint64_t getCommitted() const;
  uint64_t getInFlight() const;
  uint64_t getTotal() const;
};

// Per-PUT reservation handle returned by `BundledProcess::tryReserveBlobCache`.
// Call `commit()` after a successful PUT or `release()` on failure; if the request is canceled
// before JS `finally` runs, the destructor releases the in-flight reservation on GC.
class BlobCacheReservation final: public jsg::Object {
 public:
  BlobCacheReservation(kj::Arc<SharedBlobCacheBytes> blobCacheBytes, uint64_t bytes)
      : blobCacheBytes(kj::mv(blobCacheBytes)),
        bytes(bytes) {}

  ~BlobCacheReservation() noexcept {
    release();
  }

  void commit() {
    if (active) {
      active = false;
      blobCacheBytes->commit(bytes);
    }
  }

  void release() {
    if (active) {
      active = false;
      blobCacheBytes->release(bytes);
    }
  }

  JSG_RESOURCE_TYPE(BlobCacheReservation) {
    JSG_METHOD(commit);
    JSG_METHOD(release);
  }

 private:
  kj::Arc<SharedBlobCacheBytes> blobCacheBytes;
  uint64_t bytes;
  bool active = true;
};

// Process-wide state shared by bundled server Workers across worker threads in --multithreaded
// mode: one process UUID, a per-service atomic test-clock skew in milliseconds, and shared byte
// accounting for KV `BLOB_CACHE` admission.
class BundledProcessState final {
 public:
  BundledProcessState();
  KJ_DISALLOW_COPY_AND_MOVE(BundledProcessState);

  kj::StringPtr getProcessId() const {
    return processId;
  }

  kj::Arc<SharedClockSkew> getClockSkew(kj::StringPtr serviceName) const;

  kj::Arc<SharedBlobCacheBytes> getBlobCacheBytesHandle() const {
    return blobCacheBytes.addRef();
  }

  bool tryReserveBlobCache(uint64_t bytes, uint64_t maxBytes) const {
    return blobCacheBytes->tryReserve(bytes, maxBytes);
  }

  void commitBlobCache(uint64_t bytes) const {
    blobCacheBytes->commit(bytes);
  }

  void releaseBlobCache(uint64_t bytes) const {
    blobCacheBytes->release(bytes);
  }

  void reconcileBlobCacheBytes(uint64_t committedBeforeScan, uint64_t diskBytes) const {
    blobCacheBytes->reconcile(committedBeforeScan, diskBytes);
  }

  uint64_t getCommittedBlobCacheBytes() const {
    return blobCacheBytes->getCommitted();
  }

  uint64_t getInFlightBlobCacheBytes() const {
    return blobCacheBytes->getInFlight();
  }

  uint64_t getBlobCacheBytes() const {
    return blobCacheBytes->getTotal();
  }

 private:
  kj::String processId;
  kj::MutexGuarded<kj::HashMap<kj::String, kj::Arc<SharedClockSkew>>> clockSkews;
  kj::Arc<SharedBlobCacheBytes> blobCacheBytes;
};

// Resolved per-service handle into `BundledProcessState`, passed to `WorkerdApi` and
// `WorkerdApi::newWorkerdModuleRegistry` when a Worker loads at least one bundled module (or uses a
// module fallback service that may load bundled modules dynamically).
struct BundledProcessConfig {
  kj::String processId;
  kj::Arc<SharedClockSkew> clockSkew;
  kj::Arc<SharedBlobCacheBytes> blobCacheBytes;

  BundledProcessConfig clone() const {
    return BundledProcessConfig{
      .processId = kj::str(processId),
      .clockSkew = clockSkew.addRef(),
      .blobCacheBytes = blobCacheBytes.addRef(),
    };
  }
};

// Default export of the synthetic `workerd:bundled` module, available only to Workers that include
// a `Worker.Module.bundled` module.
class BundledProcess final: public jsg::Object {
 public:
  BundledProcess(kj::String processId,
      kj::Arc<SharedClockSkew> clockSkew,
      kj::Arc<SharedBlobCacheBytes> blobCacheBytes)
      : processId(kj::mv(processId)),
        clockSkew(kj::mv(clockSkew)),
        blobCacheBytes(kj::mv(blobCacheBytes)) {}

  kj::StringPtr getProcessId() {
    return processId;
  }

  double getClockSkew() {
    return clockSkew->ms.load(std::memory_order_relaxed);
  }

  void advanceClock(double deltaMs);
  kj::Maybe<jsg::Ref<BlobCacheReservation>> tryReserveBlobCache(
      jsg::Lock& js, double bytes, double maxBytes);

  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override;

  JSG_RESOURCE_TYPE(BundledProcess) {
    JSG_READONLY_PROTOTYPE_PROPERTY(processId, getProcessId);
    JSG_READONLY_PROTOTYPE_PROPERTY(clockSkew, getClockSkew);
    JSG_METHOD(advanceClock);
    JSG_METHOD(tryReserveBlobCache);
  }

 private:
  kj::String processId;
  kj::Arc<SharedClockSkew> clockSkew;
  kj::Arc<SharedBlobCacheBytes> blobCacheBytes;
};

}  // namespace workerd::server

#define EW_BUNDLED_PROCESS_ISOLATE_TYPES                                                           \
  workerd::server::BundledProcess, workerd::server::BlobCacheReservation
