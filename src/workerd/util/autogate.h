// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
#pragma once

#include <workerd/util/strong-bool.h>

#include <capnp/blob.h>
#include <capnp/list.h>
#include <kj/common.h>
#include <kj/string.h>

#include <initializer_list>

namespace workerd::util {

// --------------------------------------------------------------------------------------
// Autogates enable gradual rollout of risky code changes independent of full
// binary releases. Unlike compatibility flags (see src/workerd/io/compatibility-date.capnp),
// autogates are not intended to be used for long-term feature gating. Instead, autogates
// are temporary gates that can be toggled on/off via internal tooling during rollout,
// then removed once the change is stable.
//
// Use an autogate when:
// - Rolling out a risky internal change gradually.
// - You need a kill switch during rollout because the change is risky.
//
// An autogate will never be used to gate a feature permanently. An autogate
// never becomes a compatibility flag.
//
// To add a new autogate:
//
// 1. Add the enum key to WORKERD_AUTOGATES.
//    Use the `SCREAMING_SNAKE_CASE` naming convention for the enum value.
//    The `kebab-case` string will be automatically derived from the enum value.
//    For example, `AutogateKey::MY_NEW_FEATURE` will be mapped to the string
//    `my-new-feature`. At runtime, the full autogate name will expand to
//    `workerd-autogate-my-new-feature`.
// 2. Guard your code with Autogate::isEnabled(AutogateKey::YOUR_GATE_KEY).
//
// Testing autogated code paths:
//
// 1. There is an automatic `@all-autogates` test variant that enables all gates.
// 2. In a C++ test file, you can enable specific gates by calling
//    Autogate::initAutogateNamesForTest() in the test's main() function.
//    You can disable using Autogate::deinitAutogate() in the test teardown.
// 3. In a wd-test test file, you can enable specific gates using the autogates
//    config option in the test's config file.
// 4. You can set the `WORKERD_ALL_AUTOGATES=1` environment variable to enable
//    all gates for a test run.
// 5. `WORKERD_ALL_AUTOGATES_EXCEPT`, a comma-separated list of gate names
//    without the `workerd-autogate-` prefix, leaves those gates off whenever
//    all gates are enabled, by the variable above or by the `--all-autogates`
//    flag. The test macros' `all_autogates_variant_excludes` sets it, so that
//    a target's `@all-autogates` variant runs every other gate. An unknown
//    name ends the process as it starts.
// 6. In a Rust test, `jsg_test::set_autogates(&["my-new-feature"])` configures exactly the
//    named gates for as long as the returned guard lives.
//
// Removing the gate after rollout:
//
// Once the change is verified to be stable, the autogate, and the old code path
// being guarded, should be removed.
//
// 1. Remove the enum value from WORKERD_AUTOGATES.
// 2. Remove the Autogate::isEnabled() checks, keeping only the new code path.
//    For example, if you have code like:
//    if (Autogate::isEnabled(AutogateKey::MY_NEW_FEATURE)) {
//      // new code path
//    } else {
//      // old code path
//    }
//    You should remove the if/else and keep only the new code path.

// --------------------------------------------------------------------------------------
// clang-format off
#define WORKERD_AUTOGATES(V)                                                                       \
  V(TEST_WORKERD)                                                                                  \
  V(V8_FAST_API)                                                                                   \
  /* Enable refactor used to consolidate the different tail worker stream implementations. */      \
  V(TAIL_STREAM_REFACTOR)                                                                          \
  /* When enabled, reject startTls calls that pass the expectedServerHostname option,              \
    which is not currently supported. When disabled, log the usage instead. */                     \
  V(STARTTLS_REJECT_EXPECTED_SERVER_HOSTNAME)                                                      \
  /* Enable the HibernatableWebSocketAdapter-based implementation of HibernationManager and        \
     related plumbing. Gates the refactor of hibernatable-WebSocket internals tracked by           \
     EW-10817. */                                                                                  \
  V(HIBERNATABLE_WEBSOCKET_REFACTOR)                                                               \
  /* Route all zlib usage in the process to zlib-rs (libz-rs-sys), the memory-safe Rust            \
     implementation, instead of chromium zlib. The unprefixed zlib symbols are owned by the        \
     routing layer in util/zlib-router.c++, so this covers every consumer: node:zlib, web          \
     CompressionStream, crypto crc32, kj-gzip/http (fetch and WebSocket compression), and V8's     \
     compression utils. Chromium zlib remains the default. */                                      \
  V(COMPRESSION_RS)                                                                                \
  /* Enables the V8 startup-snapshot pipeline: a throwaway zygote Worker is built to produce a     \
     startup snapshot, and the real Worker's isolate is then created from it. */                   \
  V(STARTUP_SNAPSHOT)                                                                              \
  /* URL and URLSearchParams are the TypeScript implementations from the per-isolate bootstrap     \
     (src/per_isolate/url/) rather than the C++ classes in api/url.h and api/url-standard.h. */    \
  V(TS_URL)                                                                                        \
  /* URLPattern is the TypeScript implementation from the per-isolate bootstrap                    \
     (src/per_isolate/urlpattern/) rather than the C++ classes in api/urlpattern.h and             \
     api/urlpattern-standard.h. */                                                                 \
  V(TS_URL_PATTERN)                                                                                \
  /* Enables the TypeScript web streams implementation */                                          \
  V(TS_WEB_STREAMS)                                                                                \
  /* Visits handles that would otherwise stay unvisited strong roots, so cycles through them can   \
     be collected; jsg::TracedOwn makes these visits safe when their owner moves. Today this       \
     covers the resolvers of a stream's pending reads, so a ReadableStream whose read never        \
     settles can be collected, and the Cursor held by a SQL cursor's iterators. When disabled,     \
     they stay strong roots and keep such a stream or cursor alive until its isolate is torn       \
     down, and jsg::TracedOwn behaves like kj::Own. */                                             \
  V(GC_COMPLETE_TRACING)                                                                           \
  /* DOMException and QuotaExceededError are V8's, whose instances are native errors, rather       \
     than the C++ DOMException class in jsg/dom-exception.h and no QuotaExceededError. V8's come   \
     from patches/v8/2026-11-23-Implement-DOMException-and-QuotaExceededError.patch. */            \
  V(V8_DOM_EXCEPTION)                                                                              \
  /* The globals atob() and btoa() are the TypeScript functions from the per-isolate bootstrap     \
     (src/per_isolate/atob-btoa.ts) rather than the C++ methods in api/global-scope.h. */          \
  V(TS_ATOB_BTOA)                                                                                  \
  /* The `navigator` global and its Navigator class are the TypeScript implementation from the     \
     per-isolate bootstrap (src/per_isolate/navigator.ts) rather than the C++ class in             \
     api/global-scope.h. */                                                                        \
  V(TS_NAVIGATOR)                                                                                  \
  /* The `Cloudflare` global is the TypeScript implementation from the per-isolate bootstrap       \
     (src/per_isolate/cloudflare-global.ts) rather than the C++ class in api/global-scope.h. */    \
  V(TS_CLOUDFLARE_GLOBAL)                                                                          \
  /* KILL SWITCH: unlike most autogates, enabling this one turns a feature OFF.                    \
     By default, each Durable Object instance can have at most 32768 non-hibernatable WebSockets   \
     open, whether accepted with accept() or opened with `new WebSocket(url)`; accepting or        \
     opening one more fails with an Error. Enabling this gate removes that limit, making them      \
     unlimited. It doesn't affect Hibernatable WebSockets, which have their own limit. */          \
  V(DURABLE_OBJECT_WEBSOCKET_LIMIT_KILLSWITCH)                                                     \
  /* When enabled, an embedder creates volatile cache bindings as the Rust MemoryCache             \
     (src/workerd/api/memory-cache-api) instead of the C++ one (api/memory-cache.c++). workerd     \
     itself doesn't check it: it always creates the Rust MemoryCache. */                           \
  V(RUST_MEMORY_CACHE)                                                                             \
  /* When enabled, Analytics Engine bindings are the Rust AnalyticsEngine                         \
     (src/workerd/api/analytics-engine-api) instead of the C++ one (api/analytics-engine.c++). */ \
  V(RUST_ANALYTICS_ENGINE)                                                                         \
  /* KILL SWITCH: unlike most autogates, enabling this one turns a feature OFF.                    \
     By default a new isolate is created in V8's loading mode (v8::Isolate::SetIsLoading()),       \
     which defers full GCs for up to 7 seconds, and V8 is told that loading has ended the first    \
     time the isolate is left with no request in flight and its thread is idle. That               \
     notification is V8's cue to collect garbage if the heap is due for it. Enabling this gate     \
     leaves isolates out of loading mode. See Worker::Isolate::completedRequest(). */              \
  V(NO_LOADING_MODE)                                                                               \
  /* KILL SWITCH: unlike most autogates, enabling this one turns a feature OFF.                    \
     By default the notification that ends loading mode is repeated each later time the            \
     isolate is left with no request in flight and its thread is idle, and is sent each such       \
     time, the first included, to an isolate that was never in loading mode. Enabling this gate    \
     stops all but the one that ends loading mode. */                                              \
  V(NO_IDLE_GC)                                                                                    \
  /* Counts the outgoing messages a WebSocket has queued but not yet written as the isolate's      \
     external memory, so that the isolate's memory limit applies to them. See                      \
     LegacyWebSocketAdapter::chargeOutgoing(). */                                                  \
  V(WEBSOCKET_OUTGOING_QUEUE_MEMORY)                                                               \
  /* Reports each JSG object's shallow size, which is always counted, to V8 as external memory,  \
     so that garbage made of API objects triggers major GCs. See HeapTracer::chargeWrappable(). */ \
  V(WRAPPABLE_EXTERNAL_MEMORY)                                                                     \
  /* An actor's outgoing calls use the I/O channels of its newest request that is still running,   \
     rather than its newest request, which may have returned and be waiting only for background    \
     work. See IoContext::getIncomingRequestForIoChannels(). */                                    \
  V(IO_CHANNELS_FROM_RUNNING_REQUEST)                                                              \
  /* Counts the bytes behind a Request or Response body built from in-memory data, such as a       \
     string or BufferSource, as the isolate's external memory, so that they prompt GCs and the     \
     isolate's memory limit applies to them. See JsReadableStream::Buffer. */                      \
  V(BODY_BUFFER_EXTERNAL_MEMORY)                                                                   \
  /* Compatibility dates and flags are compiled by the Rust compiler (io/compat-date/) rather      \
     than the C++ one (io/compatibility-date-legacy.c++). See io/compatibility-date.c++. */        \
  V(RUST_COMPAT_DATE)                                                                              \
  /* WorkerEntrypoint::runScheduled() hands the scheduled event to Rust (io/entrypoint), which     \
     reports it to the tracer, delivers it, starts the handler in a waitUntil task and waits for   \
     the request to finish, rather than doing all of that in C++. The handler is still started by  \
     C++ ServiceWorkerGlobalScope::startScheduled(). */                                            \
  V(RUST_ENTRYPOINT_SCHEDULED)                                                                     \
  /* WorkerEntrypoint::runAlarmImpl() hands the alarm event to Rust (io/entrypoint), which       \
     deduplicates it against the actor's other alarms, reports it to the tracer, delivers it,      \
     runs the handler, waits for the actor's output gate and settles the alarms that wait for it,  \
     rather than doing all of that in C++. The handler is still run by C++                         \
     entrypoint::runAlarmHandler(). */                                                             \
  V(RUST_ENTRYPOINT_ALARM)                                                                         \
  /* MIME types are parsed and serialized by the Rust crate in util/mimetype/ rather than the      \
     C++ code in util/mimetype-legacy.c++. See util/mimetype.c++. */                               \
  V(RUST_MIMETYPE)                                                                                 \
  /* The `ctx` of a stateless entrypoint is the Rust ExecutionContext                              \
     (src/workerd/api/execution-context/) rather than the C++ class in api/global-scope.h. The     \
     C++ implementation is retained for rollback. The gate is read when a ctx is created, so       \
     toggling it at runtime can leave a non-class handler's reused ctx of one class while new      \
     ones are of the other. */                                                                     \
  V(RUST_EXECUTION_CONTEXT)                                                                        \
  /* Expose the TypeScript TextEncoder (src/per_isolate/text-encoder.ts), which encodes in Rust    \
     (src/rust/encoding/text_encoder.rs), instead of the C++ one (api/encoding.h). */              \
  V(TS_TEXT_ENCODER)                                                                               \
  /* Uses capnp-serde-json's decoded R2 responses for the binding result. Both decoders run        \
     and compare their results in either gate state. api/r2-json.h lists what to remove once       \
     the gate is on everywhere. */                                                                 \
  V(R2_SERDE_JSON)                                                                                 \
  /* Expose the TypeScript TextDecoder (src/per_isolate/text-decoder.ts), which decodes in Rust    \
     (src/rust/encoding/text_decoder.rs), replacing the C++ TextDecoder class (api/encoding.h).    \
     Legacy CJK decoding (when text_decoder_cjk_decoder is off) calls ICU directly from Rust.      \
     TextDecoderStream (TypeScript streams), EventSource, and urlencoded parsing also use it;      \
     only the legacy C++ TextDecoderStream keeps the C++ decoder. */                               \
  V(TS_TEXT_DECODER)
// clang-format on
// --------------------------------------------------------------------------------------

// When YES, initAutogate() ignores the WORKERD_ALL_AUTOGATES environment variable and uses only
// the gates list that was explicitly passed in. This is used by the production server, which has
// its own autogate test infrastructure that manages the all-autogates behavior and builds
// selective gate configs (with forceOff / toggle support).
WD_STRONG_BOOL(IgnoreAllAutogatesEnv);

// Workerd-specific list of autogate keys (can also be used in internal repo).
enum class AutogateKey {
#define V(key) key,
  WORKERD_AUTOGATES(V)
#undef V
      NumOfKeys  // Reserved for iteration.
};

// Convert an AutogateKey to an array index.
constexpr size_t autogateToIndex(AutogateKey key) {
  return static_cast<size_t>(key);
}

// Returns all AutogateKey values (excluding NumOfKeys) as an iterable range:
//
//     for (AutogateKey key: getAutogateKeys()) { ... }
constexpr kj::StaticArrayPtr<const AutogateKey> getAutogateKeys() {
  static constexpr AutogateKey keys[] = {
#define V(key) AutogateKey::key,
    WORKERD_AUTOGATES(V)
#undef V
  };
  return {keys, kj::size(keys)};
}
static_assert(getAutogateKeys().size() == autogateToIndex(AutogateKey::NumOfKeys));

// This class allows code changes to be rolled out independent of full binary releases. It enables
// specific code paths to be gradually rolled out via our internal tooling.
// See the equivalent file in our internal repo for more details.
//
// Workerd-specific gates can be added here.
//
// Usage:
//
//     #include <workerd/util/autogate.h>
//     Autogate::isEnabled(AutogateKey::YOUR_FEATURE_KEY)
//
// When making structural changes here, ensure you align them with autogate.h in the internal repo.
class Autogate {
 public:
  static bool isEnabled(AutogateKey key);

