#pragma once

#include <rust/cxx.h>

#include <kj/common.h>
#include <kj/memory.h>
#include <kj/string.h>

namespace workerd::rust::memory_cache {
struct Binding;
}  // namespace workerd::rust::memory_cache

namespace workerd::api {

// The MemoryCache mechanism is an in-process, memory-resident data cache that
// can be configured for workers. A single cache instance can be unique to an
// individual worker or shared across multiple workers / isolates.
//
// The cache storage and singleflight coordination live in the Rust crate at
// src/rust/memory-cache, and the JavaScript MemoryCache class of a binding in
// src/workerd/api/memory-cache-api. C++ owns the caches of a process through
// the MemoryCacheProvider here, and binds each binding's cache with it.

// Limits suggested by a single binding. Bindings that share a cache each
// contribute their limits; the effective limits are the component-wise maximum
// over all live bindings, capped by the provider's MemoryCachePolicy.
struct MemoryCacheLimits {
  // The maximum number of keys that may exist within the cache at the same
  // time. The cache size grows at least linearly in the number of entries.
  uint32_t maxKeys;

  // The maximum size of each individual value, when serialized.
  uint32_t maxValueSize;

  // The maximum sum of all stored values. This is essentially the cache size,
  // except that it only includes the sizes of the values and does not account
  // for keys and the overhead of the data structures themselves.
  uint64_t maxTotalValueSize;
};

// Process-wide policy applied on top of the limits suggested by bindings.
struct MemoryCachePolicy {
  // Upper bound for the effective maxTotalValueSize of every cache owned by the
  // provider, regardless of what the bindings request.
  kj::Maybe<uint64_t> maxTotalValueSize;
};

// Owns the namespace of caches for one process (or one sandbox). Caches with
// the same id are shared between all bindings that request them; bindings
// without an id get a private cache. The provider only has to outlive the
// calls to bindForRust(): the returned binding keeps its cache alive by
// itself, so it is safe to destroy the provider while bindings still exist.
// TODO(later): It may be worth considering some kind of metrics observer for the provider
// that can be passed along to the individual cache instances so we can monitor just how much
// the in memory cache is being used.
class MemoryCacheProvider {
 public:
  MemoryCacheProvider();
  explicit MemoryCacheProvider(MemoryCachePolicy policy);
  KJ_DISALLOW_COPY_AND_MOVE(MemoryCacheProvider);
  ~MemoryCacheProvider() noexcept(false);

  ::rust::Box<::workerd::rust::memory_cache::Binding> bindForRust(
      kj::Maybe<kj::StringPtr> cacheId, MemoryCacheLimits limits) const;

 private:
  struct Impl;
  kj::Own<Impl> impl;
};

}  // namespace workerd::api
