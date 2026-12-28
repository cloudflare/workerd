// Tests of the trace spans that MemoryCache.read() and delete() record. The storage and
// coordination logic is covered by the tests of src/rust/memory-cache, and the JavaScript API by
// api/tests/memory-cache-test.js.

#include "memory-cache.h"

#include <workerd/api/memory-cache-api/ffi.rs.h>
#include <workerd/io/trace.h>
#include <workerd/rust/jsg/ffi-inl.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/thread-scopes.h>

#include <kj/test.h>

namespace workerd::api {
namespace {

static MemoryCacheLimits testLimits() {
  return {
    .maxKeys = 100,
    .maxValueSize = 1024,
    .maxTotalValueSize = 10240,
  };
}

// Runs a request of `script`, which reads `globalThis.CACHE`, a MemoryCache with `limits` over a
// private cache, and returns the spans it records in the order they open, each as
// "name <- parent: key=type:value ...". The order spans end in depends on when the reactions that
// hold them are released, so it is not recorded. Runs in predictable mode, in which overwriting a
// span's tag logs an error, which fails the test. It logs only the first overwrite in the
// process, so no test here may overwrite one.
kj::Array<kj::String> recordSpans(kj::StringPtr script, MemoryCacheLimits limits) {
  setPredictableModeForTest();
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setMemoryCacheDelete(true);
  auto records = kj::rc<RecordedSpans>();
  TestFixture fixture({
    .featureFlags = flags.asReader(),
    .mainModuleSource = script,
    .requestObserverFactory = records->requestObserverFactory(),
  });
  MemoryCacheProvider provider;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto cache = jsg::check(::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(
        memory_cache_new(env.isolate, provider.bindForRust(kj::none, limits))));
    jsg::check(
        env.js.v8Context()->Global()->Set(env.js.v8Context(), env.js.str("CACHE"_kj), cache));
  });
  auto response = fixture.runRequest(kj::HttpMethod::GET, "http://worker/"_kj, ""_kj);
  KJ_EXPECT(response.statusCode == 200, response.body);
  return KJ_MAP(span, records->spans) {
    return kj::str(span.name, " <- ", records->parentName(span), ": ",
        span.ended ? span.tags.asPtr() : "(open)"_kj);
  };
}

// The memory_cache_* spans of `script`.
kj::Array<kj::String> memoryCacheSpans(kj::StringPtr script, MemoryCacheLimits limits) {
  kj::Vector<kj::String> result;
  for (auto& span: recordSpans(script, limits)) {
    if (span.startsWith("memory_cache")) result.add(kj::mv(span));
  }
  return result.releaseAsArray();
}

KJ_TEST("a fallback whose result is rejected is tagged as failed, without overwriting a tag") {
  auto spans = memoryCacheSpans(R"SCRIPT(
      export default {
        async fetch() {
          const settle = (promise) => promise.then(() => {}, () => {});
          await settle(globalThis.CACHE.read("nan", () => ({ value: 1, expiration: NaN })));
          await settle(globalThis.CACHE.read("function", () => ({ value: () => {} })));
          return new Response("ok");
        }
      };
    )SCRIPT"_kj,
      testLimits());

  kj::Vector<kj::StringPtr> fallbacks;
  for (auto& span: spans) {
    if (span.startsWith("memory_cache_fallback ")) fallbacks.add(span);
  }
  KJ_ASSERT(fallbacks.size() == 2, kj::strArray(spans, "\n"));
  KJ_EXPECT(fallbacks[0] ==
          "memory_cache_fallback <- memory_cache_read: "
          "fallback_error=str:TypeError: Expiration time must not be NaN. "
          "fallback_result_size=float:4 fallback_success=bool:false key=str:nan",
      fallbacks[0]);
  KJ_EXPECT(fallbacks[1].startsWith("memory_cache_fallback <- memory_cache_read: fallback_error="),
      fallbacks[1]);
  KJ_EXPECT(fallbacks[1].endsWith(" fallback_success=bool:false key=str:function"), fallbacks[1]);
}

