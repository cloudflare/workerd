// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "bundled-process.h"

#include <workerd/util/uuid.h>

#include <cmath>

namespace workerd::server {

BundledProcessState::BundledProcessState(): processId(randomUUID(kj::none)) {}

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

kj::Maybe<kj::Own<jsg::Wrappable>> BundledProcess::snapshotClone() const {
  return ownAsWrappable(kj::refcounted<BundledProcess>(kj::str(processId), clockSkew.addRef()));
}

}  // namespace workerd::server
