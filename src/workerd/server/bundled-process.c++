// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "bundled-process.h"

#include <workerd/util/uuid.h>

#include <cmath>

namespace workerd::server {

namespace {
// 2^53 - 1: largest integer representable exactly as an IEEE-754 double (JS Number.MAX_SAFE_INTEGER).
constexpr double MAX_SAFE_INTEGER = 9007199254740991.0;

uint64_t saturatingAdd(uint64_t a, uint64_t b) {
  return a <= UINT64_MAX - b ? a + b : UINT64_MAX;
}
}  // namespace

bool SharedBlobCacheBytes::tryReserve(uint64_t count, uint64_t maxBytes) const {
  if (count == 0) {
    return true;
  }
  if (count > maxBytes) {
    return false;
  }
  auto lock = state.lockExclusive();
  if (saturatingAdd(lock->committed, lock->inFlight) > maxBytes - count) {
    return false;
  }
  lock->inFlight += count;
  return true;
}

void SharedBlobCacheBytes::commit(uint64_t count) const {
  if (count == 0) {
    return;
  }
  auto lock = state.lockExclusive();
  lock->inFlight = lock->inFlight > count ? lock->inFlight - count : 0;
  lock->committed = saturatingAdd(lock->committed, count);
}

void SharedBlobCacheBytes::release(uint64_t count) const {
  if (count == 0) {
    return;
  }
  auto lock = state.lockExclusive();
  lock->inFlight = lock->inFlight > count ? lock->inFlight - count : 0;
}

void SharedBlobCacheBytes::reconcile(uint64_t committedBeforeScan, uint64_t diskBytes) const {
  auto lock = state.lockExclusive();
  // Preserve any PUTs that committed after the scan started (conservative: never under-counts),
  // while leaving active `inFlight` reservations untouched.
  uint64_t concurrentCommits =
      lock->committed > committedBeforeScan ? lock->committed - committedBeforeScan : 0;
  lock->committed = saturatingAdd(diskBytes, concurrentCommits);
}

uint64_t SharedBlobCacheBytes::getCommitted() const {
  return state.lockExclusive()->committed;
}

uint64_t SharedBlobCacheBytes::getInFlight() const {
  return state.lockExclusive()->inFlight;
}

uint64_t SharedBlobCacheBytes::getTotal() const {
  auto lock = state.lockExclusive();
  return saturatingAdd(lock->committed, lock->inFlight);
}

BundledProcessState::BundledProcessState()
    : processId(randomUUID(kj::none)),
      blobCacheBytes(kj::arc<SharedBlobCacheBytes>()) {}

kj::Arc<SharedClockSkew> BundledProcessState::getClockSkew(kj::StringPtr serviceName) const {
  auto lock = clockSkews.lockExclusive();
  KJ_IF_SOME(existing, lock->find(serviceName)) {
    return existing.addRef();
  }
  auto skew = kj::arc<SharedClockSkew>();
  auto copy = skew.addRef();
  lock->insert(kj::str(serviceName), kj::mv(skew));
  return copy;
}

void BundledProcess::advanceClock(double deltaMs) {
  JSG_REQUIRE(
      std::isfinite(deltaMs), RangeError, "clock advance must be a finite number of milliseconds");
  double expected = clockSkew->ms.load(std::memory_order_relaxed);
  double desired = 0.0;
  do {
    desired = expected + deltaMs;
    JSG_REQUIRE(std::isfinite(desired), RangeError, "clock skew overflow");
  } while (!clockSkew->ms.compare_exchange_weak(
      expected, desired, std::memory_order_relaxed, std::memory_order_relaxed));
}

kj::Maybe<jsg::Ref<BlobCacheReservation>> BundledProcess::tryReserveBlobCache(
    jsg::Lock& js, double bytes, double maxBytes) {
  if (!std::isfinite(bytes) || !std::isfinite(maxBytes) || bytes < 0.0 || maxBytes < 0.0 ||
      bytes > MAX_SAFE_INTEGER || maxBytes > MAX_SAFE_INTEGER || bytes > maxBytes) {
    return kj::none;
  }
  uint64_t count = static_cast<uint64_t>(bytes);
  if (!blobCacheBytes->tryReserve(count, static_cast<uint64_t>(maxBytes))) {
    return kj::none;
  }
  return js.alloc<BlobCacheReservation>(blobCacheBytes.addRef(), count);
}

kj::Maybe<kj::Own<jsg::Wrappable>> BundledProcess::snapshotClone() const {
  return ownAsWrappable(kj::refcounted<BundledProcess>(
      kj::str(processId), clockSkew.addRef(), blobCacheBytes.addRef()));
}

}  // namespace workerd::server