KJ_TEST("reads and deletes record their spans") {
  // Reads that take every path of read(), with and without a fallback, fill the cache past its
  // limits and produce a value that cannot be serialized, then deletes of a cached key and of one
  // never cached. The fallbacks of a key's reads are coalesced: the second read of "b" waits for
  // the first, and the second of "c" runs its own once the first's fails.
  auto spans = memoryCacheSpans(R"SCRIPT(
      export default {
        async fetch() {
          const cache = globalThis.CACHE;
          const settle = (promise) => promise.then(() => {}, () => {});

          await cache.read("missing");
          await cache.read("a", async () => ({ value: "x".repeat(10) }));
          await cache.read("a");
          await cache.read("a", () => { throw new Error("unused"); });

          const leader = cache.read("b", async () => ({ value: 1, expiration: Date.now() + 1e6 }));
          const waiter = cache.read("b", () => ({ value: 2 }));
          await Promise.all([leader, waiter]);

          const failing = cache.read("c", async () => { throw new Error("boom"); });
          const promoted = cache.read("c", () => ({ value: "second" }));
          await settle(failing);
          await promoted;

          await settle(cache.read("d", () => { throw new TypeError("sync"); }));
          await settle(cache.read("e", () => ({ value: 1, expiration: NaN })));
          await settle(cache.read("f", () => Promise.reject("not an error")));
          await settle(cache.read("g", () => ({ value: "y".repeat(100) })));
          await settle(cache.read("h", () => ({ value: 1, expiration: 0 })));
          await settle(cache.read("j", () => ({ value: Symbol("s") })));
          await settle(cache.read("k", () => ({ value: { get x() { throw new RangeError("getter"); } } })));
          await settle(cache.read("l", () => 42));
          await settle(cache.read("n", () => ({ get value() { throw new Error("result getter"); } })));
          await cache.read("i", () => ({ value: "evicts a" }));

          cache.delete("i");
          cache.delete("never cached");
          await cache.read("i");
          return new Response("ok");
        }
      };
    )SCRIPT"_kj,
      {
        .maxKeys = 3,
        .maxValueSize = 64,
        .maxTotalValueSize = 1024,
      });

  // Each read records two memory_cache_read spans: its own, and the span of user tracing, which
  // has no tags.
  kj::StringPtr expected[] = {
    "memory_cache_read <- request: cache_entry_count=float:0 cache_hit=bool:false "
    "cache_total_size=float:0 memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_read <- request: cache_entry_count=float:0 cache_hit=bool:false "
    "cache_total_size=float:0 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_result_size=float:14 "
    "fallback_success=bool:true has_expiration=bool:false key=str:a waiters_notified=float:0"_kj,
    "memory_cache_write <- request: cache_entry_count_after=float:1 "
    "cache_total_size_after=float:14 evictions_triggered=float:0 has_expiration=bool:false "
    "is_update=bool:false key=str:a value_size=float:14 write_success=bool:true"_kj,
    "memory_cache_read <- request: cache_entry_count=float:1 cache_hit=bool:true "
    "cache_total_size=float:14 entry_size=float:14 memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_read <- request: cache_entry_count=float:1 cache_hit=bool:true "
    "cache_total_size=float:14 entry_size=float:14 memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_read <- request: cache_entry_count=float:1 cache_hit=bool:false "
    "cache_total_size=float:14 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_read <- request: cache_hit=bool:false coalesced_request=bool:true "
    "entry_size=float:4 fallback_cache_hit=bool:true inflight_waiters_count=float:1 "
    "memory_cache_lock_wait_time_ns=int:0 waiting_on_inflight=bool:true"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_coalesce_wait <- memory_cache_read: key=str:b waiters_ahead=float:0"_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_result_size=float:4 "
    "fallback_success=bool:true has_expiration=bool:true key=str:b waiters_notified=float:1"_kj,
    "memory_cache_write <- request: cache_entry_count_after=float:2 "
    "cache_total_size_after=float:18 evictions_triggered=float:0 has_expiration=bool:true "
    "is_update=bool:false key=str:b value_size=float:4 write_success=bool:true"_kj,
    "memory_cache_read <- request: cache_entry_count=float:2 cache_hit=bool:false "
    "cache_total_size=float:18 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_read <- request: cache_hit=bool:false coalesced_request=bool:true "
    "inflight_waiters_count=float:1 memory_cache_lock_wait_time_ns=int:0 "
    "waiting_on_inflight=bool:true"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_coalesce_wait <- memory_cache_read: key=str:c waiters_ahead=float:0"_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:Error: boom "
    "fallback_success=bool:false key=str:c"_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_result_size=float:10 "
    "fallback_success=bool:true has_expiration=bool:false key=str:c waiters_notified=float:0"_kj,
    "memory_cache_write <- request: cache_entry_count_after=float:3 "
    "cache_total_size_after=float:28 evictions_triggered=float:0 has_expiration=bool:false "
    "is_update=bool:false key=str:c value_size=float:10 write_success=bool:true"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:TypeError: sync "
    "fallback_success=bool:false key=str:d"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:TypeError: Expiration time "
    "must not be NaN. fallback_result_size=float:4 fallback_success=bool:false key=str:e"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:not an error "
    "fallback_success=bool:false key=str:f"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_result_size=float:104 "
    "fallback_success=bool:true has_expiration=bool:false key=str:g waiters_notified=float:0"_kj,
    "memory_cache_write <- request: has_expiration=bool:false key=str:g max_value_size=float:64 "
    "rejection_reason=str:value_too_large value_size=float:104 write_rejected=bool:true"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_result_size=float:4 "
    "fallback_success=bool:true has_expiration=bool:true key=str:h waiters_notified=float:0"_kj,
    "memory_cache_write <- request: has_expiration=bool:true key=str:h "
    "rejection_reason=str:already_expired value_size=float:4 write_rejected=bool:true"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:DataCloneError: failed to "
    "serialize symbol fallback_success=bool:false key=str:j"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:RangeError: getter "
    "fallback_success=bool:false key=str:k"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:TypeError: Callback "
    "returned incorrect type; expected 'Promise' fallback_success=bool:false key=str:l"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_error=str:Error: result getter "
    "fallback_success=bool:false key=str:n"_kj,
    "memory_cache_read <- request: cache_entry_count=float:3 cache_hit=bool:false "
    "cache_total_size=float:28 coalesced_request=bool:false initiating_fallback=bool:true "
    "memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
    "memory_cache_fallback <- memory_cache_read: fallback_result_size=float:12 "
    "fallback_success=bool:true has_expiration=bool:false key=str:i waiters_notified=float:0"_kj,
    "memory_cache_write <- request: cache_entry_count_after=float:3 "
    "cache_total_size_after=float:26 evictions_triggered=float:1 has_expiration=bool:false "
    "is_update=bool:false key=str:i value_size=float:12 write_success=bool:true"_kj,
    "memory_cache_eviction <- request: cache_entries_before=float:3 cache_size_before=float:28 "
    "evicted_key=str:a evicted_size=float:14 eviction_reason=str:lru"_kj,
    "memory_cache_delete <- request: delete_completed=bool:true key=str:i"_kj,
    "memory_cache_delete <- request: delete_completed=bool:true key=str:never cached"_kj,
    "memory_cache_read <- request: cache_entry_count=float:2 cache_hit=bool:false "
    "cache_total_size=float:14 memory_cache_lock_wait_time_ns=int:0"_kj,
    "memory_cache_read <- request: "_kj,
  };
  auto describe = [&]() { return kj::str("actual:\n", kj::strArray(spans, "\n")); };
  KJ_ASSERT(spans.size() == kj::size(expected), describe());
  for (auto i: kj::indices(spans)) {
    KJ_EXPECT(spans[i] == expected[i], i, describe());
  }
}

KJ_TEST("the spans of a fallback that never settles end with its request") {
  // V8 owns the continuations attached to the fallback's Promise, and destroys them only when it
  // collects them, which the fixture does not do on its own.
  auto spans = memoryCacheSpans(R"SCRIPT(
      export default {
        async fetch() {
          let fallbackStarted;
          const started = new Promise(resolve => fallbackStarted = resolve);
          globalThis.CACHE.read("key", () => {
            fallbackStarted();
            return new Promise(() => {});
          });
          await started;
          return new Response("ok");
        }
      };
    )SCRIPT"_kj,
      testLimits());
  for (auto& span: spans) {
    KJ_EXPECT(!span.endsWith("(open)"), span);
  }
  for (auto name: {"memory_cache_read <- "_kj, "memory_cache_fallback <- "_kj}) {
    bool found = false;
    for (auto& span: spans) {
      found = found || span.startsWith(name);
    }
    KJ_EXPECT(found, name, kj::strArray(spans, "\n"));
  }
}

}  // namespace
}  // namespace workerd::api
