#include "memory-cache.h"

#include <workerd/rust/memory-cache/ffi/lib.rs.h>

namespace workerd::api {
namespace {

namespace rustCache = workerd::rust::memory_cache;

static rustCache::Limits toRustLimits(MemoryCacheLimits limits) {
  return {
    .max_keys = limits.maxKeys,
    .max_value_size = limits.maxValueSize,
    .max_total_value_size = limits.maxTotalValueSize,
  };
}

}  // namespace

struct MemoryCacheProvider::Impl {
  explicit Impl(MemoryCachePolicy policy)
      : cacheNamespace(rustCache::namespace_new(policy.maxTotalValueSize)) {}

  ::rust::Box<rustCache::Namespace> cacheNamespace;
};

MemoryCacheProvider::MemoryCacheProvider(): MemoryCacheProvider(MemoryCachePolicy{}) {}

MemoryCacheProvider::MemoryCacheProvider(MemoryCachePolicy policy): impl(kj::heap<Impl>(policy)) {}

MemoryCacheProvider::~MemoryCacheProvider() noexcept(false) = default;

::rust::Box<rustCache::Binding> MemoryCacheProvider::bindForRust(
    kj::Maybe<kj::StringPtr> cacheId, MemoryCacheLimits limits) const {
  ::rust::Str name;
  bool isPrivate = cacheId == kj::none;
  KJ_IF_SOME(id, cacheId) {
    name = ::rust::Str(id.begin(), id.size());
  }
  return impl->cacheNamespace->bind(name, isPrivate, toRustLimits(limits));
}

}  // namespace workerd::api