  // Creates a global Autogate and seeds it with gates that are specified in the config.
  //
  // Under WORKERD_ALL_AUTOGATES (unless `ignoreEnv`), the config's gates are enabled along with
  // every gate initAllAutogates() would enable, other than those in `excludedFromAll`.
  //
  // This function is not thread safe, it should be called exactly once close to the start of the
  // process before any threads are created.
  static void initAutogate(capnp::List<capnp::Text>::Reader autogates,
      IgnoreAllAutogatesEnv ignoreEnv = IgnoreAllAutogatesEnv::NO,
      kj::ArrayPtr<const AutogateKey> excludedFromAll = nullptr);
  // Same, for gates named outside a capnp message; each name is `workerd-autogate-<name>`.
  static void initAutogate(kj::ArrayPtr<const kj::StringPtr> autogates,
      IgnoreAllAutogatesEnv ignoreEnv = IgnoreAllAutogatesEnv::NO,
      kj::ArrayPtr<const AutogateKey> excludedFromAll = nullptr);

  // Convenience method for bin-tests to invoke initAutogate() with an appropriate config.
  // Prefer the AutogateKey overload in hand-written tests for compile-time safety.
  static void initAutogateNamesForTest(std::initializer_list<kj::StringPtr> gateNames,
      IgnoreAllAutogatesEnv ignoreEnv = IgnoreAllAutogatesEnv::NO);
  static void initAutogateNamesForTest(kj::ArrayPtr<const kj::StringPtr> gateNames,
      IgnoreAllAutogatesEnv ignoreEnv = IgnoreAllAutogatesEnv::NO,
      kj::ArrayPtr<const AutogateKey> excludedFromAll = nullptr);

  // Type-safe overload: takes enum values directly, avoiding silent typo bugs.
  static void initAutogateForTest(std::initializer_list<AutogateKey> keys);

  // Initializes all autogates to true, but those WORKERD_ALL_AUTOGATES_EXCEPT names. Used for
  // testing with the --all-autogates flag.
  static void initAllAutogates();

  // Destroys an initialized global Autogate instance. Used only for testing.
  static void deinitAutogate();

 private:
  bool gates[autogateToIndex(AutogateKey::NumOfKeys)] = {};

  Autogate() = default;
  Autogate(kj::ArrayPtr<const kj::StringPtr> autogates);

  // Enables every gate the all-autogates test mode enables, other than those in `excluded`.
  void enableAll(kj::ArrayPtr<const AutogateKey> excluded = nullptr);
};

// Retrieves the name of the gate.
kj::StringPtr KJ_STRINGIFY(AutogateKey key);

}  // namespace workerd::util
