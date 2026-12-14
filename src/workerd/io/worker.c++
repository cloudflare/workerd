// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "actor-cache.h"
#include "stored-value.h"

#include <workerd/api/actor-state.h>
#include <workerd/api/global-scope.h>
#include <workerd/api/js-event-target.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/sockets.h>
#include <workerd/api/streams/common.h>  // for api::StreamEncoding
#include <workerd/io/actor-sqlite.h>
#include <workerd/io/async-trace-inspector.h>
#include <workerd/io/async-trace-perfetto.h>
#include <workerd/io/async-trace-promises.h>
#include <workerd/io/async-trace-stacks.h>
#include <workerd/io/async-trace.h>
#include <workerd/io/cdp.capnp.h>
#include <workerd/io/compatibility-date.h>
#include <workerd/io/features.h>
#include <workerd/io/frankenvalue.h>
#include <workerd/io/tracer.h>
#include <workerd/io/tracked-wasm-instance.h>
#include <workerd/io/validation.h>
#include <workerd/io/wasm-instantiate-shim.embed.h>
#include <workerd/io/worker-source-stats.h>
#include <workerd/io/worker.h>
#include <workerd/jsg/async-context.h>
#include <workerd/jsg/inspector.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/modules-new.h>
#include <workerd/jsg/script.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/util.h>
#include <workerd/rust/jsg/ffi-inl.h>
#include <workerd/rust/jsg/lib.rs.h>
#include <workerd/rust/jsg/v8.rs.h>
#include <workerd/util/autogate.h>
#include <workerd/util/batch-queue.h>
#include <workerd/util/color-util.h>
#include <workerd/util/mimetype.h>
#include <workerd/util/sentry.h>
#include <workerd/util/stream-utils.h>
#include <workerd/util/thread-scopes.h>
#include <workerd/util/use-perfetto-categories.h>
#include <workerd/util/uuid.h>
#include <workerd/util/xthreadnotifier.h>

#include <v8-cppgc.h>
#include <v8-inspector.h>
#include <v8-metrics.h>
#include <v8-profiler.h>
#include <v8-wasm.h>

#include <capnp/compat/json.h>
#include <capnp/message.h>
#include <kj/compat/brotli.h>
#include <kj/compat/gzip.h>
#include <kj/encoding.h>
#include <kj/filesystem.h>
#include <kj/map.h>
#include <kj/sticky-flag.h>

#include <cstdint>
#include <ctime>
#include <map>
#include <numeric>

#if _WIN32
#include <io.h>
#include <windows.h>

#include <kj/win32-api-version.h>
#include <kj/windows-sanity.h>
#else
#if defined(__FreeBSD__)
#include <pthread.h>
#include <pthread_np.h>
#else
#include <sys/syscall.h>
#endif
#include <unistd.h>
#endif

namespace workerd {

namespace {

constexpr kj::StringPtr logLevelToString(LogLevel level) {
  switch (level) {
    case LogLevel::DEBUG_:
      return "debug";
    case LogLevel::INFO:
      return "info";
    case LogLevel::LOG:
      return "log";
    case LogLevel::WARN:
      return "warn";
    case LogLevel::ERROR:
      return "error";
    default:
      return "log";
  }
}

void headersToCDP(const kj::HttpHeaders& in, capnp::JsonValue::Builder out) {
  std::map<kj::StringPtr, kj::Vector<kj::StringPtr>> inMap;
  in.forEach([&](kj::StringPtr name, kj::StringPtr value) {
    inMap.try_emplace(name, 1).first->second.add(value);
  });

  auto outObj = out.initObject(inMap.size());
  auto headersPos = 0;
  for (auto& entry: inMap) {
    auto field = outObj[headersPos++];
    field.setName(entry.first);

    // CDP uses strange header representation where headers with multiple
    // values are merged into one newline-delimited string
    field.initValue().setString(kj::strArray(entry.second, "\n"));
  }
}

void stackTraceToCDP(jsg::Lock& js, cdp::Runtime::StackTrace::Builder builder) {
  // TODO(cleanup): Maybe use V8Inspector::captureStackTrace() which does this for us. However, it
  //   produces protocol objects in its own format which want to handle their whole serialization
  //   to JSON. Also, those protocol objects are defined in generated code which we currently don't
  //   include in our cached V8 build artifacts; we'd need to fix that. But maybe we should really
  //   be using the V8-generated protocol objects rather than our parallel capnp versions!

  auto stackTrace = v8::StackTrace::CurrentStackTrace(js.v8Isolate, 10);
  auto frameCount = stackTrace->GetFrameCount();
  auto callFrames = builder.initCallFrames(frameCount);
  for (int i = 0; i < frameCount; i++) {
    auto src = stackTrace->GetFrame(js.v8Isolate, i);
    auto dest = callFrames[i];
    auto url = src->GetScriptNameOrSourceURL();
    if (!url.IsEmpty()) {
      dest.setUrl(kj::str(url));
    } else {
      dest.setUrl(""_kj);
    }
    dest.setScriptId(kj::str(src->GetScriptId()));
    auto func = src->GetFunctionName();
    if (!func.IsEmpty()) {
      dest.setFunctionName(kj::str(func));
    } else {
      dest.setFunctionName(""_kj);
    }
    // V8 locations are 1-based, but CDP locations are 0-based... oh, well
    dest.setLineNumber(src->GetLineNumber() - 1);
    dest.setColumnNumber(src->GetColumn() - 1);
  }
}

kj::Own<capnp::JsonCodec> makeCdpJsonCodec() {
  auto codec = kj::heap<capnp::JsonCodec>();
  codec->handleByAnnotation<cdp::Command>();
  codec->handleByAnnotation<cdp::Event>();
  return codec;
}
const capnp::JsonCodec& getCdpJsonCodec() {
  static const kj::Own<capnp::JsonCodec> codec = makeCdpJsonCodec();
  return *codec;
}

void perIsolateBootstrap(const Worker::Api& api, jsg::Lock& lock, v8::Local<v8::Context> context) {
  TRACE_EVENT("workerd", "Worker::perIsolateBootstrap");
  JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& js) {
    runPerIsolateBootstrap(
        js, api.getEmbedderBootstrap(), api.getModuleSource(), api.getFeatureFlags());
  });
}

void perIsolateBootstrapPostSnapshot(
    const Worker::Api& api, jsg::Lock& lock, v8::Local<v8::Context> context) {
  TRACE_EVENT("workerd", "Worker::perIsolateBootstrapPostSnapshot");
  JSG_WITHIN_CONTEXT_SCOPE(
      lock, context, [&](jsg::Lock& js) { runPostSnapshotBootstrap(js, api.getFeatureFlags()); });
}

}  // namespace

// =======================================================================================

namespace {

using ExceptionOrDuration = kj::OneOf<kj::Exception, kj::Duration>;

// Inform the inspector of an exception thrown.
//
// Passes `source` as the exception's short message. Reconstructs `message` from `exception` if
// `message` is empty.
void sendExceptionToInspector(jsg::Lock& js,
    v8_inspector::V8Inspector& inspector,
    UncaughtExceptionSource source,
    const jsg::JsValue& exception,
    jsg::JsMessage message) {
  jsg::sendExceptionToInspector(js, inspector, kj::str(source), exception, message);
}

// Extracts {name, message, stack} from a JS value into a tracing::ErrorInfo. This is shared by the
// uncaught-exception path (addExceptionToTrace) and the console.* logging path (handleLog), so
// that an error reported either way produces an identical representation.
//
// `name` defaults to "Error" when absent; `message` falls back to stringifying the whole value;
// and tracing::ErrorInfo::fromErrorProperties() defines the rest, as it does for an exception
// that is traced without the isolate lock.
tracing::ErrorInfo getErrorInfoForTrace(jsg::Lock& js,
    const jsg::JsValue& exception,
    const jsg::TypeHandler<Worker::Api::ErrorInterface>& errorTypeHandler) {
  Worker::Api::ErrorInterface error;

  if (exception.isObject()) {
    error = KJ_REQUIRE_NONNULL(errorTypeHandler.tryUnwrap(js, exception),
        "Should always be possible to unwrap error interface from an object.");
  }

  kj::String name;
  KJ_IF_SOME(n, error.name) {
    name = kj::str(n);
  } else {
    name = kj::str("Error");
  }
  kj::String message;
  KJ_IF_SOME(m, error.message) {
    message = kj::str(m);
  } else {
    // This doesn't appear to be an Error object. Fall back to stringifying the whole value as
    // the message.
    if (!js.v8Isolate->IsExecutionTerminating()) {
      // NOLINTNEXTLINE(custom-raw-v8-trycatch): its scope ends after the toString().
      v8::TryCatch tryCatch(js.v8Isolate);
      try {
        message = exception.toString(js);
      } catch (jsg::JsExceptionThrown&) {
        // Failed to stringify.
        //
        // Note that we're intentionally not checking tryCatch.CanContinue() here, because we still
        // want to continue even if the isolate has been terminated.
      }
    }
  }

  return tracing::ErrorInfo::fromErrorProperties(kj::mv(name), kj::mv(message), error.stack);
}

void addExceptionToTrace(jsg::Lock& js,
    IoContext& ioContext,
    BaseTracer& tracer,
    kj::Maybe<IoContext::IncomingRequest&> incomingRequest,
    UncaughtExceptionSource source,
    const jsg::JsValue& exception,
    const jsg::TypeHandler<Worker::Api::ErrorInterface>& errorTypeHandler) {
  if (source == UncaughtExceptionSource::INTERNAL ||
      source == UncaughtExceptionSource::INTERNAL_ASYNC) {
    // Skip redundant intermediate JS->C++ exception reporting.  See: IoContext::runImpl(),
    // PromiseWrapper::tryUnwrap()
    //
    // TODO(someday): Arguably it could make sense to store these exceptions off to the side and
    //   report them only if they don't end up being duplicates of a later exception that has a more
    //   specific context. This would cover cases where the C++ code that eventually received the
    //   exception never ended up reporting it.
    return;
  }

  auto timestamp = ioContext.now();
  auto errorInfo = getErrorInfoForTrace(js, exception, errorTypeHandler);

  tracing::InvocationSpanContext spanContext = [&]() {
    KJ_IF_SOME(request, incomingRequest) {
      // The exception belongs to the request as a whole rather than to whichever user span is
      // active in the current async context, so report it under the request's root user span.
      auto userSpan = request.getRootUserTraceSpan();
      return request.getInvocationSpanContextForUserSpan(userSpan);
    }
    return ioContext.getInvocationSpanContext();
  }();

  tracer.addException(spanContext, timestamp, kj::mv(errorInfo.name), kj::mv(errorInfo.message),
      kj::mv(errorInfo.stack));
}

void reportStartupError(kj::StringPtr id,
    jsg::Lock& js,
    const kj::Maybe<std::unique_ptr<v8_inspector::V8Inspector>>& inspector,
    const IsolateLimitEnforcer& limitEnforcer,
    ExceptionOrDuration limitErrorOrTime,
    v8::TryCatch& catcher,
    kj::Maybe<Worker::ValidationErrorReporter&> errorReporter,
    kj::Maybe<kj::Exception>& permanentException,
    SpanParent parentSpan,
    bool isDynamicWorker) {
  // NOLINTNEXTLINE(custom-raw-v8-trycatch): only logs what reporting the exception threw.
  v8::TryCatch catcher2(js.v8Isolate);
  ExceptionOrDuration limitErrorOrTime2 = 0 * kj::NANOSECONDS;
  try {
    KJ_SWITCH_ONEOF(limitErrorOrTime) {
      KJ_CASE_ONEOF(limitError, kj::Exception) {
        auto description = jsg::extractTunneledExceptionDescription(limitError.getDescription());

        auto& ex = permanentException.emplace(kj::mv(limitError));
        KJ_IF_SOME(e, errorReporter) {
          e.addError(kj::heapString(description));
        } else KJ_IF_SOME(i, inspector) {
          // We want to extend just enough CPU time as is necessary to report the exception
          // to the inspector here. 10 milliseconds should be more than enough.
          auto limitScope = limitEnforcer.enterLoggingJs(js, limitErrorOrTime2);
          jsg::sendExceptionToInspector(js, *i.get(), description);
          // When the inspector is active, we don't want to throw here because then the inspector
          // won't be able to connect and the developer will never know what happened.
        } else {
          // We should never get here in production if we've validated scripts before deployment.
          KJ_LOG(WARNING, "script startup exceeded resource limits", id, ex);
          kj::throwException(ex.clone());
        }
      }
      KJ_CASE_ONEOF_DEFAULT {
        if (catcher.HasCaught()) {
          js.withinHandleScope([&] {
            auto exception = catcher.Exception();
            auto exceptionMessage = catcher.Message();
            // Forget the exception before reading its properties, which can run getters: they
            // may call into Rust JSG, which fails while an exception is pending.
            if (catcher.CanContinue()) catcher.Reset();

            permanentException = js.exceptionToKj(js.v8Ref(exception));

            KJ_IF_SOME(e, errorReporter) {
              auto limitScope = limitEnforcer.enterLoggingJs(js, limitErrorOrTime2);

              kj::Vector<kj::String> lines;
              lines.add(kj::str("Uncaught ",
                  jsg::extractTunneledExceptionDescription(
                      KJ_ASSERT_NONNULL(permanentException).getDescription())));
              jsg::JsMessage message(exceptionMessage);
              message.addJsStackTrace(js, lines);
              e.addError(kj::strArray(lines, "\n"));

            } else KJ_IF_SOME(i, inspector) {
              auto limitScope = limitEnforcer.enterLoggingJs(js, limitErrorOrTime2);
              sendExceptionToInspector(js, *i.get(), UncaughtExceptionSource::INTERNAL,
                  jsg::JsValue(exception), jsg::JsMessage(exceptionMessage));
              // When the inspector is active, we don't want to throw here because then the inspector
              // won't be able to connect and the developer will never know what happened.
            } else {
              // We should never get here in production if we've validated scripts before deployment.
              // (unless this is a dynamic worker)
              kj::Vector<kj::String> lines;
              jsg::JsMessage message(exceptionMessage);
              message.addJsStackTrace(js, lines);
              auto trace = kj::strArray(lines, "; ");
              auto description = KJ_ASSERT_NONNULL(permanentException).getDescription();
              auto span = parentSpan.newChild("script_startup_exception"_kjc);
              span.setTag("error"_kjc, true);
              span.addLog(kj::systemPreciseCalendarClock().now(), "exception"_kjc,
                  kj::ConstString(
                      kj::str("script startup threw exception", id, description, trace)));
              if (isDynamicWorker) {
                // Rethrow the tunneled JSG exception so it converts back to a JS Error.
                kj::throwException(KJ_ASSERT_NONNULL(permanentException).clone());
              } else {
                KJ_LOG(ERROR, "script startup threw exception", id, description, trace);
                KJ_FAIL_REQUIRE("script startup threw exception");
              }
            }
          });
        } else {
          kj::throwException(permanentException
                                 .emplace(KJ_EXCEPTION(FAILED,
                                     "returned empty handle but didn't throw exception?", id))
                                 .clone());
        }
      }
    }
  } catch (const jsg::JsExceptionThrown&) {
#define LOG_AND_SET_PERM_EXCEPTION(...)                                                            \
  KJ_LOG(ERROR, __VA_ARGS__);                                                                      \
  if (permanentException == kj::none) {                                                            \
    permanentException = KJ_EXCEPTION(FAILED, __VA_ARGS__);                                        \
  }

    KJ_SWITCH_ONEOF(limitErrorOrTime2) {
      KJ_CASE_ONEOF(limitError2, kj::Exception) {
        // TODO(cleanup): If we see this error show up in production, stop logging it, because I
        //   guess it's not necessarily an error? The other two cases below are more worrying though.
        KJ_LOG(ERROR, limitError2);
        if (permanentException == kj::none) {
          permanentException = kj::mv(limitError2);
        }
      }
      KJ_CASE_ONEOF_DEFAULT {
        if (catcher2.HasTerminated()) {
          LOG_AND_SET_PERM_EXCEPTION(
              "script startup threw exception; during our attempt to stringify the exception, "
              "the script apparently was terminated for non-resource-limit reasons.",
              id);
        } else {
          LOG_AND_SET_PERM_EXCEPTION(
              "script startup threw exception; furthermore, an attempt to stringify the exception "
              "threw another exception, which shouldn't be possible?",
              id);
        }
      }
    }
#undef LOG_AND_SET_PERM_EXCEPTION
  }
}

uint64_t getCurrentThreadId() {
#if __linux__
  return syscall(SYS_gettid);
#elif defined(__FreeBSD__)
  return pthread_getthreadid_np();
#elif _WIN32
  return GetCurrentThreadId();
#else
  uint64_t tid;
  pthread_threadid_np(nullptr, &tid);
  return tid;
#endif
}

}  // namespace

class Worker::InspectorClient: public v8_inspector::V8InspectorClient {
 public:
  // Wall time in milliseconds with millisecond precision. console.time() and friends rely on this
  // function to implement timers.
  double currentTimeMS() override {
    auto timePoint = kj::UNIX_EPOCH;

    KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
      // We're on a request-serving thread.
      timePoint = ioContext.now();
    } else {
      auto lockedState = state.lockExclusive();
      KJ_IF_SOME(info, lockedState->inspectorTimerInfo) {
        if (info.threadId == getCurrentThreadId()) {
          // We're on an inspector-serving thread.
          timePoint =
              info.timer.now() + info.timerOffset - kj::origin<kj::TimePoint>() + kj::UNIX_EPOCH;
        }
      }
      // We're at script startup time -- just return the Epoch.
    }
    return (timePoint - kj::UNIX_EPOCH) / kj::MILLISECONDS;
  }

  void setInspectorTimerInfo(kj::Timer& timer, kj::Duration timerOffset) {
    auto lockedState = state.lockExclusive();
    lockedState->inspectorTimerInfo = InspectorTimerInfo{timer, timerOffset, getCurrentThreadId()};
  }

  void setChannel(Worker::Isolate::InspectorChannelImpl& channel) {
    auto lockedState = state.lockExclusive();
    // There is only one active inspector channel at a time in workerd. The teardown of any
    // previous channel should have invalidated `lockedState->channel`.
    KJ_REQUIRE(lockedState->channel == kj::none);
    lockedState->channel = channel;
    sessionConnected.store(true, std::memory_order_relaxed);
  }

  void resetChannel() {
    auto lockedState = state.lockExclusive();
    lockedState->channel = kj::none;
    sessionConnected.store(false, std::memory_order_relaxed);
  }

  // Whether a DevTools session is connected. Callable from any thread without taking `state`'s
  // lock, which runMessageLoopOnPause() holds for as long as the debugger is paused.
  bool hasSession() const {
    return sessionConnected.load(std::memory_order_relaxed);
  }

  // This method is called by v8 when a breakpoint or debugger statement is hit. This method
  // processes debugger messages until `Debugger.resume()` is called, when v8 then calls
  // `quitMessageLoopOnPause()`.
  //
  // This method is ultimately called from the `InspectorChannelImpl` and the isolate lock is
  // held when this method is called.
  void runMessageLoopOnPause(int contextGroupId) override {
    auto lockedState = state.lockExclusive();
    KJ_IF_SOME(channel, lockedState->channel) {
      runMessageLoop = true;
      do {
        if (!dispatchOneMessageDuringPause(channel)) {
          break;
        }
      } while (runMessageLoop);
    }
  }

  // This method is called by v8 to resume execution after a breakpoint is hit.
  void quitMessageLoopOnPause() override {
    runMessageLoop = false;
  }

 private:
  static bool dispatchOneMessageDuringPause(Worker::Isolate::InspectorChannelImpl& channel);

  struct InspectorTimerInfo {
    kj::Timer& timer;
    kj::Duration timerOffset;
    uint64_t threadId;
  };

  bool runMessageLoop;

  // State that may be set on a thread other than the isolate thread.
  // These are typically set in attachInspector when an inspector connection is
  // made.
  struct State {
    // Inspector channel to use to pump messages.
    kj::Maybe<Worker::Isolate::InspectorChannelImpl&> channel;

    // The timer and offset for the inspector-serving thread.
    kj::Maybe<InspectorTimerInfo> inspectorTimerInfo;
  };
  kj::MutexGuarded<State> state;

  // Mirrors `state.channel != kj::none`; see hasSession().
  std::atomic_bool sessionConnected = false;
};

static thread_local const Worker::Api* currentApi = nullptr;

const Worker::Api& Worker::Api::current() {
  KJ_REQUIRE(currentApi != nullptr, "not running JavaScript");
  return *currentApi;
}

kj::Maybe<const Worker::Api&> Worker::Api::tryCurrent() {
  if (currentApi != nullptr) {
    return *currentApi;
  }
  return kj::none;
}

jsg::Optional<api::RustCacheContext> Worker::Api::getCtxCacheRustProperty(jsg::Lock& js) const {
  return kj::none;
}

kj::Maybe<bool> Worker::Api::isCtxCacheRustInstance(
    v8::Isolate* isolate, v8::Local<v8::Value> value) const {
  return false;
}

api::exportedhandler::ExecutionContext Worker::Api::newExecutionContext(jsg::Lock& js,
    jsg::JsValue exports,
    jsg::JsValue props,
    kj::Maybe<VersionInfo> versionInfo,
    kj::Maybe<IncomingRequestAccess> access) const {
  return api::exportedhandler::ExecutionContext(
      js.alloc<api::ExecutionContext>(js, exports, props, kj::mv(versionInfo), kj::mv(access)));
}

v8::Local<v8::Promise> Worker::Api::runBench(jsg::Lock& lock,
    v8::Local<v8::Value> handler,
    v8::Local<v8::Value> env,
    v8::Local<v8::Value> ctx,
    kj::ArrayPtr<const capnp::word> params) const {
  KJ_UNIMPLEMENTED("bench handlers are only supported under `workerd bench`");
}

struct Worker::Impl {
  kj::Maybe<jsg::JsContext<api::ServiceWorkerGlobalScope>> context;

  // The environment blob to pass to handlers.
  kj::Maybe<jsg::Value> env;
  kj::Maybe<jsg::Value> ctxExports;

  // Note: The default export is given the string name "default", because that's what V8 tells us,
  // and so it's easiest to go with it. I guess that means that you can't actually name an export
  // "default"?
  kj::HashMap<kj::String, api::ExportedHandler> namedHandlers;
  kj::HashMap<kj::String, ActorClassInfo> actorClasses;
  kj::HashMap<kj::String, EntrypointClass> statelessClasses;
  kj::HashMap<kj::String, EntrypointClass> workflowClasses;

  // If set, then any attempt to use this worker shall throw this exception.
  kj::Maybe<kj::Exception> permanentException;
};

// Note that Isolate mutable state is protected by locking the JsgWorkerIsolate unless otherwise
// noted.
struct Worker::Isolate::Impl {
  IsolateObserver& metrics;
  kj::Own<InspectorClient> inspectorClient;
  kj::Maybe<std::unique_ptr<v8_inspector::V8Inspector>> inspector;
  // The isolate `inspector` belongs to.
  v8::Isolate* v8Isolate;
  kj::Maybe<kj::Own<v8::CpuProfiler>> profiler;
  ActorCache::SharedLru actorCacheLru;

  // Used by JSG/Rust integration.
  ::rust::Box<::workerd::rust::jsg::Realm> realm;

  // UUID for this isolate, initialized first time getUuid() is called.
  kj::Lazy<kj::String> uuid;

  // Notification messages to deliver to the next inspector client when it connects.
  kj::Vector<kj::String> queuedNotifications;

  // Set of warning log lines that should not be logged to the inspector again.
  kj::HashSet<kj::String> warningOnceDescriptions;

  // Set of error log lines that should not be logged again.
  kj::HashSet<kj::String> errorOnceDescriptions;

  // Atomically incremented upon every successful lock. The ThreadProgressCounter in Impl::Lock
  // registers a reference to `lockSuccessCounter` as the thread's progress counter during a lock
  // attempt. This allows watchdogs to see evidence of forward progress in other threads, even if
  // their own thread has blocked waiting for the lock for a long time.
  mutable uint64_t lockSuccessCount = 0;

  // Wrapper around JsgWorkerIsolate::Lock and various RAII objects which help us report metrics,
  // measure instantaneous load, avoid spurious watchdog kills, and defer context destruction.
  //
  // Always use this wrapper in code which may face lock contention (that's mostly everywhere).
  class Lock {

   public:
    explicit Lock(
        const Worker::Isolate& isolate, Worker::LockType lockType, jsg::V8StackScope& stackScope)
        : impl(*isolate.impl),
          metrics([&isolate, &lockType]() -> kj::Maybe<kj::Own<IsolateObserver::LockTiming>> {
            KJ_SWITCH_ONEOF(lockType.origin) {
              KJ_CASE_ONEOF(sync, Worker::Lock::TakeSynchronously) {
                // TODO(perf): We could do some tracking here to discover overly harmful synchronous
                //   locks.
                return isolate.getMetrics().tryCreateLockTiming(sync.getRequest());
              }
              KJ_CASE_ONEOF(async, AsyncLock*) {
                KJ_REQUIRE(&async->lock.getResource() == &isolate,
                    "async lock was taken against a different isolate than the synchronous lock");
                return kj::mv(async->lockTiming);
              }
            }
            KJ_UNREACHABLE;
          }()),
          progressCounter(impl.lockSuccessCount),
          oldCurrentApi(currentApi),
          limitEnforcer(isolate.getLimitEnforcer()),
          loggingOptions(isolate.loggingOptions),
          lock(isolate.api->lock(stackScope)) {
      WarnAboutIsolateLockScope::maybeWarn();

      // Increment the success count to expose forward progress to all threads.
      __atomic_add_fetch(&impl.lockSuccessCount, 1, __ATOMIC_RELAXED);
      metrics.locked();

      // Start measuring the garbage collection this lock pays for. We use only this window of
      // V8's LongTaskStats; nothing else may call Reset().
      v8::metrics::LongTaskStats::Reset(lock->v8Isolate);

      // We record the current lock so our GC prologue/epilogue callbacks can reach it.
      KJ_DASSERT(impl.currentLock == kj::none, "Isolate lock taken recursively");
      impl.currentLock = *this;

      // Now's a good time to destroy any workers queued up for destruction.
      auto workersToDestroy = impl.workerDestructionQueue.lockExclusive()->pop();
      for (auto& workerImpl: workersToDestroy.asArrayPtr()) {
        KJ_IF_SOME(c, workerImpl->context) {
          disposeContext(kj::mv(c));
        }
        workerImpl = nullptr;
      }

      currentApi = isolate.api.get();
    }
    ~Lock() noexcept(false) {
      currentApi = oldCurrentApi;

#ifdef KJ_DEBUG
      // Debug-only, like the matching check in the constructor.
      KJ_IF_SOME(implCurrentLock, impl.currentLock) {
        KJ_DTOR_ASSERT(&implCurrentLock == this, "Isolate lock released recursively");
      } else {
        KJ_DTOR_FAIL_ASSERT("Isolate lock released twice");
      }
#endif

      if (shouldReportIsolateMetrics) {
        // The isolate asked this lock to report the stats when it released. Let's do it.
        limitEnforcer.reportMetrics(impl.metrics);
      }
      reportGc();
      impl.currentLock = kj::none;
    }
    KJ_DISALLOW_COPY_AND_MOVE(Lock);

    void setupContext(v8::Local<v8::Context> context) {
      Worker::setupContextInternalScripts(*lock, context);

      // The V8Inspector implements the `console` object.
      KJ_IF_SOME(i, impl.inspector) {
        i.get()->contextCreated(v8_inspector::V8ContextInfo(
            context, 1, jsg::toInspectorStringView("Worker").stringView));
      }
      Worker::setupContext(*lock, context);
    }

    void disposeContext(jsg::JsContext<api::ServiceWorkerGlobalScope> context) {
      lock->withinHandleScope([&] {
        auto v8Context = context.getHandle(*lock);
        cleanupPerIsolateBootstrap(*lock, v8Context);
        context->clear(*lock);
        KJ_IF_SOME(i, impl.inspector) {
          i.get()->contextDestroyed(v8Context);
        }
        { auto drop = kj::mv(context); }
        lock->v8Isolate->ContextDisposedNotification(v8::ContextDependants::kNoDependants);
      });
    }

    void gcPrologue() {
      // Filter out tracked WASM instance entries where the instance has been
      // garbage-collected (weak instanceRef is empty), allowing the linear memory
      // to be reclaimed.
      limitEnforcer.getTrackedWasmInstances().filter(*lock);
    }
    void gcEpilogue(v8::GCType type) {
      if (type == v8::kGCTypeMarkSweepCompact) {
        ++fullGcCount;
      }
    }

    // Call limitEnforcer.exitJs(), and also schedule to call limitEnforcer.reportMetrics()
    // later. Returns true if condemned. We take a mutable reference to it to make sure the caller
    // believes it has exclusive access.
    bool checkInWithLimitEnforcer(Worker::Isolate& isolate);

   private:
    // Reports to `metrics` the garbage collection performed since the lock was taken.
    void reportGc() {
      auto stats = v8::metrics::LongTaskStats::Get(lock->v8Isolate);
      int64_t gcUs = stats.gc_young_wall_clock_duration_us +
          stats.gc_full_atomic_wall_clock_duration_us +
          stats.gc_full_incremental_wall_clock_duration_us;
      metrics.reportGc(gcUs * kj::MICROSECONDS, fullGcCount);
    }

    const Impl& impl;
    IsolateObserver::LockRecord metrics;
    ThreadProgressCounter progressCounter;
    bool shouldReportIsolateMetrics = false;
    // Full (mark-compact) collections finished while this lock was held.
    uint fullGcCount = 0;
    const Api* oldCurrentApi;

    const IsolateLimitEnforcer& limitEnforcer;  // only so we can call getIsolateStats()

    // When structuredLogging is YES AND consoleMode is STDOUT js logs will be emitted to STDOUT
    // as newline separated json objects
    LoggingOptions loggingOptions;

   public:
    kj::Own<jsg::Lock> lock;
  };

  // Protected by v8::Locker -- if v8::Locker::IsLocked(isolate) is true, then it is safe to access
  // this variable.
  mutable kj::Maybe<Lock&> currentLock;

  static constexpr auto WORKER_DESTRUCTION_QUEUE_INITIAL_SIZE = 8;
  static constexpr auto WORKER_DESTRUCTION_QUEUE_MAX_CAPACITY = 100;

  // Similar in spirit to the deferred destruction queue in jsg::IsolateBase. When a Worker is
  // destroyed, it puts its Impl, which contains objects that need to be destroyed under the isolate
  // lock, into this queue. Our own Isolate::Impl::Lock implementation then clears this queue the
  // next time the isolate is locked, whether that be by a connection thread, or the Worker's own
  // destructor if it owns the last `kj::Own<const Script>` reference.
  //
  // Fairly obviously, this member is protected by its own mutex, not the isolate lock.
  const kj::MutexGuarded<BatchQueue<kj::Own<Worker::Impl>>> workerDestructionQueue{
    WORKER_DESTRUCTION_QUEUE_INITIAL_SIZE, WORKER_DESTRUCTION_QUEUE_MAX_CAPACITY};
  // TODO(cleanup): The only reason this exists and we can't just rely on the isolate's regular
  //   deferred destruction queue to lazily destroy the various V8 objects in Worker::Impl is
  //   because our GlobalScope object needs to have a function called on it, and any attached
  //   inspector needs to be notified. JSG doesn't know about these things.

  struct IsolateState {
    kj::Own<InspectorClient> inspectorClient;
    kj::Maybe<std::unique_ptr<v8_inspector::V8Inspector>> inspector;
    ::rust::Box<::workerd::rust::jsg::Realm> realm;
    v8::Isolate* v8Isolate;
  };

  static IsolateState initIsolate(
      const Api& api, IsolateLimitEnforcer& limitEnforcer, InspectorPolicy inspectorPolicy) {
    auto inspectorClient = kj::heap<InspectorClient>();
    // Default constructor of ::rust::Box is deleted, so we use a Maybe to delay initialization.
    kj::Maybe<::rust::Box<::workerd::rust::jsg::Realm>> realm;
    kj::Maybe<std::unique_ptr<v8_inspector::V8Inspector>> inspector;
    v8::Isolate* v8Isolate = nullptr;
    jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
      auto lock = api.lock(stackScope);
      v8Isolate = lock->v8Isolate;
      auto featureFlags = api.getFeatureFlags();
      auto featureFlagsWords = capnp::canonicalize(featureFlags);
      realm = ::workerd::rust::jsg::realm_create(
          lock->v8Isolate, featureFlagsWords.asBytes().as<kj_rs::Rust>());
      ::workerd::rust::jsg::restoreResourceTemplatesFromSnapshot(lock->v8Isolate);

      limitEnforcer.customizeIsolate(lock->v8Isolate);

      // The experimental, local-dev-only node:inspector module needs the isolate's V8Inspector to
      // exist so it can connect its own in-process CDP session. We create the inspector eagerly
      // here (rather than lazily) so that setupContext()'s contextCreated() call registers the
      // worker's context with it automatically. This is gated on `!isMultiTenantProcess()`, so it
      // can never trigger in Cloudflare's production runtime. (The flag itself is `$experimental`,
      // which already bars production use, but we double-guard with the same invariant the
      // DevTools inspector relies on.)
      bool enableInspectorForNodeModule =
          featureFlags.getEnableNodeJsInspectorLocalDev() && !isMultiTenantProcess();
      // A PREPARE_SNAPSHOT zygote gets no inspector either way: V8Inspector pins the context and
      // its own objects in global and traced handles that nothing resets ahead of CreateBlob(),
      // and the zygote never serves a session. Consequently node:inspector's Session.connect()
      // is unavailable while top-level code runs in the zygote.
      bool wantInspector =
          inspectorPolicy != InspectorPolicy::DISALLOW || enableInspectorForNodeModule;
      if (wantInspector && !lock->isPreparingSnapshot()) {
        // We just created our isolate, so we don't need to use Isolate::Impl::Lock.
        KJ_ASSERT(!isMultiTenantProcess(), "inspector is not safe in multi-tenant processes");
        inspector = v8_inspector::V8Inspector::create(lock->v8Isolate, inspectorClient.get());
      }
    });
    return {
      kj::mv(inspectorClient), kj::mv(inspector), kj::mv(KJ_REQUIRE_NONNULL(realm)), v8Isolate};
  }

  Impl(IsolateObserver& metrics, IsolateLimitEnforcer& limitEnforcer, IsolateState state)
      : metrics(metrics),
        inspectorClient(kj::mv(state.inspectorClient)),
        inspector(kj::mv(state.inspector)),
        v8Isolate(state.v8Isolate),
        actorCacheLru(limitEnforcer.getActorCacheLruOptions()),
        realm(kj::mv(state.realm)) {}

  Impl(const Api& api,
      IsolateObserver& metrics,
      IsolateLimitEnforcer& limitEnforcer,
      InspectorPolicy inspectorPolicy)
      : Impl(metrics, limitEnforcer, initIsolate(api, limitEnforcer, inspectorPolicy)) {}
};

namespace {

class CpuProfilerDisposer final: public kj::Disposer {
 public:
  virtual void disposeImpl(void* pointer) const override {
    reinterpret_cast<v8::CpuProfiler*>(pointer)->Dispose();
  }

  static const CpuProfilerDisposer instance;
};

const CpuProfilerDisposer CpuProfilerDisposer::instance{};

static constexpr kj::StringPtr PROFILE_NAME = "Default Profile"_kj;

static void setSamplingInterval(v8::CpuProfiler& profiler, int interval) {
  profiler.SetSamplingInterval(interval);
}

static void startProfiling(jsg::Lock& js, v8::CpuProfiler& profiler) {
  js.withinHandleScope([&] {
    v8::CpuProfilingOptions options(
        v8::kLeafNodeLineNumbers, v8::CpuProfilingOptions::kNoSampleLimit);
    profiler.StartProfiling(jsg::v8StrIntern(js.v8Isolate, PROFILE_NAME), kj::mv(options));
  });
}

static void stopProfiling(jsg::Lock& js, v8::CpuProfiler& profiler, cdp::Command::Builder& cmd) {
  js.withinHandleScope([&] {
    auto cpuProfile = profiler.StopProfiling(jsg::v8StrIntern(js.v8Isolate, PROFILE_NAME));
    if (cpuProfile == nullptr) return;  // profiling never started

    kj::Vector<const v8::CpuProfileNode*> allNodes;
    kj::Vector<const v8::CpuProfileNode*> unvisited;

    unvisited.add(cpuProfile->GetTopDownRoot());
    while (!unvisited.empty()) {
      auto next = unvisited.back();
      allNodes.add(next);
      unvisited.removeLast();
      for (int i = 0; i < next->GetChildrenCount(); i++) {
        unvisited.add(next->GetChild(i));
      }
    }

    auto res = cmd.getProfilerStop().initResult();
    auto profile = res.initProfile();
    profile.setStartTime(cpuProfile->GetStartTime());
    profile.setEndTime(cpuProfile->GetEndTime());

    auto nodes = profile.initNodes(allNodes.size());
    for (auto i: kj::indices(allNodes)) {
      auto nodeBuilder = nodes[i];
      nodeBuilder.setId(allNodes[i]->GetNodeId());

      auto callFrame = nodeBuilder.initCallFrame();
      callFrame.setFunctionName(allNodes[i]->GetFunctionNameStr());
      callFrame.setScriptId(kj::str(allNodes[i]->GetScriptId()));
      callFrame.setUrl(allNodes[i]->GetScriptResourceNameStr());
      // V8 locations are 1-based, but CDP locations are 0-based...
      callFrame.setLineNumber(allNodes[i]->GetLineNumber() - 1);
      callFrame.setColumnNumber(allNodes[i]->GetColumnNumber() - 1);

      nodeBuilder.setHitCount(allNodes[i]->GetHitCount());

      auto children = nodeBuilder.initChildren(allNodes[i]->GetChildrenCount());
      for (int j = 0; j < allNodes[i]->GetChildrenCount(); j++) {
        children.set(j, allNodes[i]->GetChild(j)->GetNodeId());
      }

      auto hitLineCount = allNodes[i]->GetHitLineCount();
      auto lineBuffer = kj::heapArray<v8::CpuProfileNode::LineTick>(hitLineCount);
      allNodes[i]->GetLineTicks(lineBuffer.begin(), lineBuffer.size());

      auto positionTicks = nodeBuilder.initPositionTicks(hitLineCount);
      for (uint j = 0; j < hitLineCount; j++) {
        auto positionTick = positionTicks[j];
        positionTick.setLine(lineBuffer[j].line);
        positionTick.setTicks(lineBuffer[j].hit_count);
      }
    }

    auto sampleCount = cpuProfile->GetSamplesCount();
    auto samples = profile.initSamples(sampleCount);
    auto timeDeltas = profile.initTimeDeltas(sampleCount);
    auto lastTimestamp = cpuProfile->GetStartTime();
    for (int i = 0; i < sampleCount; i++) {
      samples.set(i, cpuProfile->GetSample(i)->GetNodeId());
      auto sampleTime = cpuProfile->GetSampleTimestamp(i);
      timeDeltas.set(i, sampleTime - lastTimestamp);
      lastTimestamp = sampleTime;
    }
  });
}

}  // anonymous namespace

struct Worker::Script::Impl {
  kj::Own<workerd::VirtualFileSystem> vfs;
  kj::Maybe<kj::Arc<workerd::jsg::modules::ModuleRegistry>> maybeNewModuleRegistry;
  // When using the new module registry, the module registry itself holds the
  // SchemaLoader, so we don't need to hold it here. When using the original
  // module registry, however, we need a schema loader to instantiate capnp
  // modules and bindings.
  kj::Maybe<kj::Own<capnp::SchemaLoader>> maybeSchemaLoader;

  kj::OneOf<jsg::NonModuleScript, kj::Path> unboundScriptOrMainModule;

  kj::Array<CompiledGlobal> globals;

  kj::Maybe<jsg::JsContext<api::ServiceWorkerGlobalScope>> moduleContext;

  // A service worker script is compiled in the context that its first Worker then takes, so
  // that no throwaway context is deserialized before it.
  kj::Maybe<jsg::JsContext<api::ServiceWorkerGlobalScope>> firstWorkerContext;

  // If set, then any attempt to use this script shall throw this exception.
  kj::Maybe<kj::Exception> permanentException;

  Impl(kj::Own<workerd::VirtualFileSystem> vfs,
      kj::Maybe<kj::Arc<workerd::jsg::modules::ModuleRegistry>> maybeNewModuleRegistry)
      : vfs(kj::mv(vfs)),
        maybeNewModuleRegistry(kj::mv(maybeNewModuleRegistry)) {
    if (this->maybeNewModuleRegistry == kj::none) {
      maybeSchemaLoader = kj::heap<capnp::SchemaLoader>();
    }
  }

  struct DynamicImportResult {
    jsg::Value value;
    bool isException = false;
    DynamicImportResult(jsg::Value value, bool isException = false)
        : value(kj::mv(value)),
          isException(isException) {}
  };
  using DynamicImportHandler = kj::Function<jsg::Value()>;

  void configureDynamicImports(jsg::Lock& js, jsg::ModuleRegistry& modules) {
    // This is only used with the original module registry implementation. The new
    // module registry handles dynamic imports via dynamicImportModuleCallback() in
    // modules-new.c++, which resolves synchronously within the V8 callback and relies
    // on the ambient request/startup CPU budget rather than enterDynamicImportJs().
    KJ_ASSERT(!isNewModuleRegistryEnabled(FeatureFlags::get(js)),
        "legacy dynamic imports must not be used with the new module registry");
    static auto constexpr handleDynamicImport =
        [](kj::Own<const Worker> worker, DynamicImportHandler handler,
            kj::Maybe<jsg::Ref<jsg::AsyncContextFrame>> asyncContext)
        -> kj::Promise<DynamicImportResult> {
      co_await kj::yield();
      auto asyncLock = co_await worker->takeAsyncLockWithoutRequest(nullptr);

      co_return worker->runInLockScope(asyncLock, [&](Worker::Lock& lock) {
        TmpDirStoreScope tmpDirStoreScope;
        return JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
          jsg::AsyncContextFrame::Scope asyncContextScope(js, asyncContext);

          // We have to wrap the call to handler in a try catch here because
          // we have to tunnel any jsg::JsExceptionThrown instances back.
          // NOLINTNEXTLINE(custom-raw-v8-trycatch): only takes the exception before its scope ends.
          v8::TryCatch tryCatch(js.v8Isolate);
          ExceptionOrDuration limitErrorOrTime = 0 * kj::NANOSECONDS;
          try {
            auto limitScope = worker->getIsolate().getLimitEnforcer().enterDynamicImportJs(
                lock, limitErrorOrTime);
            return DynamicImportResult(handler());
          } catch (jsg::JsExceptionThrown&) {
            // Handled below...
          } catch (kj::Exception& ex) {
            kj::throwException(kj::mv(ex));
          }

          KJ_ASSERT(tryCatch.HasCaught());
          if (!tryCatch.CanContinue() || tryCatch.Exception().IsEmpty()) {
            // There's nothing else we can do here but throw a generic fatal exception.
            KJ_SWITCH_ONEOF(limitErrorOrTime) {
              KJ_CASE_ONEOF(limitError, kj::Exception) {
                kj::throwException(kj::mv(limitError));
              }
              KJ_CASE_ONEOF_DEFAULT {
                kj::throwException(
                    JSG_KJ_EXCEPTION(FAILED, Error, "Failed to load dynamic module."));
              }
            }
          }
          return DynamicImportResult(js.v8Ref(tryCatch.Exception()), true);
        });
      });
    };

    modules.setDynamicImportCallback([](jsg::Lock& js, DynamicImportHandler handler) mutable {
      KJ_IF_SOME(context, IoContext::tryCurrent()) {
        // If we are within the scope of a IoContext, then we are going to pop
        // out of it to perform the actual module instantiation.

        return context.awaitIo(js,
            handleDynamicImport(kj::atomicAddRef(context.getWorker()), kj::mv(handler),
                jsg::AsyncContextFrame::currentRef(js)),
            [](jsg::Lock& js, DynamicImportResult result) {
          if (result.isException) {
            return js.rejectedPromise<jsg::Value>(kj::mv(result.value));
          }
          return js.resolvedPromise(kj::mv(result.value));
        });
      }

      // If we got here, there is no current IoContext. We're going to perform the
      // module resolution synchronously and we do not have to worry about blocking any
      // i/o. We get here, for instance, when dynamic import is used at the top level of
      // a script (which is weird, but allowed).
      //
      // We do not need to use limitEnforcer.enterDynamicImportJs() here because this should
      // already be covered by the startup resource limiter.
      return js.resolvedPromise(handler());
    });
  }

  // Returns the (new) module registry instance held by this script, if any.
  // Deliberately not named getNewModuleRegistry(): that name belongs to the
  // capnp compatibility-flag getter, which must never be read directly
  // (registry selection always goes through isNewModuleRegistryEnabled() in
  // io/features.h), and keeping the names distinct keeps audits for the flag
  // getter greppable.
  kj::Maybe<const workerd::jsg::modules::ModuleRegistry&> tryGetNewModuleRegistry() const {
    return maybeNewModuleRegistry.map(
        [](auto& r) -> const workerd::jsg::modules::ModuleRegistry& { return *r; });
  }
};

namespace {

// Given an array of strings, return a valid serialized JSON string like:
//   {"flags":["minimal_subrequests",...]}
//
// Return null if the array is empty.
kj::Maybe<kj::String> makeCompatJson(kj::ArrayPtr<kj::StringPtr> enableFlags) {
  if (enableFlags.size() == 0) {
    return kj::none;
  }

  // Calculate the size of the string we're going to generate.
  constexpr auto PREFIX = "{\"flags\":["_kj;
  constexpr auto SUFFIX = "]}"_kj;
  uint size = std::accumulate(enableFlags.begin(), enableFlags.end(),
      // We need two quotes and one comma for each enable-flag past the first, plus a NUL char.
      PREFIX.size() + SUFFIX.size() + 3 * enableFlags.size(),
      [](uint z, kj::StringPtr s) { return z + s.size(); });

  kj::Vector<char> json(size);

  json.addAll(PREFIX);

  bool first = true;
  for (const auto& flag: enableFlags) {
    if (first) {
      first = false;
    } else {
      json.add(',');
    }

    json.add('"');

    for (auto& c: flag.asArray()) {
      // TODO(cleanup): Copied from simpleJsonStringCheck(). Hopefully this will
      //   go away forever soon.
      KJ_REQUIRE(c != '\"');
      KJ_REQUIRE(c != '\\');
      KJ_REQUIRE(c >= 0x20);
    }
    json.addAll(flag);

    json.add('"');
  }

  json.addAll(SUFFIX);
  json.add('\0');

  return kj::String(json.releaseAsArray());
}

// When a promise is created in a different IoContext, we need to use a
// kj::CrossThreadFulfiller in order to wait on it. The Waiter instance will
// be held on the Promise itself, and will be fulfilled/rejected when the
// promise is resolved or rejected. This will signal all of the waiters
// from other IoContexts.
//
// `tag` is the promise's context tag, identifying the IoContext that created it. The returned
// promise also resolves once that IoContext is destroyed, if only it can settle the promise;
// the caller must check whether the promise has settled.
jsg::Promise<void> addCrossThreadPromiseWaiter(
    jsg::Lock& js, v8::Local<v8::Promise>& promise, v8::Local<v8::Object> tag) {
  auto waiter = kj::newPromiseAndCrossThreadFulfiller<void>();

  struct Waiter: public kj::AtomicRefcounted {
    kj::Maybe<kj::Own<kj::CrossThreadPromiseFulfiller<void>>> fulfiller;
    void done() {
      KJ_IF_SOME(f, fulfiller) {
        // Done this way so that the fulfiller is released as soon as possible
        // when done as the JS promise may not clean up reactions right away.
        f->fulfill();
        fulfiller = kj::none;
      }
    }
    Waiter(kj::Own<kj::CrossThreadPromiseFulfiller<void>> fulfiller)
        : fulfiller(kj::mv(fulfiller)) {}
  };

  auto fulfiller = kj::atomicRefcounted<Waiter>(kj::mv(waiter.fulfiller));

  auto onSuccess = [waiter = kj::atomicAddRef(*fulfiller)](
                       jsg::Lock& js, jsg::Value value) mutable { waiter->done(); };

  auto onFailure = [waiter = kj::mv(fulfiller)](
                       jsg::Lock& js, jsg::Value exception) mutable { waiter->done(); };

  js.toPromise(promise).then(js, kj::mv(onSuccess), kj::mv(onFailure));

  kj::Promise<void> settled = kj::mv(waiter.promise);
  if (FeatureFlags::get(js).getHandleCrossRequestPromiseResolution()) {
    // Settlement from another IoContext is deferred to the creating IoContext (see the
    // PromiseCrossContextResolveCallback in Worker::Isolate's constructor), and dropped if it has
    // been destroyed. A promise still pending then can never settle, so stop waiting.
    auto& owner = jsg::unwrapOpaqueRef<kj::Own<IoCrossContextExecutor>>(js.v8Isolate, tag);
    settled = settled.exclusiveJoin(owner->whenTargetDestroyed());
  }

  return IoContext::current().awaitIo(js, kj::mv(settled));
}

struct HeapSnapshotDeleter: public kj::Disposer {
  static const HeapSnapshotDeleter INSTANCE;
  void disposeImpl(void* ptr) const override {
    auto snapshot = const_cast<v8::HeapSnapshot*>(static_cast<const v8::HeapSnapshot*>(ptr));
    snapshot->Delete();
  }
};
const HeapSnapshotDeleter HeapSnapshotDeleter::INSTANCE;

void messageCallback(v8::Local<v8::Message> msg, v8::Local<v8::Value>) {
  auto scriptLocation = kj::str(msg->GetScriptResourceName(), ":", msg->GetStartPosition());
  auto message = kj::str(msg->Get());
  KJ_LOG(ERROR, "NOSENTRY V8 message callback", message, scriptLocation, kj::getStackTrace());
}

// The console methods setupContext routes through handleLog (debug, error, info, log, warn).
struct ConsoleMethod {
  const char* name;
  v8::FunctionCallback callback;
};

// The C++ decorator template for console.* methods, parameterized by the embedder-data slot
// holding the method's saved original and by the method's log level.
template <jsg::ContextDataSlot slot, LogLevel level>
void consoleDecorator(const v8::FunctionCallbackInfo<v8::Value>& info);

constexpr ConsoleMethod kConsoleMethods[] = {
  {"debug", &consoleDecorator<jsg::ContextDataSlot::CONSOLE_ORIGINAL_DEBUG, LogLevel::DEBUG_>},
  {"error", &consoleDecorator<jsg::ContextDataSlot::CONSOLE_ORIGINAL_ERROR, LogLevel::ERROR>},
  {"info", &consoleDecorator<jsg::ContextDataSlot::CONSOLE_ORIGINAL_INFO, LogLevel::INFO>},
  {"log", &consoleDecorator<jsg::ContextDataSlot::CONSOLE_ORIGINAL_LOG, LogLevel::LOG>},
  {"warn", &consoleDecorator<jsg::ContextDataSlot::CONSOLE_ORIGINAL_WARN, LogLevel::WARN>},
};

constexpr size_t kConsoleMethodsCount = kj::size(kConsoleMethods);

// setupContext saves each method's original into the slot CONSOLE_ORIGINAL_DEBUG + i, so the
// table must hold exactly one entry per CONSOLE_ORIGINAL_* slot, in the same order.
static_assert(static_cast<int>(jsg::ContextDataSlot::CONSOLE_ORIGINAL_WARN) -
            static_cast<int>(jsg::ContextDataSlot::CONSOLE_ORIGINAL_DEBUG) + 1 ==
        static_cast<int>(kConsoleMethodsCount),
    "kConsoleMethods must have one entry per CONSOLE_ORIGINAL_* embedder-data slot, in slot order");

// The console methods that take a label, which setupContext wraps with consoleLabelDecorator.
constexpr const char* kConsoleLabelMethods[] = {
  "count", "countReset", "time", "timeLog", "timeEnd"};

// V8's builtins for kConsoleLabelMethods read the label only through the inspector's console
// delegate, and drop any error converting it. The Console spec converts the label to a string
// first and rethrows. The original builtin is the function's data.
void consoleLabelDecorator(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto isolate = info.GetIsolate();
  auto context = isolate->GetCurrentContext();
  v8::LocalVector<v8::Value> args(isolate, info.Length());
  for (int i = 0; i < info.Length(); ++i) {
    args[i] = info[i];
  }
  if (info.Length() > 0 && !info[0]->IsUndefined()) {
    v8::Local<v8::String> label;
    if (!info[0]->ToString(context).ToLocal(&label)) {
      return;
    }
    args[0] = label;
  }
  v8::Local<v8::Value> result;
  if (jsg::callbackData(info)
          .As<v8::Value>()
          .As<v8::Function>()
          ->Call(context, info.This(), args.size(), args.data())
          .ToLocal(&result)) {
    info.GetReturnValue().Set(result);
  }
}

}  // namespace

// The callbacks of the WebAssembly shims, defined with them below.
static void webAssemblyModuleHasInstance(const v8::FunctionCallbackInfo<v8::Value>& info);
static void registerTrackedWasmInstanceCallback(const v8::FunctionCallbackInfo<v8::Value>& info);

Worker::Isolate::Isolate(kj::Own<Api> apiParam,
    kj::Own<IsolateObserver> metricsParam,
    kj::StringPtr id,
    kj::Own<IsolateLimitEnforcer> limitEnforcerParam,
    InspectorPolicy inspectorPolicy,
    LoggingOptions loggingOptions)
    : metrics(kj::mv(metricsParam)),
      id(kj::str(id)),
      limitEnforcer(kj::mv(limitEnforcerParam)),
      cpuLimitNearlyExceededCallback(kj::MutexGuarded<kj::Maybe<kj::Function<void()>>>(kj::none)),
      api(kj::mv(apiParam)),
      loggingOptions(loggingOptions),
      featureFlagsForFl(makeCompatJson(decompileCompatibilityFlagsForFl(api->getFeatureFlags()))),
      impl(kj::heap<Impl>(*api, *metrics, *limitEnforcer, inspectorPolicy)),
      weakIsolateRef(WeakIsolateRef::wrap(this)),
      traceAsyncContextKey(kj::arc<jsg::AsyncContextFrame::StorageKey>()),
      userTraceAsyncContextKey(kj::arc<jsg::AsyncContextFrame::StorageKey>()) {
  api->setIsolateObserver(*metrics);
  metrics->createdWithUuid(getUuid());
  // A Perfetto session recording "workerd.async" also needs the isolate's state (only sessions
  // already running when the isolate is created see its contexts), and so does an inspector.
  auto asyncTraceConfig = metrics->getAsyncTraceConfig();
  if (asyncTraceConfig != kj::none || isAsyncTracePerfettoEnabled() ||
      impl->inspector != kj::none) {
    kj::Maybe<kj::Arc<const AsyncStackCapturer>> stackCapturer;
    KJ_IF_SOME(config, asyncTraceConfig) {
      if (config.stackDepth > 0) {
        stackCapturer = newAsyncStackCapturer(impl->v8Isolate, config.stackDepth);
      }
    }
    asyncTraceIsolate = kj::heap<AsyncTraceIsolate>(kj::mv(stackCapturer));
  }
  // We just created our isolate, so we don't need to use Isolate::Impl::Lock (nor an async lock).
  jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
    auto lock = api->lock(stackScope);
    auto features = api->getFeatureFlags();

    KJ_DASSERT(lock->v8Isolate->GetNumberOfDataSlots() >= jsg::SET_DATA_SLOTS_IN_USE);
    KJ_DASSERT(lock->v8Isolate->GetData(jsg::SET_DATA_ISOLATE) == nullptr);
    lock->v8Isolate->SetData(jsg::SET_DATA_ISOLATE, this);

    if (!util::Autogate::isEnabled(util::AutogateKey::NO_LOADING_MODE)) {
      // Lets the heap grow past its allocation limit instead of running a full GC during startup
      // and an early first request. V8 drops the mode by itself after 7 seconds;
      // completedRequest() ends it sooner.
      lock->v8Isolate->SetIsLoading(true);
      v8Loading.store(true);
    }

    // Never in multi-tenant processes: the hook slows down every promise in the isolate. Never in
    // a zygote either: it runs no traced turn, the hook would only leave a V8 handle (the private
    // symbol promise IDs are stored under) for CreateBlob() to reject, and the Worker started from
    // the snapshot installs a hook of its own.
    KJ_IF_SOME(config, asyncTraceConfig) {
      if (config.promises && asyncTraceIsolate != kj::none && !lock->isPreparingSnapshot()) {
        if (isMultiTenantProcess()) {
          KJ_LOG(ERROR, "ignoring AsyncTraceConfig::promises in a multi-tenant process");
        } else {
          asyncTracePromiseHook = AsyncTracePromiseHook::install(lock->v8Isolate);
        }
      }
    }

    for (auto& m: kConsoleMethods) {
      jsg::isolateRegisterExternalReference(
          lock->v8Isolate, reinterpret_cast<intptr_t>(m.callback));
    }
    jsg::isolateRegisterExternalReference(
        lock->v8Isolate, reinterpret_cast<intptr_t>(&consoleLabelDecorator));
    jsg::isolateRegisterExternalReference(
        lock->v8Isolate, reinterpret_cast<intptr_t>(&webAssemblyModuleHasInstance));
    jsg::isolateRegisterExternalReference(
        lock->v8Isolate, reinterpret_cast<intptr_t>(&registerTrackedWasmInstanceCallback));
    jsg::isolateRegisterExternalReference(lock->v8Isolate, jsg::getSyntheticModuleEvalRef());
    jsg::isolateRegisterExternalReference(
        lock->v8Isolate, jsg::modules::getSyntheticModuleEvaluationStepsRef());

    configureJsgIsolate(*lock, features);

    if (impl->inspector != kj::none || ::kj::_::Debug::shouldLog(::kj::LogSeverity::INFO)) {
      lock->setLoggerCallback([this](jsg::Lock& js, kj::StringPtr message) {
        if (impl->inspector != kj::none) {
          logMessage(js, static_cast<uint16_t>(cdp::LogType::WARNING), message);
        }
        KJ_LOG(INFO, "console warning", message);
      });
      lock->setErrorReporterCallback([this](jsg::Lock& js, kj::String desc,
                                         const jsg::JsValue& error, const jsg::JsMessage& message) {
        // Only add exception to trace when running within an I/O context with a tracer.
        KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
          KJ_IF_SOME(tracer, ioContext.getWorkerTracer()) {
            addExceptionToTrace(js, ioContext, tracer, kj::none,
                UncaughtExceptionSource::REQUEST_HANDLER, error,
                api->getErrorInterfaceTypeHandler(js));
          }
        }

        KJ_IF_SOME(i, impl->inspector) {
          jsg::sendExceptionToInspector(js, *i.get(), kj::str(desc), error, message);
        }

        // Run with --verbose to log JS exceptions to stderr. Useful when running tests.
        KJ_LOG(INFO, "uncaught exception", desc);
      });
    }

    // If no message listeners are registered, then the default message reporter writes errors to
    // stdout. Add a callback that instead writes the message to KJ_LOG
    lock->v8Isolate->AddMessageListener(messageCallback);
    jsg::isolateRegisterExternalReference(
        lock->v8Isolate, reinterpret_cast<intptr_t>(&messageCallback));

    // This notification has no lasting effect: V8 handles it synchronously because we hold the
    // lock, then resets the level to "none" before returning. Its only GC action at "moderate" is
    // starting incremental marking, which we disable. What it does do is empty the isolate group's
    // memory pools, which the whole process shares.
    lock->v8Isolate->MemoryPressureNotification(v8::MemoryPressureLevel::kModerate);

    // Register GC prologue and epilogue callbacks so that the current lock can release tracked
    // WebAssembly instances and count the full collections it pays for.
    lock->v8Isolate->AddGCPrologueCallback(
        [](v8::Isolate* isolate, v8::GCType type, v8::GCCallbackFlags flags, void* data) noexcept {
      // We assume that a v8::Locker is alive during GC.
      KJ_DASSERT(v8::Locker::IsLocked(isolate));
      auto& self = *reinterpret_cast<Isolate*>(data);
      // However, currentLock might not be available, if (like in our Worker::Isolate constructor) we
      // don't use a Worker::Isolate::Impl::Lock.
      KJ_IF_SOME(currentLock, self.impl->currentLock) {
        currentLock.gcPrologue();
      }
    }, this);
    lock->v8Isolate->AddGCEpilogueCallback(
        [](v8::Isolate* isolate, v8::GCType type, v8::GCCallbackFlags flags, void* data) noexcept {
      // We make similar assumptions about v8::Locker and currentLock as in the prologue callback.
      KJ_DASSERT(v8::Locker::IsLocked(isolate));
      auto& self = *reinterpret_cast<Isolate*>(data);
      KJ_IF_SOME(currentLock, self.impl->currentLock) {
        currentLock.gcEpilogue(type);
      }
    }, this);
    lock->v8Isolate->SetPromiseRejectCallback([](v8::PromiseRejectMessage message) {
      // TODO(cleanup): IoContext doesn't really need to be involved here. We are trying to call
      // a method of ServiceWorkerGlobalScope, which is the context object. So we should be able to
      // do something like unwrap(lock, isolate->GetCurrentContext()).emitPromiseRejection().
      // However, JSG doesn't currently provide an easy way to do this.
      KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
        try {
          ioContext.getCurrentLock().reportPromiseRejectEvent(message);
        } catch (jsg::JsExceptionThrown&) {
          // V8 expects us to just return.
          return;
        } catch (kj::Exception& e) {
          // A C++ exception must not unwind through V8's frames.
          LOG_EXCEPTION("promiseRejectCallback", e);
        }
      }
    });

    // The PromiseCrossContextCallback is used to allow cross-IoContext promise following.
    // When the IoContext scope is entered, we set the "promise context tag" associated
    // with the IoContext on the Isolate that is locked. Any Promise that is created within
    // that scope will be tagged with the same promise context tag. When an attempt to
    // follow a promise occurs (e.g. either using Promise.prototype.then() or await, etc)
    // our patched v8 logic will check to see if the followed promise's tag matches the
    // current Isolate tag. If they do not, then v8 will invoke this callback. The promise
    // here is the promise that belongs to a different IoContext.
    lock->v8Isolate->SetPromiseCrossContextCallback(
        [](v8::Local<v8::Context> context, v8::Local<v8::Promise> promise,
            v8::Local<v8::Object> tag) -> v8::MaybeLocal<v8::Promise> {
      auto& js = jsg::Lock::current();
      try {
        // Generally this condition is only going to happen when using dynamic imports.
        // It should not be common.
        JSG_REQUIRE(IoContext::hasCurrent(), Error,
            "Unable to wait on a promise created within a request when not running within a "
            "request.");

        // If the promise belongs to the current IoContext under an earlier promise context tag
        // (for example, created before prepareForOnHibernate() reset the tag), follow it directly.
        auto& owner = jsg::unwrapOpaqueRef<kj::Own<IoCrossContextExecutor>>(js.v8Isolate, tag);
        if (owner->isCurrent()) {
          return promise;
        }

        return js.wrapSimplePromise(
            addCrossThreadPromiseWaiter(js, promise, tag)
                .then(js, [promise = js.v8Ref(promise.As<v8::Value>())](jsg::Lock& js) mutable {
          // The waiter also resolves once the creating IoContext is gone, if that leaves the
          // promise unable to settle.
          JSG_REQUIRE(promise.getHandle(js).As<v8::Promise>()->State() !=
                  v8::Promise::PromiseState::kPending,
              Error,
              "This promise was created by a request that has since ended, so it can never "
              "settle. With the handle_cross_request_promise_resolution compatibility flag, a "
              "promise can only settle in the request that created it, and settling it after "
              "that request ends is dropped.");
          // Once the waiter has been resolved, return the now settled promise.
          // Since the promise has been settled, it is now safe to access from
          // other requests. Note that the resolved value of the promise still
          // might not be safe to access! (e.g. if it contains any IoOwns attached
          // to the other request IoContext).
          return kj::mv(promise);
        }));
      } catch (jsg::JsExceptionThrown&) {
        // Exceptions here are generally unexpected but possible because the jsg::Promise
        // then can fail if the isolate is in the process of being torn down. Let's just
        // return control back to V8 which should handle the case.
        return v8::MaybeLocal<v8::Promise>();
      } catch (...) {
        auto ex = kj::getCaughtExceptionAsKj();
        KJ_LOG(ERROR, "Setting promise cross context follower failed unexpectedly", ex);
        jsg::throwInternalError(js.v8Isolate, kj::mv(ex));
        return v8::MaybeLocal<v8::Promise>();
      }
    });

    // The PromiseCrossContextResolveCallback is used to ensure that promise reactions
    // are only scheduled on the microtask queue from the appropriate IoContext for the
    // promise. Huh? Yeah, that's not super clear... let me explain a bit more.
    // Every request runs in its own IoContext.
    // Some I/O objects are bound to the IoContext when they are created.
    // If these objects are accessed from the wrong IoContext, things blow up.
    // If I create a promise in one request and pass the resolve/reject functions
    // off to a different request, bad things can happen because the IoContext can
    // actually change in the promise continuation. Take the following case for example:
    //
    // In request one:
    //
    //  const ab = AbortSignal.abort();  // AbortSignal is bound to the IoContext
    //  const { promise, resolve } = Promise.withResolvers();
    //  globalThis.resolve = resolve;
    //  await promise;
    //  console.log(ab.aborted);
    //
    // In request two:
    //
    //  globalThis.resolve();
    //
    // What previously would happen is that the `console.log(ab.aborted) after the
    // `await promise` in request one would fail with an error because the current
    // IoContext would change! (it would be the IoContext from request two!).
    //
    // That's bad.
    //
    // So this callback is added to ensure that the promise reactions for the promise
    // being resolved are not scheduled until we are back in the correct IoContext for
    // the promise.
    //
    // This happens by (ab)using the DeleteQueue that is specific to the owning
    // IoContext. When the IoContext is entered, the isolate is updated with a
    // current "promise tag". Whenever a promise is created, it is associated with
    // the isolate's current tag. Whenever a promise is followed (calling .then, etc),
    // we check the tag and arrange for a cross-thread resolve. When the promise is
    // resolved or rejected, we check the tag also. If the promise tag and the current
    // isolate tag do not match, the function below is called.
    if (features.getHandleCrossRequestPromiseResolution()) {
      lock->v8Isolate->SetPromiseCrossContextResolveCallback(
          [](v8::Isolate* isolate, v8::Local<v8::Value> tag, v8::Local<v8::Data> reactions,
              v8::Local<v8::Value> argument,
              std::function<void(v8::Isolate * isolate, v8::Local<v8::Data> reactions,
                  v8::Local<v8::Value> argument)> callback) -> v8::Maybe<void> {
        try {
          auto& js = jsg::Lock::from(isolate);

          // The promise tag is generally opaque except for right here. The tag
          // wraps an instanceof kj::Own<IoCrossContextExecutor>, which wraps an atomically
          // refcounted pointer to the DeleteQueue for the correct isolate.
          // We simply pass the given callback, reactions, and argument to
          // a function that will be added to the queue inside DeleteQueue.
          // Adding the task to the delete queue also signals the IoContext
          // that it should wake up and run it. See DeleteQueue::scheduleAction()
          // for when it runs, and for what happens if the IoContext is
          // destroyed first.
          auto& ref = jsg::unwrapOpaqueRef<kj::Own<IoCrossContextExecutor>>(isolate, tag);
          if (ref->isCurrent()) {
            // Same IoContext under an earlier promise context tag (e.g. onHibernate settling a
            // promise created before prepareForOnHibernate() reset the tag): settle inline rather
            // than routing through DeleteQueue, which drops stale generations.
            callback(isolate, reactions, argument);
            return v8::JustVoid();
          }
          ref->execute(js,
              [reactions = jsg::Data(isolate, reactions), argument = jsg::V8Ref(isolate, argument),
                  callback = kj::mv(callback)](jsg::Lock& js) mutable {
            callback(js.v8Isolate, reactions.getHandle(js), argument.getHandle(js));
          });
          return v8::JustVoid();
        } catch (jsg::JsExceptionThrown&) {
          // Exceptions here are generally unexpected but possible because the jsg::Promise
          // then can fail if the isolate is in the process of being torn down. Let's just
          // return control back to V8 which should handle the case.
          // Note that errors thrown here and below should cause the resolve() or reject()
          // function calls to throw, which is unusual. Just important to keep that in mind.
          // Most likely errors thrown here are fatal so that should be OK.
          return v8::Nothing<void>();
        } catch (...) {
          jsg::throwInternalError(isolate, kj::getCaughtExceptionAsKj());
          return v8::Nothing<void>();
        }
      });
    }
  });
}

namespace {

// Closes the isolate's code cache production window without producing anything.
void discardDeferredCodeCaches(jsg::Lock& js) {
  KJ_IF_SOME(codeCache, jsg::IsolateBase::from(js.v8Isolate).tryGetCodeCache()) {
    codeCache.discardDeferred();
  }
}

// Makes the isolate's code cache forget the addresses of the sources given to
// prepareCodeCaches(), which are only guaranteed to be alive while the Script is constructed.
void forgetPreparedCodeCacheSources(jsg::Lock& js) {
  KJ_IF_SOME(codeCache, jsg::IsolateBase::from(js.v8Isolate).tryGetCodeCache()) {
    codeCache.forgetPreparedSources();
  }
}

// Hashes the worker code that a Script and its Worker compile from `source` and looks it up in the
// code cache store, so that neither is charged to the startup CPU limit, which the validator
// (which has no store) never pays.
void prepareCodeCaches(jsg::IsolateCodeCache& codeCache,
    const Worker::Script::Source& source,
    kj::Maybe<const jsg::modules::ModuleRegistry&> newModuleRegistry) {
  using Unit = jsg::CodeCacheKey::Unit;
  KJ_SWITCH_ONEOF(source.variant) {
    KJ_CASE_ONEOF(script, Worker::Script::ScriptSource) {
      codeCache.prepare(Unit::CLASSIC_SCRIPT, script.mainScript);
    }
    KJ_CASE_ONEOF(modulesSource, Worker::Script::ModulesSource) {
      KJ_IF_SOME(registry, newModuleRegistry) {
        // The registry compiles modules when they are first imported, so this looks up every
        // bundle module, imported at startup or not.
        for (auto& key: registry.getBundleCodeCacheKeys()) {
          codeCache.prepare(key);
        }
      } else {
        for (auto& module: modulesSource.modules) {
          KJ_IF_SOME(esModule, module.content.tryGet<Worker::Script::EsModule>()) {
            codeCache.prepare(Unit::LEGACY_REGISTRY_ESM, esModule.body);
          }
        }
      }
    }
  }
}

}  // namespace

Worker::Script::Script(kj::Own<const Isolate> isolateParam,
    kj::StringPtr id,
    const Script::Source& source,
    IsolateObserver::StartType startType,
    kj::Maybe<ValidationErrorReporter&> errorReporter,
    kj::Maybe<kj::Own<api::pyodide::ArtifactBundler_State>> artifacts,
    SpanParent parentSpan,
    kj::Own<workerd::VirtualFileSystem> vfs,
    kj::Maybe<kj::Arc<workerd::jsg::modules::ModuleRegistry>> maybeNewModuleRegistry)
    : isolate(kj::mv(isolateParam)),
      id(kj::str(id)),
      modular(source.variant.is<ModulesSource>()),
      python(modular && source.variant.get<ModulesSource>().isPython),
      impl(kj::heap<Impl>(kj::mv(vfs), kj::mv(maybeNewModuleRegistry))),
      dynamicEnvBuilder(source.dynamicEnvBuilder.map(
          [](const auto& inst) -> kj::Arc<DynamicEnvBuilder> { return inst.addRef(); })) {
  // The caller must pass a module registry instance if and only if the
  // worker's configuration enables the new module registry: which registry a
  // worker uses is decided by isNewModuleRegistryEnabled() (io/features.h),
  // and the isolate, the context, and this Script must all agree on it. A
  // mismatch would silently split the worker across the two registries --
  // module resolution would dispatch on the isolate's new-module-registry bit
  // while the context has the other registry installed in the (untyped)
  // module registry context slot, type-confusing the first resolution.
  KJ_REQUIRE(isNewModuleRegistryEnabled(isolate->getApi().getFeatureFlags()) ==
          (impl->maybeNewModuleRegistry != kj::none),
      "a module registry instance must be passed to Worker::Script if and only if the worker's "
      "compatibility flags enable the new module registry");

  isolate->metrics->scriptSourceLoaded(computeScriptSourceStats(source));
  auto parseMetrics = isolate->metrics->parse(startType);
  // TODO(perf): It could make sense to take an async lock when constructing a script if we
  //   co-locate multiple scripts in the same isolate. As of this writing, we do not, except in
  //   previews, where it doesn't matter. If we ever do co-locate multiple scripts in the same
  //   isolate, we may wish to make the RequestObserver object available here, in order to
  //   attribute lock timing to that request.
  jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
    Isolate::Impl::Lock recordedLock(
        *isolate, Worker::Lock::TakeSynchronously(kj::none), stackScope);
    auto& lock = *recordedLock.lock;

    // If we throw an exception, it's important that `impl` is destroyed under lock.
    KJ_ON_SCOPE_FAILURE({
      auto implToDestroy = kj::mv(impl);
      KJ_IF_SOME(c, implToDestroy->moduleContext) {
        recordedLock.disposeContext(kj::mv(c));
      } else {
        // Else block to avoid dangling else clang warning.
      }
      KJ_IF_SOME(c, implToDestroy->firstWorkerContext) {
        recordedLock.disposeContext(kj::mv(c));
      } else {
        // Else block to avoid dangling else clang warning.
      }
      discardDeferredCodeCaches(lock);
    });

    // Code caches for the code compiled here are produced once the Worker constructor has run
    // the top level, which compiles the functions that run there.
    KJ_IF_SOME(codeCache, jsg::IsolateBase::from(lock.v8Isolate).tryGetCodeCache()) {
      codeCache.deferProduction();
      prepareCodeCaches(codeCache, source, impl->tryGetNewModuleRegistry());
    }
    // `source` is only guaranteed to be alive until this constructor returns.
    KJ_DEFER(forgetPreparedCodeCacheSources(lock));

    lock.withinHandleScope([&] {
      if (isolate->impl->inspector != kj::none || errorReporter != kj::none) {
        lock.v8Isolate->SetCaptureStackTraceForUncaughtExceptions(true);
      }

      v8::Local<v8::Context> context;
      if (modular) {
        // Modules can't be compiled for multiple contexts. We need to create the real context now.
        auto& mContext = impl->moduleContext.emplace(newContext(lock));
        context = mContext.getHandle(lock);
        recordedLock.setupContext(context);

        perIsolateBootstrap(isolate->getApi(), lock, context);
        // TODO(soon): The post-snapshot call should be called only after
        // the snapshot is restored to apply anything that is compat flagged.
        // It's here, immediately after perIsolateBootstrap for now but needs
        // to be correctly placed.
        perIsolateBootstrapPostSnapshot(isolate->getApi(), lock, context);

        // After the bootstrap, which under TS_EVENT_TARGET holds the global scope's listeners.
        JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& js) {
          api::JsEventTarget::from(js, *mContext).enableWarningOnSpecialEvents(js);
        });

        if (lock.isStartingFromSnapshot()) {
          auto& isolateBase = jsg::IsolateBase::from(lock.v8Isolate);
          const auto& artifact = isolateBase.finalizedSnapshotArtifact();

          // The zygote's global scope state (process, Buffer) carries over to the fresh one.
          KJ_IF_SOME(index, artifact.globalScopeStateIndex) {
            JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& js) {
              mContext->restoreSnapshotState(
                  js, jsg::JsObject(isolateBase.extractOnceFromSnapshot(context, index)));
            });
          }

          JSG_WITHIN_CONTEXT_SCOPE(
              lock, context, [&](jsg::Lock& js) { mContext->restoreRejectionListenerCount(js); });

          // Re-register the zygote's top-level event listeners on the fresh global scope, in
          // C++ and as they were registered: the callback and receiver the zygote's registration
          // derived, with its once, passive and capture options. Nothing here runs JavaScript or
          // reads the global's (possibly replaced) addEventListener. The identities and callbacks
          // live in the snapshot heap, so their closures and module state stay shared with the
          // baked module graph.
          if (!artifact.listenerRecords.empty()) {
            auto& callbackHandler = KJ_ASSERT_NONNULL(
                isolate->getApi().tryGetEventListenerCallbackTypeHandler(lock),
                "START_FROM_SNAPSHOT: the snapshot has top-level listeners this Api cannot restore");
            JSG_WITHIN_CONTEXT_SCOPE(lock, context, ([&](jsg::Lock& js) {
              for (auto& rec: artifact.listenerRecords) {
                auto identity = isolateBase.extractOnceFromSnapshot(context, rec.identityIndex);
                auto callbackValue =
                    isolateBase.extractValueOnceFromSnapshot(context, rec.callbackIndex);
                auto receiver =
                    isolateBase.extractValueOnceFromSnapshot(context, rec.receiverIndex);
                auto callback = KJ_ASSERT_NONNULL(callbackHandler.tryUnwrap(js, callbackValue),
                    "START_FROM_SNAPSHOT: a recorded listener callback is not a function",
                    rec.type);
                callback.setReceiver(js.v8Ref(receiver));
                mContext->restoreSnapshotListener(js, rec.type, identity, kj::mv(callback),
                    {.once = rec.once, .passive = rec.passive, .capture = rec.capture});
              }
            }));
          }
        }
      } else {
        // The script is compiled independent of any context, but V8 requires an active one.
        // Compile in the context that the first Worker will run in, rather than deserializing
        // a throwaway context first.
        context = impl->firstWorkerContext.emplace(newContext(lock)).getHandle(lock);
      }

      JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& js) {
        // We need to register this context with the inspector, otherwise errors won't be
        // reported. But we want it to be un-registered as soon as the script has been
        // compiled, otherwise the inspector will end up with multiple contexts active which
        // is very confusing for the user (since they'll have to select from the drop-down
        // which context to use).
        //
        // (For modules, the context was already registered by `setupContext()`, above.
        KJ_IF_SOME(i, isolate->impl->inspector) {
          if (!modular) {
            i.get()->contextCreated(v8_inspector::V8ContextInfo(
                context, 1, jsg::toInspectorStringView("Compiler").stringView));
          }
        } else {
        }  // Here to squash a compiler warning
        KJ_DEFER({
          if (!modular) {
            KJ_IF_SOME(i, isolate->impl->inspector) {
              i.get()->contextDestroyed(context);
            } else {
            }  // Here to squash a compiler warning
          }
        });

        // NOLINTNEXTLINE(custom-raw-v8-trycatch): reportStartupError() resets it first.
        v8::TryCatch catcher(lock.v8Isolate);
        ExceptionOrDuration limitErrorOrTime = 0 * kj::NANOSECONDS;

        try {
          try {
            KJ_SWITCH_ONEOF(source.variant) {
              KJ_CASE_ONEOF(script, ScriptSource) {
                // This path is used for the older, service worker syntax workers.

                if (script.capnpSchemas.size() > 0) {
                  // const_cast OK because we hold the isolate lock.
                  auto& schemaLoader = const_cast<capnp::SchemaLoader&>(getSchemaLoader());
                  for (auto node: script.capnpSchemas) {
                    schemaLoader.load(node);
                  }
                }

                impl->globals =
                    isolate->getApi().compileServiceWorkerGlobals(lock, script, *isolate);

                {
                  // It's unclear to me if CompileUnboundScript() can get trapped in any
                  // infinite loops or excessively-expensive computation requiring a time
                  // limit. We'll go ahead and apply a time limit just to be safe. Don't
                  // add it to the rollover bank, though.
                  auto limitScope =
                      isolate->getLimitEnforcer().enterStartupJs(lock, limitErrorOrTime);
                  impl->unboundScriptOrMainModule = jsg::NonModuleScript::compileWorkerScript(
                      lock, script.mainScript, script.mainScriptName);
                }
              }

              KJ_CASE_ONEOF(modulesSource, ModulesSource) {
                // This path is used for the new ESM worker syntax.

                if (modulesSource.capnpSchemas.size() > 0) {
                  // const_cast OK because we hold the isolate lock.
                  auto& schemaLoader = const_cast<capnp::SchemaLoader&>(getSchemaLoader());
                  for (auto node: modulesSource.capnpSchemas) {
                    schemaLoader.load(node);
                  }
                }

                if (!isNewModuleRegistryEnabled(isolate->getApi().getFeatureFlags())) {
                  kj::Own<void> limitScope;
                  if (modulesSource.isPython) {
                    limitScope =
                        isolate->getLimitEnforcer().enterStartupPython(js, limitErrorOrTime);
                  } else {
                    limitScope = isolate->getLimitEnforcer().enterStartupJs(js, limitErrorOrTime);
                  }
                  auto& registry = *jsg::ModuleRegistry::from(lock);
                  impl->configureDynamicImports(lock, registry);

                  // TODO(later): Remove the legacy-registry snapshot support once new_module_registry
                  // is the default.
                  //
                  // Hand the registry every module handle baked into the context snapshot
                  // before the entries are registered: compileModules() then registers each
                  // bundle ES module the zygote instantiated around its baked instance instead
                  // of compiling it again, and applySnapshotSeeds() below seeds or overwrites
                  // every other entry. compileModules() must still run: it registers the builtin
                  // source/callback entries that stay lazily compilable for modules the zygote
                  // never touched, and materializing a callback entry rebuilds C++ state (CJS
                  // providers, capnp scopes) that the snapshot cannot carry. Without this the
                  // baked main-module graph and runtime import()/require() yield two module
                  // graphs (e.g. two Buffer.prototype identities).
                  if (lock.isStartingFromSnapshot()) {
                    const auto& artifact =
                        jsg::IsolateBase::from(lock.v8Isolate).finalizedSnapshotArtifact();
                    for (auto& rec: artifact.moduleRecords) {
                      v8::Local<v8::Data> data;
                      KJ_REQUIRE(
                          context->GetDataFromSnapshotOnce<v8::Data>(rec.dataIndex).ToLocal(&data),
                          "START_FROM_SNAPSHOT: module snapshot data missing", rec.specifier,
                          rec.dataIndex);
                      registry.addSnapshotSeed(js, rec.specifier,
                          static_cast<jsg::ModuleRegistry::Type>(rec.moduleType),
                          static_cast<jsg::ModuleRegistry::SnapshotHandleKind>(rec.handleKind),
                          data);
                    }
                  }
                  isolate->getApi().compileModules(
                      lock, modulesSource, *isolate, kj::mv(artifacts), parentSpan.addRef());
                  if (lock.isStartingFromSnapshot()) {
                    // Every pinned module has an entry by now: only modules of a fallback service
                    // are registered lazily, and a Worker with one never gets a snapshot.
                    registry.applySnapshotSeeds(js, [&](kj::StringPtr specifier) {
                      KJ_FAIL_REQUIRE(
                          "START_FROM_SNAPSHOT: pinned module has no registry entry", specifier);
                    });
                  }
                }
                // The main module name comes from the uploaded bundle, so a name that is not a
                // relative path is the user's error rather than an internal one.
                KJ_TRY {
                  impl->unboundScriptOrMainModule = kj::Path::parse(modulesSource.mainModule);
                }
                KJ_CATCH(e) {
                  // The parse error is about kj::Path, so it would not help the user.
                  (void)e;
                  JSG_FAIL_REQUIRE(TypeError, "Invalid main module name \"",
                      kj::encodeCEscape(modulesSource.mainModule),
                      "\": it must be a relative path that stays within the bundle and contains "
                      "no NUL characters.");
                }
              }
            }

            parseMetrics->done();
          } catch (const kj::Exception& e) {
            lock.throwException(e.clone());
            // lock.throwException() here will throw a jsg::JsExceptionThrown which we catch
            // in the outer try/catch.
          }
        } catch (const jsg::JsExceptionThrown&) {
          reportStartupError(id, lock, isolate->impl->inspector, isolate->getLimitEnforcer(),
              kj::mv(limitErrorOrTime), catcher, errorReporter, impl->permanentException,
              parentSpan.addRef(), dynamicEnvBuilder != kj::none);
        }
      });
    });
  });
}

void Worker::Script::installVirtualFileSystemOnContext(v8::Local<v8::Context> context) const {
  jsg::setAlignedPointerInEmbedderData(context, jsg::ContextPointerSlot::VIRTUAL_FILE_SYSTEM,
      const_cast<VirtualFileSystem*>(impl->vfs.get()));
}

jsg::JsContext<api::ServiceWorkerGlobalScope> Worker::Script::newContext(jsg::Lock& lock) const {
  return isolate->getApi().newContext(lock,
      {
        .newModuleRegistry = impl->tryGetNewModuleRegistry(),
        .schemaLoader = getSchemaLoader(),
      });
}

const capnp::SchemaLoader& Worker::Script::getSchemaLoader() const {
  KJ_IF_SOME(moduleRegistry, impl->maybeNewModuleRegistry) {
    return moduleRegistry->getSchemaLoader();
  } else {
    return *KJ_ASSERT_NONNULL(impl->maybeSchemaLoader);
  }
}

kj::Own<const Worker::Isolate::WeakIsolateRef> Worker::Isolate::getWeakRef() const {
  return weakIsolateRef->addRef();
}

kj::StringPtr Worker::Isolate::getUuid() const {
  // The creation observer requests the UUID for every isolate. Other metrics callers can access
  // it without an isolate lock; kj::Lazy makes initialization and access thread-safe.
  return impl->uuid.get(
      [](kj::SpaceFor<kj::String>& space) { return space.construct(randomUUID(kj::none)); });
}

Worker::Isolate::~Isolate() noexcept(false) {
  metrics->teardownStarted();

  // Update the isolate stats one last time to make sure we're accurate for cleanup in
  // `evicted()`.
  limitEnforcer->reportMetrics(*metrics);

  metrics->evicted();
  weakIsolateRef->invalidate();
  // The cpuLimitNearlyExceededCallback may hold references to objects owned by the isolate and
  // their destructors need the isolate to still exist. So destroy them before we destroy the
  // isolate.
  *cpuLimitNearlyExceededCallback.lockExclusive() = kj::none;

  // Make sure to destroy things under lock. This lock should never be contended since the isolate
  // is about to be destroyed, but we have to take the lock in order to enter the isolate.
  // It's also important that we lock one last time, in order to destroy any remaining workers in
  // worker destruction queue.
  jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
    Isolate::Impl::Lock recordedLock(*this, Worker::Lock::TakeSynchronously(kj::none), stackScope);
    metrics->teardownLockAcquired();
    auto inspector = kj::mv(impl->inspector);
    auto dropTraceAsyncContextKey = kj::mv(traceAsyncContextKey);
    auto dropUserTraceAsyncContextKey = kj::mv(userTraceAsyncContextKey);
    // Holds a v8::Global.
    auto dropPromiseHook = kj::mv(asyncTracePromiseHook);
    // The Rust Realm must be dropped under lock since Realm::drop() accesses V8 globals
    // and calls drop functions that may interact with V8.
    auto dropRealm = kj::mv(impl->realm);

    // Release all tracked WASM instance entries while V8 is still alive. Each entry holds a
    // shared_ptr<v8::BackingStore> whose destructor who needs the isolate to still be alive.
    // This is analogous to the cpuTimeLimitNearlyExceededCallback detaching above ^^^
    limitEnforcer->getTrackedWasmInstances().clear(*recordedLock.lock);

    // V8 can't dispose of an isolate whose sampling heap profiler is running: its heap teardown
    // destroys the heap's spaces before the profiler, whose destructor then removes its allocation
    // observers from them. Stopping it when none is running does nothing.
    recordedLock.lock->v8Isolate->GetHeapProfiler()->StopSamplingHeapProfiler();
  });
}

Worker::Script::~Script() noexcept(false) {
  // Make sure to destroy things under lock.
  // TODO(perf): It could make sense to try to obtain an async lock before destroying a script if
  //   multiple scripts are co-located in the same isolate. As of this writing, that doesn't happen
  //   except in preview. In any case, Scripts are destroyed in the GC thread, where we don't care
  //   too much about lock latency.
  jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
    Isolate::Impl::Lock recordedLock(
        *isolate, Worker::Lock::TakeSynchronously(kj::none), stackScope);
    KJ_IF_SOME(c, impl->moduleContext) {
      recordedLock.disposeContext(kj::mv(c));
    }
    KJ_IF_SOME(c, impl->firstWorkerContext) {
      recordedLock.disposeContext(kj::mv(c));
    }
    impl = nullptr;
    // A Worker closes the code cache production window that the constructor opened. If no
    // Worker ran this script, close it here, so that the elections it holds do not keep other
    // isolates from producing those caches.
    discardDeferredCodeCaches(*recordedLock.lock);
  });
}

const Worker::Isolate& Worker::Isolate::from(jsg::Lock& js) {
  return from(js.v8Isolate);
}

const Worker::Isolate& Worker::Isolate::from(v8::Isolate* isolate) {
  auto ptr = isolate->GetData(jsg::SET_DATA_ISOLATE);
  KJ_ASSERT(ptr != nullptr);
  return *static_cast<const Worker::Isolate*>(ptr);
}

bool Worker::Isolate::Impl::Lock::checkInWithLimitEnforcer(Worker::Isolate& isolate) {
  shouldReportIsolateMetrics = true;
  return limitEnforcer.exitJs(*lock);
}

kj::Maybe<kj::Function<void()>> Worker::Isolate::getCpuLimitNearlyExceededCallback() const {
  auto lock = cpuLimitNearlyExceededCallback.lockExclusive();
  KJ_IF_SOME(cb, *lock) {
    return cb.reference();
  }
  return kj::none;
}

void Worker::Isolate::setCpuLimitNearlyExceededCallback(kj::Function<void()> cb) const {
  auto lock = cpuLimitNearlyExceededCallback.lockExclusive();
  // Make sure we don't reassign the callback so we don't invalidate references we've passed out.
  if (*lock == kj::none) {
    *lock = kj::mv(cb);
    return;
  }
  kj::throwExceptionUnlessUnwinding(KJ_EXCEPTION(
      FAILED, "Python Workers Internal Error: CpuLimitNearlyExceededCallback already set"));
}

void Worker::Isolate::registerTrackedWasmInstance(jsg::Lock& js,
    v8::Local<v8::Object> instance,
    kj::Array<kj::byte> memory,
    kj::Maybe<uint32_t> signalOffset,
    kj::Maybe<uint32_t> terminatedOffset) const {
  // Register the WASM module for receiving shutdown signals. The signal handler will
  // iterate the list unconditionally when CPU time is nearly exhausted.
  KJ_IF_SOME(entry,
      limitEnforcer->getTrackedWasmInstances().registerSignal(
          js, kj::mv(memory), signalOffset, terminatedOffset)) {
    // Set up a weak reference to the instance. When V8 collects it, the handle becomes
    // empty and the GC prologue filter removes the entry, releasing the strong memory ref.
    entry.instanceRef.Reset(js.v8Isolate, instance);
    entry.instanceRef.SetWeak();
  }
}

// EW-1319: Set WebAssembly.Module @@HasInstance
//
// The instanceof operator can be changed by setting the @@HasInstance method
// on the object, https://tc39.es/ecma262/#sec-instanceofoperator.
static void webAssemblyModuleHasInstance(const v8::FunctionCallbackInfo<v8::Value>& info) {
  jsg::Lock::from(info.GetIsolate()).withinHandleScope([&] {
    info.GetReturnValue().Set(info[0]->IsWasmModuleObject());
  });
}

void setWebAssemblyModuleHasInstance(jsg::Lock& lock, v8::Local<v8::Context> context) {
  JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& lock) {
    v8::Local<v8::Function> function =
        jsg::check(v8::Function::New(context, &webAssemblyModuleHasInstance));

    auto webAssembly =
        KJ_ASSERT_NONNULL(lock.global().get(lock, "WebAssembly").tryCast<jsg::JsObject>());
    auto module = KJ_ASSERT_NONNULL(webAssembly.get(lock, "Module").tryCast<jsg::JsObject>());

    jsg::check(v8::Local<v8::Object>(module)->DefineOwnProperty(
        context, v8::Symbol::GetHasInstance(lock.v8Isolate), function));
  });
}

// Where a zygote's global object keeps the {instance, memory, signalOffset, terminatedOffset}
// tuples of the tracked instances its top-level code created: the zygote's C++ state doesn't
// survive the startup snapshot, so a context restored from it registers them
// (registerPendingTrackedWasmInstances()).
static v8::Local<v8::Private> pendingTrackedWasmInstancesKey(v8::Isolate* isolate) {
  return v8::Private::ForApi(
      isolate, jsg::v8StrIntern(isolate, "workerd:pendingTrackedWasmInstances"_kj));
}

static void registerTrackedWasmInstanceImpl(jsg::Lock& js,
    v8::Local<v8::Object> instance,
    v8::Local<v8::WasmMemoryObject> memory,
    double signalRaw,
    double terminatedRaw) {
  // signalOffset is -1 when __instance_signal was not exported.
  kj::Maybe<uint32_t> signalOffset;
  if (signalRaw >= 0) {
    signalOffset = static_cast<uint32_t>(signalRaw);
  }
  // terminatedOffset is -1 when __instance_terminated was not exported.
  kj::Maybe<uint32_t> terminatedOffset;
  if (terminatedRaw >= 0) {
    terminatedOffset = static_cast<uint32_t>(terminatedRaw);
  }
  auto backingStore = memory->GetBuffer()->GetBackingStore();
  auto wasmMemory =
      kj::arrayPtr(static_cast<kj::byte*>(backingStore->Data()), backingStore->ByteLength())
          .attach(kj::mv(backingStore));
  KJ_IF_SOME(e, kj::runCatchingExceptions([&] {
    Worker::Isolate::from(js).registerTrackedWasmInstance(
        js, instance, kj::mv(wasmMemory), signalOffset, terminatedOffset);
  })) {
    js.v8Isolate->ThrowException(js.exceptionToJs(kj::mv(e)).getHandle(js));
  }
}

// Top-level code in a zygote whose snapshot can hold wasm objects: records the tuple for the
// restored context.
static void recordPendingTrackedWasmInstance(
    jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto context = js.v8Context();
  auto global = context->Global();
  auto key = pendingTrackedWasmInstancesKey(js.v8Isolate);
  v8::Local<v8::Value> pending = jsg::check(global->GetPrivate(context, key));
  if (!pending->IsArray()) {
    pending = v8::Array::New(js.v8Isolate);
    jsg::check(global->SetPrivate(context, key, pending));
  }
  v8::Local<v8::Value> tuple[] = {info[0], info[1], info[2], info[3]};
  auto array = pending.As<v8::Array>();
  jsg::check(
      array->Set(context, array->Length(), v8::Array::New(js.v8Isolate, tuple, kj::size(tuple))));
}

// The C++ callback the JS shims call to register a {instance, memory, signalOffset,
// terminatedOffset} tuple.
// __registerTrackedWasmInstance(instance: WebAssembly.Instance,
//                              memory: WebAssembly.Memory, signalOffset: number,
//                              terminatedOffset: number)
// signalOffset or terminatedOffset may be -1, indicating the corresponding export is absent.
static void registerTrackedWasmInstanceCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto& js = jsg::Lock::from(info.GetIsolate());
  js.withinHandleScope([&] {
    if (info.Length() < 4 || !info[0]->IsObject() || !info[1]->IsWasmMemoryObject() ||
        !info[2]->IsNumber() || !info[3]->IsNumber()) {
      js.v8Isolate->ThrowException(
          js.str("registerTrackedWasmInstance: expected "
                 "(WebAssembly.Instance, WebAssembly.Memory, number, number)"_kj));
      return;
    }
    if (js.isPreparingSnapshot()) {
      recordPendingTrackedWasmInstance(js, info);
      return;
    }
    registerTrackedWasmInstanceImpl(js, info[0].As<v8::Object>(),
        info[1].As<v8::WasmMemoryObject>(), info[2].As<v8::Number>()->Value(),
        info[3].As<v8::Number>()->Value());
  });
}

// Registers, in a context restored from a startup snapshot, the tracked instances that the
// zygote's top-level code created.
static void registerPendingTrackedWasmInstances(jsg::Lock& lock, v8::Local<v8::Context> context) {
  JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& js) {
    auto global = context->Global();
    auto key = pendingTrackedWasmInstancesKey(js.v8Isolate);
    v8::Local<v8::Value> pending = jsg::check(global->GetPrivate(context, key));
    if (!pending->IsArray()) return;
    jsg::check(global->DeletePrivate(context, key));
    auto array = pending.As<v8::Array>();
    for (uint32_t i = 0; i < array->Length(); ++i) {
      auto tuple = jsg::check(array->Get(context, i)).As<v8::Array>();
      auto at = [&](uint32_t j) { return jsg::check(tuple->Get(context, j)); };
      registerTrackedWasmInstanceImpl(js, at(0).As<v8::Object>(), at(1).As<v8::WasmMemoryObject>(),
          at(2).As<v8::Number>()->Value(), at(3).As<v8::Number>()->Value());
    }
  });
}

// Installs a shim around WebAssembly.instantiate and WebAssembly.Instance that hooks into the
// shutdown signal if it exists
void shimWebAssemblyInstantiate(jsg::Lock& lock, v8::Local<v8::Context> context) {
  // We need to enter the context because this function compiles and executes JavaScript via
  // v8::Script::Compile/Run. setupContext() is called before JSG_WITHIN_CONTEXT_SCOPE, so the
  // context is not yet entered at this point.
  v8::Context::Scope contextScope(context);

  auto registerFn = jsg::check(v8::Function::New(context, &registerTrackedWasmInstanceCallback));

  // Build the shim in JavaScript. It wraps both WebAssembly.instantiate (async) and
  // WebAssembly.Instance (sync constructor).
  auto shimScript =
      jsg::NonModuleScript::compile(lock, WASM_INSTANTIATE_SHIM, "wasm-instantiate-shim.js"_kj);
  auto shimFn = KJ_ASSERT_NONNULL(shimScript.runAndReturn(lock).tryCast<jsg::JsFunction>());

  // Call the factory — it mutates `WebAssembly` in place.
  shimFn.call(lock, lock.global(), jsg::JsFunction(registerFn));
}

namespace {
// One console line to stdout or stderr, flushed so that it interleaves with the process's own
// logging.
void writeConsoleLine(FILE* fd, kj::StringPtr text) {
  fprintf(fd, "%s\n", text.cStr());
  fflush(fd);
}

void handleLog(jsg::Lock& js,
    const Worker::LoggingOptions& loggingOptions,
    LogLevel level,
    v8::Local<v8::Function> original,
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  // Call original V8 implementation so messages sent to connected inspector if any
  auto context = js.v8Context();
  int length = info.Length();
  // to pass additional arguments from this function to js' `formatLog` we add arguments to the end
  // of the arguments vector, then in formatLog we `pop` these from the vector.
  // 3 is just the number of args we currently pass.
  v8::LocalVector<v8::Value> args(js.v8Isolate, length + 3);
  for (auto i: kj::zeroTo(length)) args[i] = info[i];
  jsg::check(original->Call(context, info.This(), length, args.data()));

  // The TryCatch is initialized here to catch cases where the v8 isolate's execution is
  // terminating, usually as a result of an infinite loop. We need to perform the initialization
  // here because `message` is called multiple times.
  // NOLINTNEXTLINE(custom-raw-v8-trycatch): forgetCaughtException() resets it.
  v8::TryCatch tryCatch(js.v8Isolate);

  // Forgets an exception that stringifying threw, so that it isn't pending while more JavaScript
  // runs: a toJSON() or toString() may call into Rust JSG, which fails while an exception is
  // pending.
  auto forgetCaughtException = [&]() {
    if (tryCatch.HasCaught() && tryCatch.CanContinue()) tryCatch.Reset();
  };

  auto message = [&]() {
    int length = info.Length();
    kj::Vector<kj::String> stringified(length);
    for (auto i: kj::zeroTo(length)) {
      auto arg = info[i];
      // serializeJson and v8::Value::ToString can throw JS exceptions
      // (e.g. for recursive objects) so we eat them here, to ensure logging and non-logging code
      // have the same exception behavior.
      if (!tryCatch.CanContinue()) {
        stringified.add(kj::str("{}"));
        break;
      }
      // The following code checks the `arg` to see if it should be serialised to JSON.
      //
      // We use the following criteria: if arg is null, a number, a boolean, an array, a string, an
      // object or it defines a `toJSON` property that is a function, then the arg gets serialised
      // to JSON.
      //
      // Otherwise we stringify the argument.
      js.withinHandleScope([&] {
        auto context = js.v8Context();
        bool shouldSerialiseToJson = false;
        if (arg->IsNull() || arg->IsNumber() || arg->IsArray() || arg->IsBoolean() ||
            arg->IsString() ||
            arg->IsUndefined()) {  // This is special cased for backwards compatibility.
          shouldSerialiseToJson = true;
        }
        if (arg->IsObject()) {
          v8::Local<v8::Object> obj = arg.As<v8::Object>();
          v8::Local<v8::Object> freshObj = v8::Object::New(js.v8Isolate);

          // Determine whether `obj` is constructed using `{}` or `new Object()`. This ensures
          // we don't serialise values like Promises to JSON.
          if (obj->GetPrototype()->SameValue(freshObj->GetPrototype()) ||
              obj->GetPrototype()->IsNull()) {
            shouldSerialiseToJson = true;
          }

          // Check if arg has a `toJSON` property which is a function.
          auto toJSONStr = jsg::v8StrIntern(js.v8Isolate, "toJSON"_kj);
          v8::MaybeLocal<v8::Value> toJSON = obj->GetRealNamedProperty(context, toJSONStr);
          if (toJSON.IsEmpty()) {
            // A `toJSON` getter threw.
            forgetCaughtException();
          } else if (jsg::check(toJSON)->IsFunction()) {
            shouldSerialiseToJson = true;
          }
        }

        if (kj::runCatchingExceptions([&]() {
          // On the off chance the the arg is the request.cf object, let's make
          // sure we do not log proxied fields here.
          if (shouldSerialiseToJson) {
            auto s = js.serializeJson(arg);
            // serializeJson returns the string "undefined" for some values (undefined,
            // Symbols, functions).  We remap these values to null to ensure valid JSON output.
            if (s == "undefined"_kj) {
              stringified.add(kj::str("null"));
            } else {
              stringified.add(kj::mv(s));
            }
          } else {
            stringified.add(js.serializeJson(jsg::check(arg->ToString(context))));
          }
        }) != kj::none) {
          stringified.add(kj::str("{}"));
          forgetCaughtException();
        };
      });
    }
    return kj::str("[", kj::delimited(stringified, ", "_kj), "]");
  };

  // Only check tracing if console.log() was not invoked at the top level.
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    KJ_IF_SOME(tracer, ioContext.getWorkerTracer()) {
      auto timestamp = ioContext.now();

      // Scan all arguments for native Errors and build a positional ErrorInfo array: slot `i`
      // holds the extracted {name, message, stack} for arg `i` if it was a native Error, otherwise
      // kj::none. If no argument was a native Error, the whole array is left absent (kj::none) to
      // keep the common case cheap on the wire. We extract via the same helper used for uncaught
      // exceptions (getErrorInfoForTrace) so that `console.error(err)` and a thrown `err` produce
      // an identical representation in traces.
      tracing::LogErrorInfo capturedErrors;
      {
        auto& errorTypeHandler =
            ioContext.getWorker().getIsolate().getApi().getErrorInterfaceTypeHandler(js);
        kj::Array<kj::Maybe<tracing::ErrorInfo>> slots;
        bool anyError = false;
        for (auto i: kj::zeroTo(length)) {
          if (!tryCatch.CanContinue()) break;
          auto arg = info[i];
          if (!arg->IsNativeError()) continue;

          // Reading the error's properties may throw an application-level JS exception (e.g. user
          // code defines `stack`/`message` as a throwing getter). JSG_CATCH still rethrows
          // automatically if the isolate is terminating, so only recoverable JS exceptions land in
          // the handler below.
          kj::Maybe<tracing::ErrorInfo> extracted;
          JSG_TRY(js) {
            // Fresh handle scope so the temporary handles created while reading the error's
            // properties are released each iteration rather than accumulating across the loop.
            v8::HandleScope handleScope(js.v8Isolate);
            extracted = getErrorInfoForTrace(js, jsg::JsValue(arg), errorTypeHandler);
          }
          JSG_CATCH(_) {
            // Deliberately swallow the exception because:
            //   - console.* must not throw
            //   - errorInfo is purely additive/best-effort. If it fails to parse,
            //     the argument is still stringified
            //   - We don't log the failure to mirror the silent fallback
            //     in getErrorInfoForTrace's stringify path.
          }

          KJ_IF_SOME(e, extracted) {
            if (!anyError) {
              slots = kj::heapArray<kj::Maybe<tracing::ErrorInfo>>(length);
              anyError = true;
            }
            slots[i] = kj::mv(e);
          }
        }
        if (anyError) {
          capturedErrors = kj::mv(slots);
        }
      }

      tracer.addLog(ioContext.getInvocationSpanContext(), timestamp, level, message(),
          kj::mv(capturedErrors));
    }
  }

  if (loggingOptions.consoleMode == Worker::ConsoleMode::INSPECTOR_ONLY) {
    // Lets us dump console.log()s to stdout when running test-runner with --verbose flag, to make
    // it easier to debug tests.  Note that when --verbose is not passed, KJ_LOG(INFO, ...) will
    // not even evaluate its arguments, so `message()` will not be called at all.
    KJ_LOG(INFO, "console.log()", message());
  } else {
    // Write to stdio if allowed by console mode. This is making use of our internal
    // built-in implementation of the node:util inspect API.
    static const ColorMode COLOR_MODE = permitsColor();
#if _WIN32
    static bool STDOUT_TTY = _isatty(_fileno(stdout));
    static bool STDERR_TTY = _isatty(_fileno(stderr));
#else
    static bool STDOUT_TTY = isatty(STDOUT_FILENO);
    static bool STDERR_TTY = isatty(STDERR_FILENO);
#endif

    // Log warnings and errors to stderr
    // Always log to stdout when structuredLogging is enabled.
    auto useStderr = level >= LogLevel::WARN && !loggingOptions.structuredLogging;
    auto fd = useStderr ? stderr : stdout;
    auto tty = useStderr ? STDERR_TTY : STDOUT_TTY;
    auto colors =
        COLOR_MODE == ColorMode::ENABLED || (COLOR_MODE == ColorMode::ENABLED_IF_TTY && tty);

    constexpr auto kSpecifier = "node-internal:internal_inspect"_kj;
    auto inspectModule = KJ_ASSERT_NONNULL(js.resolveInternalModule(kSpecifier));
    v8::Local<v8::Value> formatLogVal = inspectModule.get(js, "formatLog"_kj);
    KJ_ASSERT(formatLogVal->IsFunction());
    auto formatLog = formatLogVal.As<v8::Function>();

    auto levelStr = logLevelToString(level);
    args[length] = js.boolean(colors);
    args[length + 1] = js.boolean(loggingOptions.structuredLogging.toBool());
    args[length + 2] = js.strIntern(levelStr);
    auto formatted = js.toString(
        jsg::check(formatLog->Call(context, js.v8Undefined(), length + 3, args.data())));
    if (js.isPreparingSnapshot()) {
      Worker::Isolate::from(js).deferConsoleLine(
          {.text = kj::mv(formatted), .toStderr = useStderr});
    } else {
      writeConsoleLine(fd, formatted);
    }
  }
}

template <jsg::ContextDataSlot slot, LogLevel level>
void consoleDecorator(const v8::FunctionCallbackInfo<v8::Value>& info) {
  jsg::liftKj(info, [&]() {
    auto& js = jsg::Lock::from(info.GetIsolate());
    js.withinHandleScope([&] {
      auto original_method_value = jsg::getContextDataSlot(js.v8Context(), slot).As<v8::Value>();
      KJ_ASSERT(!original_method_value.IsEmpty() && original_method_value->IsFunction(),
          "console original method slot was not initialized");
      auto original_function = original_method_value.As<v8::Function>();
      auto& isolate = Worker::Isolate::from(js);
      handleLog(js, isolate.getLoggingOptions(), level, original_function, info);
    });
  });
}

}  // namespace

void Worker::setupContext(jsg::Lock& lock, v8::Local<v8::Context> context) {
  // We replace the default V8 console.log(), etc. methods, to give the worker access to
  // logged content, and log formatted values to stdout/stderr locally.
  auto global = context->Global();
  auto consoleStr = lock.strIntern("console");
  auto console = jsg::check(global->Get(context, consoleStr)).As<v8::Object>();

  // Skip decorating and saving the originals if they have already been saved.
  auto debugSlotIndex = static_cast<uint32_t>(jsg::ContextDataSlot::CONSOLE_ORIGINAL_DEBUG);
  if (context->GetNumberOfEmbedderDataFields() > debugSlotIndex) {
    auto savedDebug = jsg::getContextDataSlot(context, jsg::ContextDataSlot::CONSOLE_ORIGINAL_DEBUG)
                          .As<v8::Value>();
    if (!savedDebug.IsEmpty() && savedDebug->IsFunction()) {
      return;
    }
  }

  // Save original methods into context so that GC can track them (so they are captured in a
  // snapshot) and we can find them at a known location from the decorator.
  for (size_t i = 0; i < kConsoleMethodsCount; ++i) {
    auto methodStr = lock.strIntern(kConsoleMethods[i].name);
    auto original = jsg::check(console->Get(context, methodStr)).As<v8::Function>();
    jsg::setContextDataSlot(context, jsg::consoleOriginalSlot(i), original);
    auto decorator = jsg::check(v8::Function::New(context, kConsoleMethods[i].callback));
    jsg::check(console->Set(context, methodStr, decorator));
  }

  for (auto name: kConsoleLabelMethods) {
    auto methodStr = lock.strIntern(name);
    auto original = jsg::check(console->Get(context, methodStr)).As<v8::Function>();
    auto decorator = jsg::check(v8::Function::New(context, &consoleLabelDecorator, original));
    decorator->SetName(methodStr);
    jsg::check(console->Set(context, methodStr, decorator));
  }
}

void Worker::setupContextInternalScripts(jsg::Lock& lock, v8::Local<v8::Context> context) {
  // A context restored from a startup snapshot has the shims the zygote installed. Only the
  // tracked instances that the zygote's top-level code created are left to register.
  if (lock.isStartingFromSnapshot()) {
    registerPendingTrackedWasmInstances(lock, context);
    return;
  }

  // V8 only installs the `WebAssembly` global when a Wasm engine is available. It is absent under
  // the `--jitless` v8Flag, since V8 has no Wasm interpreter. Both helpers below reach into that
  // global unconditionally, so running them in such an isolate aborts the entire process during
  // context setup, before any script executes. Skip them instead: a Worker that never touches
  // WebAssembly is perfectly serviceable without either, so an absent optional capability must
  // not be fatal.
  bool hasWebAssembly = false;
  JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& lock) {
    hasWebAssembly = lock.global().get(lock, "WebAssembly").tryCast<jsg::JsObject>() != kj::none;
  });
  if (!hasWebAssembly) {
    return;
  }

  // Set WebAssembly.Module @@HasInstance
  setWebAssemblyModuleHasInstance(lock, context);

  // Shim WebAssembly.instantiate to detect modules exporting "__instance_signal".
  shimWebAssemblyInstantiate(lock, context);
}
// =======================================================================================

namespace {
kj::Maybe<jsg::JsObject> tryResolveMainModule(jsg::Lock& js,
    const kj::Path& mainModule,
    jsg::JsContext<api::ServiceWorkerGlobalScope>& jsContext,
    const Worker::Script& script,
    ExceptionOrDuration& limitErrorOrTime) {
  kj::Own<void> limitScope;
  if (script.isPython()) {
    limitScope = script.getIsolate().getLimitEnforcer().enterStartupPython(js, limitErrorOrTime);
  } else {
    limitScope = script.getIsolate().getLimitEnforcer().enterStartupJs(js, limitErrorOrTime);
  }

  KJ_DEFER({
    if (limitErrorOrTime.is<kj::Exception>()) {
      // If we hit the limit in PerformMicrotaskCheckpoint() we may not have actually
      // thrown an exception.
      throw jsg::JsExceptionThrown();
    }
  });

  auto featureFlags = FeatureFlags::get(js);

  // When enable_nodejs_global_timers is enabled, load the module that makes all 6 timer
  // functions (setTimeout, setInterval, clearTimeout, clearInterval, setImmediate,
  // clearImmediate) available on globalThis as Node.js-compatible versions from node:timers.
  if (featureFlags.getEnableNodejsGlobalTimers()) {
    JSG_REQUIRE_NONNULL(js.resolveInternalModule("node-internal:internal_timers_global_override"),
        Error, "Failed to initialize node-internal:internal_timers_global_override module");
  }

  return js.resolveModule(
      mainModule.toString(false), jsg::RequireEsm::YES, jsg::SettleTopLevelAwait::YES);
}
}  // anonymous namespace

Worker::Worker(kj::Own<const Script> scriptParam,
    kj::Own<WorkerObserver> metricsParam,
    kj::FunctionParam<void(jsg::Lock& lock,
        const Api& api,
        v8::Local<v8::Object> target,
        v8::Local<v8::Object> ctxExports)> compileBindings,
    IsolateObserver::StartType startType,
    SpanParent parentSpan,
    LockType lockType,
    kj::Maybe<ValidationErrorReporter&> errorReporter,
    kj::Maybe<kj::Duration&> startupTime)
    : script(kj::mv(scriptParam)),
      metrics(kj::mv(metricsParam)),
      impl(kj::heap<Impl>()) {
  // Enter/lock isolate.
  jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
    Isolate::Impl::Lock recordedLock(*script->isolate, lockType, stackScope);
    auto& lock = *recordedLock.lock;

    // If we throw an exception, it's important that `impl` is destroyed under lock.
    KJ_ON_SCOPE_FAILURE({
      auto implToDestroy = kj::mv(impl);
      KJ_IF_SOME(c, implToDestroy->context) {
        recordedLock.disposeContext(kj::mv(c));
      } else {
        // Else block to avoid dangling else clang warning.
      }
      discardDeferredCodeCaches(lock);
    });

    auto maybeMakeSpan = [&](auto operationName) -> SpanBuilder {
      auto span = parentSpan.newChild(kj::mv(operationName));
      if (span.isObserved()) {
        span.setTag("truncated_script_id"_kjc, truncateScriptId(script->getId()));
      }
      return span;
    };

    auto currentSpan = maybeMakeSpan("lw:new_startup_metrics"_kjc);

    auto startupMetrics = metrics->startup(startType);

    currentSpan = maybeMakeSpan("lw:new_context"_kjc);

    jsg::JsContext<api::ServiceWorkerGlobalScope>* jsContext = nullptr;

    // Data of the snapshot serializer callbacks registered with the zygote context. Both outlive
    // the handle scope below because createSnapshotBlob() checks them after that scope closes.
    // Unused unless the isolate is preparing a snapshot.
    // * The counter serializeInternalFields() writes through while V8 runs CreateBlob().
    uint32_t snapshotUnexpectedFieldsCount = 0;
    // * The API-wrapper serializer's metadata.
    jsg::WrappablesSerializeMetadata wrappablesMetadata;

    // Zygote only: the context global's JS event listeners, recorded inside the handle scope
    // below once the top level has run and stored in the SnapshotArtifact by
    // createSnapshotBlob().
    kj::Vector<jsg::SnapshotArtifact::ListenerRecord> listenerRecords;
    // Create a stack-allocated handle scope.
    lock.withinHandleScope([&] {
      bool freshContext = false;

      KJ_IF_SOME(c, script->impl->moduleContext) {
        // Use the shared context from the script.
        // const_cast OK because guarded by `lock`.
        jsContext = const_cast<jsg::JsContext<api::ServiceWorkerGlobalScope>*>(&c);
        currentSpan.setTag("module_context"_kjc, true);
      } else {
        // Take the context the script was compiled in, if no other Worker has, or else create
        // a new one. const_cast OK because guarded by `lock`.
        auto& scriptImpl = *const_cast<Script&>(*script).impl;
        KJ_IF_SOME(c, scriptImpl.firstWorkerContext) {
          jsContext = &this->impl->context.emplace(kj::mv(c));
          scriptImpl.firstWorkerContext = kj::none;
        } else {
          jsContext = &this->impl->context.emplace(script->newContext(lock));
        }
        freshContext = true;
      }

      v8::Local<v8::Context> context = KJ_REQUIRE_NONNULL(jsContext).getHandle(lock);

      if (auto& isolateBase = jsg::IsolateBase::from(lock.v8Isolate);
          isolateBase.isPreparingSnapshot()) {
        isolateBase.setSnapshotDefaultContext(
            context, &snapshotUnexpectedFieldsCount, &wrappablesMetadata);
      }

      // Run per-isolate bootstrap for freshly created service worker contexts.
      // (Modular worker contexts already ran bootstrap in the Script constructor.)
      if (freshContext) {
        perIsolateBootstrap(script->isolate->getApi(), lock, context);
        // TODO(soon): The post-snapshot call should be called only after
        // the snapshot is restored to apply anything that is compat flagged.
        // It's here, immediately after perIsolateBootstrap for now but needs
        // to be correctly placed.
        perIsolateBootstrapPostSnapshot(script->isolate->getApi(), lock, context);
      }

      // Install the virtual file system on the context. Keep in mind that for service
      // worker style workers, the Script may be shared between multiple Workers, even
      // across different accounts. Currently, the internal state of the VFS does not
      // contain any account-specific or worker-specific state so this is OK for now.
      // The VFS would contain the script files only and any temporary files created
      // within the context of a worker are always stored in temporary space attached
      // to the IoContext or the current execution context. If we extend these capabilities
      // in the future, we may need to revisit this. For modular workers, this is not
      // an issue since each Worker gets its own Script instance.
      script->installVirtualFileSystemOnContext(context);

      if (!script->modular) {
        recordedLock.setupContext(context);
      }

      if (script->impl->unboundScriptOrMainModule == nullptr) {
        // Script failed to parse. Act as if the script was empty -- i.e. do nothing.
        impl->permanentException =
            script->impl->permanentException.map([](auto& e) { return e.clone(); });
        discardDeferredCodeCaches(lock);
        return;
      }

      // Enter the context for compiling and running the script.
      JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& js) {
        // NOLINTNEXTLINE(custom-raw-v8-trycatch): reportStartupError() resets it first.
        v8::TryCatch catcher(lock.v8Isolate);
        ExceptionOrDuration limitErrorOrTime = 0 * kj::NANOSECONDS;

        try {
          try {
            currentSpan = maybeMakeSpan("lw:globals_instantiation"_kjc);

            auto& isolateBase = jsg::IsolateBase::from(lock.v8Isolate);
            if (isolateBase.isStartingFromSnapshot()) {
              // Objects restored from the snapshot were built before the context existed. Its
              // embedder-data slots are all populated now, the VFS above being the last, and
              // none of the Worker's JavaScript has run in it yet, so they bind to what the
              // context carries (api::FileSystemHandle to the VFS).
              isolateBase.notifySnapshotContextReady(js);
            }
            v8::Local<v8::Object> bindingsScope;
            if (script->isModular()) {
              // Use `env` variable.
              bindingsScope = isolateBase.isStartingFromSnapshot()
                  ? isolateBase.extractOnceFromSnapshot(context, jsg::BINDINGS_SCOPE_SNAPSHOT_INDEX)
                  : v8::Object::New(lock.v8Isolate);
              if (!FeatureFlags::get(js).getDisableImportableEnv()) {
                lock.setWorkerEnv(lock.v8Ref(bindingsScope));
              }
            } else {
              // Use global-scope bindings.
              bindingsScope = context->Global();
            }

            // Load globals.
            // const_cast OK because we hold the lock.
            for (auto& global: const_cast<Script&>(*script).impl->globals) {
              lock.v8Set(bindingsScope, global.name, global.value);
            }

            v8::Local<v8::Object> ctxExports = v8::Object::New(lock.v8Isolate);

            compileBindings(lock, script->isolate->getApi(), bindingsScope, ctxExports);

            // Execute script.
            currentSpan = maybeMakeSpan("lw:top_level_execution"_kjc);

            // Ensure that our worker top-level bootstrap has a temporary directory
            // storage scope. This is used to store temporary files created within
            // the top-level evaluation of the worker. With this instantiated on
            // the stack, temporary files will be cleaned up when the scope is
            // destroyed, which means any temporary files created in the top-level
            // evaluation will *not* be available to the worker after the top-level
            // evaluation is complete.
            TmpDirStoreScope tmpDirStoreScope;

            // We allow eval and new Function() during startup, becaues startup time is entirely
            // deterministic, so we can easily reproduce the input to eval() by just running the
            // worker again. We do not allow eval() at runtime because we need to have a record of
            // all code that executes in production for forensic purposes, and at runtime the input
            // to eval() could have come from a remote source on which we don't have a record.
            js.setAllowEval(FeatureFlags::get(js).getAllowEvalDuringStartup());
            KJ_DEFER(js.setAllowEval(false));

            KJ_SWITCH_ONEOF(script->impl->unboundScriptOrMainModule) {
              KJ_CASE_ONEOF(unboundScript, jsg::NonModuleScript) {
                auto limitScope =
                    script->isolate->getLimitEnforcer().enterStartupJs(lock, limitErrorOrTime);
                unboundScript.run(lock);
                // Flush microtasks enqueued during top-level script evaluation.
                // Without this flush, microtasks (e.g. promise continuations from async
                // initialization) remain on the per-isolate microtask queue and can leak across
                // V8 contexts when multiple Workers share an isolate (same script, different
                // zones). The leaked microtasks then execute under the wrong IoContext, making
                // things go boom.
                lock.runMicrotasks();
              }
              KJ_CASE_ONEOF(mainModule, kj::Path) {
                if (lock.isPreparingSnapshot() && script->isModular()) {
                  auto idx = isolateBase.pinIntoSnapshot(context, bindingsScope);
                  KJ_REQUIRE(idx == jsg::BINDINGS_SCOPE_SNAPSHOT_INDEX,
                      "the bindings scope was pinned at an unexpected index", idx);
                }
                kj::Maybe<jsg::JsObject> maybeNs = lock.isStartingFromSnapshot()
                    ? jsg::JsObject(isolateBase.extractOnceFromSnapshot(
                          context, jsg::MAIN_MODULE_NAMESPACE_SNAPSHOT_INDEX))
                    : tryResolveMainModule(lock, mainModule, *jsContext, *script, limitErrorOrTime);
                KJ_IF_SOME(ns, maybeNs) {
                  // To avoid resetting Worker-level C++ handles before snapshotting, we simply do not
                  // create them eagerly. This is safe because the top-level code has already executed,
                  // and the zygote worker will not handle any requests.
                  // We also do not lose any JavaScript values during garbage collection, because the
                  // handles below refer to values that are already retained elsewhere. For example:
                  //     impl->env == IsolateBase::workerEnvObj,
                  //     impl->ctxExports == IsolateBase::workerExportsObj.
                  // A real Worker repopulates these handles in START_FROM_SNAPSHOT mode.
                  if (lock.isPreparingSnapshot()) {
                    if (script->isModular()) {
                      auto idx = isolateBase.pinIntoSnapshot(context, v8::Local<v8::Object>(ns));
                      KJ_REQUIRE(idx == jsg::MAIN_MODULE_NAMESPACE_SNAPSHOT_INDEX,
                          "the main module namespace was pinned at an unexpected index", idx);
                    }
                    break;
                  }
                  impl->env = lock.v8Ref(bindingsScope.As<v8::Value>());
                  impl->ctxExports = lock.v8Ref(ctxExports.As<v8::Value>());

                  if (!FeatureFlags::get(js).getDisableImportableEnv()) {
                    lock.setWorkerExports(lock.v8Ref(ctxExports));
                  }

                  auto& api = script->isolate->getApi();
                  auto handlers = api.unwrapExports(lock, ns);
                  auto entrypointClasses = api.getEntrypointClasses(lock);

                  for (auto& handler: handlers.fields) {
                    KJ_SWITCH_ONEOF(handler.value) {
                      KJ_CASE_ONEOF(obj, api::ExportedHandler) {
                        obj.env = lock.v8Ref(bindingsScope.As<v8::Value>());
                        // Historically, non-class-based handlers reused the same ctx object for all requests.
                        // This was an accident, but some Workers depend on it.
                        // Newer worker with the unique_ctx_per_invocation will allocate a new ctx for every request.
                        obj.ctx = api.newExecutionContext(lock, jsg::JsValue(ctxExports), js.obj(),
                            kj::none, /*access=*/kj::none);

                        // Python Workers append all durable objects, worker entrypoint and workflow
                        // entrypoint classes in the pythonEntrypoints named export.
                        bool isPythonWorker = FeatureFlags::get(js).getPythonWorkers();
                        if (handler.name == "pythonEntrypoints" && isPythonWorker) {
                          auto handle = obj.self.getHandle(js);
                          auto dict = js.toDict(handle);
                          for (auto& field: dict.fields) {
                            auto unwrapped = api.unwrapExport(lock, field.value);
                            KJ_SWITCH_ONEOF(unwrapped) {
                              KJ_CASE_ONEOF(cls, EntrypointClass) {
                                processEntrypointClass(
                                    js, kj::mv(cls), entrypointClasses, kj::mv(field.name));
                              }
                              KJ_CASE_ONEOF(obj, api::ExportedHandler) {
                                KJ_FAIL_ASSERT("Expected EntrypointClass");
                              }
                            }
                          }
                        } else {
                          impl->namedHandlers.insert(kj::mv(handler.name), kj::mv(obj));
                        }
                      }
                      KJ_CASE_ONEOF(cls, EntrypointClass) {
                        processEntrypointClass(
                            js, kj::mv(cls), entrypointClasses, kj::mv(handler.name));
                      }
                    }
                  }
                } else {
                  JSG_FAIL_REQUIRE(TypeError, "Main module name is not present in bundle.");
                }
              }
            }

            if (lock.isPreparingSnapshot()) {
              // The zygote's top level has run. Run the FinalizationRegistry cleanups it left due
              // now, while the context is still a normal one and nothing of it has been recorded
              // for the snapshot. The callbacks run without an IoContext, as they do at request
              // time (IoContext::runImpl()), and under the startup limits, as the top level did.
              auto limitScope =
                  script->isolate->getLimitEnforcer().enterStartupJs(lock, limitErrorOrTime);
              isolateBase.settleFinalizationRegistriesForSnapshot(js);
              if (lock.v8Isolate->IsExecutionTerminating()) {
                // A limit cut a callback short. reportStartupError() reads the limit error that
                // `limitScope` leaves in `limitErrorOrTime`, as for the top level itself.
                throw jsg::JsExceptionThrown();
              }
            }

            KJ_IF_SOME(s, startupTime) {
              KJ_SWITCH_ONEOF(limitErrorOrTime) {
                KJ_CASE_ONEOF(startupTimeElapsed, kj::Duration) {
                  s = startupTimeElapsed;
                }
                KJ_CASE_ONEOF(limitError, kj::Exception) {}
              }
            } else {
            }
            startupMetrics->done();
          } catch (const kj::Exception& e) {
            lock.throwException(e.clone());
            // lock.throwException() here will throw a jsg::JsExceptionThrown which we catch
            // in the outer try/catch.
          }
        } catch (const jsg::JsExceptionThrown&) {
          reportStartupError(script->id, lock, script->isolate->impl->inspector,
              script->isolate->getLimitEnforcer(), kj::mv(limitErrorOrTime), catcher, errorReporter,
              impl->permanentException, currentSpan, script->getDynamicEnvBuilder() != kj::none);
        }
      });

      // Produce the code caches for the code compiled while starting this worker, now that its
      // top level has run. This is not charged to the startup limits.
      KJ_IF_SOME(codeCache, jsg::IsolateBase::from(lock.v8Isolate).tryGetCodeCache()) {
        if (impl->permanentException == kj::none) {
          codeCache.produceDeferred(
              lock.v8Isolate, jsg::IsolateBase::from(lock.v8Isolate).getObserver());
        } else {
          codeCache.discardDeferred();
        }
      }

      // Reset this back to its default after startup execution
      // Leaving it on comes at the expense of collecting stack traces for all thrown exceptions
      // Ref: https://github.com/cloudflare/workerd/issues/5332
      if (script->isolate->impl->inspector == kj::none) {
        lock.v8Isolate->SetCaptureStackTraceForUncaughtExceptions(false);
      }

      if (lock.isPreparingSnapshot() && impl->permanentException == kj::none) {
        // The zygote's top level has run to completion: record what it left for the snapshot.
        // A top level that failed is recorded nowhere; the check after this handle scope ends
        // the zygote instead.
        auto& isolateBase = jsg::IsolateBase::from(lock.v8Isolate);

        // Record the context global's JS event listeners. newContext() on load attaches a
        // *fresh* ServiceWorkerGlobalScope to the deserialized global proxy, discarding the
        // zygote's listener map, and clear() below drops the zygote global's listener map along
        // with its identity handles. Pin what each registration left (identity, callback,
        // receiver) and its options, so that the replay in the Script constructor re-registers
        // it as it was. Under TS_EVENT_TARGET the C++ map stays empty: the global scope's
        // listeners are state of the per-isolate bootstrap, which the snapshot carries, and
        // clear() leaves them be.
        auto canRestoreListeners =
            script->isolate->getApi().tryGetEventListenerCallbackTypeHandler(lock) != kj::none;
        (*jsContext)
            ->forEachSnapshotListener(
                lock, [&](const api::EventTarget::SnapshotListener& listener) {
          KJ_REQUIRE(canRestoreListeners,
              "startup snapshot: this Worker::Api cannot restore top-level event listeners",
              listener.type);
          listenerRecords.add(jsg::SnapshotArtifact::ListenerRecord{
            .type = kj::str(listener.type),
            .identityIndex = isolateBase.pinIntoSnapshot(context, listener.identity),
            .callbackIndex = isolateBase.pinIntoSnapshot(context, listener.callback),
            .receiverIndex = isolateBase.pinIntoSnapshot(context, listener.receiver),
            .once = listener.once,
            .passive = listener.passive,
            .capture = listener.capture,
          });
        });

        // A connect or DNS override is registered on the zygote's global scope, which the
        // restored Worker's fresh one replaces, while the address it answers for is a plain
        // string the heap can carry on its own (a binding's `host`): a connect() to it would
        // bypass the override without an error.
        KJ_REQUIRE(!(*jsContext)->hasConnectOrDnsOverrides(),
            "startup snapshot: a connect or DNS override was registered before the snapshot; "
            "the Worker started from it would not have the override");

        // The global scope's own state for its JavaScript (process, Buffer), which the
        // restored Worker's fresh global scope would otherwise lack.
        JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](jsg::Lock& js) {
          auto state = (*jsContext)->getSnapshotState(js);
          if (state != kj::none) {
            isolateBase.mutableSnapshotArtifact().globalScopeStateIndex =
                isolateBase.pinIntoSnapshot(
                    context, v8::Local<v8::Object>(KJ_ASSERT_NONNULL(state)));
          }
        });

        // Bundle the per-isolate bootstrap's JS-held state and pin it, the last of the record
        // steps. This also releases the bootstrap's C++ state, which createSnapshotBlob() would
        // otherwise reject as a live handle; a context the zygote abandons releases it when the
        // context is disposed.
        stashPerIsolateBootstrapForSnapshot(lock, context);
      }
    });

    if (auto& isolateBase = jsg::IsolateBase::from(lock.v8Isolate);
        isolateBase.isPreparingSnapshot()) {
      KJ_IF_SOME(e, impl->permanentException) {
        // A top level that failed leaves nothing worth a snapshot, and CreateBlob() on its
        // half-built context would only risk a V8 fatal (an unregistered external reference, a
        // handle left behind). The Worker starts without a snapshot: factory_new_worker() catches
        // this and logs the reason. The context is disposed with the script (or with `impl`),
        // which releases the per-isolate bootstrap's state.
        KJ_FAIL_REQUIRE(
            "the zygote's top level failed; no startup snapshot was created", e.getDescription());
      }

      // The templates of Rust JSG resource types (e.g. node-internal:dns) are v8::Globals in the
      // Rust Realm, invisible to the C++ template slots. They are pinned into the snapshot, and
      // their handles reset with the other isolate handles before CreateBlob().
      auto rustTemplateHandles =
          ::workerd::rust::jsg::pinResourceTemplatesIntoSnapshot(lock.v8Isolate);
      auto contextGlobal = jsContext->extractContextGlobalForSnapshot();
      (*jsContext)->clear(lock);
      const_cast<Script&>(*script).impl->moduleContext = kj::none;
      impl->context = kj::none;
      isolateBase.createSnapshotBlob(kj::mv(contextGlobal), kj::mv(rustTemplateHandles),
          &snapshotUnexpectedFieldsCount, &wrappablesMetadata, kj::mv(listenerRecords));
    }
  });
}

Worker::~Worker() noexcept(false) {
  metrics->teardownStarted();

  auto& isolateImpl = *script->getIsolate().impl;
  auto lock = isolateImpl.workerDestructionQueue.lockExclusive();

  // Previously, this metric meant the isolate lock. We might as well make it mean the worker
  // destruction queue lock now to verify it is much less-contended than the isolate lock.
  metrics->teardownLockAcquired();

  // Defer destruction of our V8 objects, in particular our jsg::Context, which requires some
  // finalization.
  lock->push(kj::mv(impl));
}

void Worker::processEntrypointClass(jsg::Lock& js,
    EntrypointClass cls,
    EntrypointClasses entrypointClasses,
    kj::String handlerName) {
  js.withinHandleScope([&]() {
    jsg::JsObject handle(KJ_ASSERT_NONNULL(cls.tryGetHandle(js.v8Isolate)));

    for (;;) {
      if (handle == entrypointClasses.durableObject) {
        impl->actorClasses.insert(kj::mv(handlerName),
            ActorClassInfo{
              .cls = kj::mv(cls),
              .missingSuperclass = false,
            });
        return;
      } else if (handle == entrypointClasses.workerEntrypoint) {
        impl->statelessClasses.insert(kj::mv(handlerName), kj::mv(cls));
        return;
      } else if (handle == entrypointClasses.workflowEntrypoint) {
        impl->workflowClasses.insert(kj::mv(handlerName), kj::mv(cls));
        return;
      }

      handle = KJ_UNWRAP_OR(handle.getPrototype(js).tryCast<jsg::JsObject>(), {
        // Reached end of prototype chain.

        // For historical reasons, we assume a class is a Durable Object
        // class if it doesn't inherit anything.
        // TODO(someday): Log a warning suggesting extending DurableObject.
        // TODO(someday): Introduce a compat flag that makes this required.
        impl->actorClasses.insert(kj::mv(handlerName),
            ActorClassInfo{
              .cls = kj::mv(cls),
              .missingSuperclass = true,
            });
        return;
      });
    }
  });
}

Worker::Lock::TakeSynchronously::TakeSynchronously(kj::Maybe<RequestObserver&> requestParam) {
  KJ_IF_SOME(r, requestParam) {
    request = &r;
  }
}

kj::Maybe<RequestObserver&> Worker::Lock::TakeSynchronously::getRequest() {
  if (request != nullptr) {
    return *request;
  }
  return kj::none;
}

struct Worker::Lock::Impl {
  Isolate::Impl::Lock recordedLock;
  jsg::Lock& inner;
  // Declared after the lock, so it is destroyed while the lock is still held.
  jsg::AsyncContextFrame::RestoreScope frameRestore;

  Impl(const Worker& worker, LockType lockType, jsg::V8StackScope& stackScope)
      : recordedLock(worker.getIsolate(), lockType, stackScope),
        inner(*recordedLock.lock),
        frameRestore(inner) {}
};

Worker::Lock::Lock(const Worker& constWorker, LockType lockType, jsg::V8StackScope& stackScope)
    :  // const_cast OK because we took out a lock.
      worker(const_cast<Worker&>(constWorker)),
      impl(kj::heap<Impl>(worker, lockType, stackScope)) {
  kj::requireOnStack(this, "Worker::Lock MUST be allocated on the stack.");
}

Worker::Lock::~Lock() noexcept(false) {
  // const_cast OK because we hold -- nay, we *are* -- a lock on the script.
  auto& isolate = const_cast<Isolate&>(worker.getIsolate());
  if (impl->recordedLock.checkInWithLimitEnforcer(isolate)) {
    isolate.disconnectInspector();
  }
}

void Worker::Lock::requireNoPermanentException() {
  KJ_IF_SOME(e, worker.impl->permanentException) {
    // Block taking lock when worker failed to start up.
    kj::throwException(e.clone());
  }
}

Worker::Lock::operator jsg::Lock&() {
  return impl->inner;
}

v8::Isolate* Worker::Lock::getIsolate() {
  return impl->inner.v8Isolate;
}

v8::Local<v8::Context> Worker::Lock::getContext() {
  KJ_IF_SOME(c, worker.impl->context) {
    return c.getHandle(impl->inner);
  } else KJ_IF_SOME(c, const_cast<Script&>(*worker.script).impl->moduleContext) {
    return c.getHandle(impl->inner);
  } else {
    KJ_UNREACHABLE;
  }
}

template <typename T>
static inline kj::Own<T> fakeOwn(T& ref) {
  return kj::Own<T>(&ref, kj::NullDisposer::instance);
}

kj::Maybe<kj::Own<api::ExportedHandler>> Worker::Lock::getExportedHandler(
    kj::Maybe<kj::StringPtr> name,
    kj::Maybe<VersionInfo> versionInfo,
    Frankenvalue props,
    kj::Maybe<Worker::Actor&> actor,
    kj::Maybe<IncomingRequestAccess> access,
    bool isDynamicDispatch) {
  KJ_IF_SOME(a, actor) {
    KJ_IF_SOME(h, a.getHandler()) {
      return fakeOwn(h);
    }
  }

  kj::StringPtr n = name.orDefault("default"_kj);
  auto& ioctx = IoContext::current();

  auto getHandlerFromEntrypointClass =
      [&](EntrypointClass& cls) -> kj::Maybe<kj::Own<api::ExportedHandler>> {
    jsg::Lock& js = *this;
    auto handler = kj::heap(cls(js,
        worker.getIsolate().getApi().newExecutionContext(js,
            jsg::JsValue(KJ_ASSERT_NONNULL(worker.impl->ctxExports).getHandle(js)), props.toJs(js),
            kj::mv(versionInfo), kj::mv(access)),
        KJ_ASSERT_NONNULL(worker.impl->env).addRef(js)));

    // HACK: We set handler.env and handler.ctx to undefined because we already passed the real
    //   env and ctx into the constructor, and we want the handler methods to act like they take
    //   just one parameter.
    handler->env = js.v8Ref(js.v8Undefined());
    handler->ctx = kj::none;

    ioctx.setEntrypointHandler(js, jsg::JsObject(handler->self.getHandle(js)));

    return handler;
  };

  KJ_IF_SOME(h, worker.impl->namedHandlers.find(n)) {
    jsg::Lock& js = *this;
    if (!FeatureFlags::get(js).getReuseCtxAcrossNonclassEvents()) {
      api::ExportedHandler constructedHandler = h.clone(js);
      constructedHandler.ctx = worker.getIsolate().getApi().newExecutionContext(js,
          jsg::JsValue(KJ_ASSERT_NONNULL(worker.impl->ctxExports).getHandle(js)), props.toJs(js),
          kj::mv(versionInfo), kj::mv(access));
      ioctx.setEntrypointHandler(js, jsg::JsObject(constructedHandler.self.getHandle(js)));
      return kj::heap(kj::mv(constructedHandler));
    }
    ioctx.setEntrypointHandler(js, jsg::JsObject(h.self.getHandle(js)));
    return fakeOwn(h);
  } else KJ_IF_SOME(cls, worker.impl->statelessClasses.find(n)) {
    return getHandlerFromEntrypointClass(cls);
  } else KJ_IF_SOME(cls, worker.impl->workflowClasses.find(n)) {
    return getHandlerFromEntrypointClass(cls);
  } else if (name == kj::none) {
    // If the default export was requested, and we didn't find a handler for it, we'll fall back
    // to addEventListener().
    //
    // Note: The original intention was that we only use addEventListener() for
    //   service-worker-syntax scripts, but apparently the code has long allowed it for
    //   modules-based script too, if they lacked an `export default`. Yikes! Sadly, there are
    //   Workers in production relying on this so we are stuck with it.
    return kj::none;
  } else {
    if (worker.impl->actorClasses.find(n) != kj::none) {
      if (isDynamicDispatch) {
        JSG_FAIL_REQUIRE(TypeError, "The entrypoint name ", n,
            " refers to a Durable Object class, but the incoming request is trying to invoke it as"
            " a stateless worker.");
      } else {
        LOG_ERROR_PERIODICALLY("worker is not an actor but class name was requested", n);
      }
    } else if (isDynamicDispatch) {
      JSG_FAIL_REQUIRE(TypeError, "The entrypoint name ", n,
          " was not found in this worker. Ensure the worker exports an entrypoint with that name.");
    } else {
      LOG_ERROR_PERIODICALLY("worker has no such named entrypoint", n);
    }

    KJ_FAIL_ASSERT("worker_do_not_log; Unable to get exported handler");
  };
}

api::ServiceWorkerGlobalScope& Worker::Lock::getGlobalScope() {
  auto context = getContext();
  return jsg::extractInternalPointer<api::ServiceWorkerGlobalScope, true>(
      getIsolate(), context, context->Global(), jsg::kNonResourceWrappableTagRange);
}

TimeoutId::Generator& Worker::Lock::getTimeoutIdGenerator() {
  return getGlobalScope().timeoutIdGenerator;
}

kj::Arc<jsg::AsyncContextFrame::StorageKey> Worker::Lock::getTraceAsyncContextKey() {
  return worker.getIsolate().traceAsyncContextKey.addRef();
}

kj::Arc<jsg::AsyncContextFrame::StorageKey> Worker::Lock::getUserTraceAsyncContextKey() {
  return worker.getIsolate().userTraceAsyncContextKey.addRef();
}

bool Worker::Lock::isInspectorEnabled() {
  return worker.script->isolate->impl->inspector != kj::none;
}

void Worker::Lock::logWarning(kj::StringPtr description) {
  // const_cast OK because we are a lock on this isolate.
  const_cast<Isolate&>(worker.getIsolate()).logWarning(description, *this);
}

void Worker::Lock::logWarningOnce(kj::StringPtr description) {
  // const_cast OK because we are a lock on this isolate.
  const_cast<Isolate&>(worker.getIsolate()).logWarningOnce(description, *this);
}

void Worker::Lock::logErrorOnce(kj::StringPtr description) {
  // const_cast OK because we are a lock on this isolate.
  const_cast<Isolate&>(worker.getIsolate()).logErrorOnce(description);
}

void Worker::Lock::logUncaughtException(kj::StringPtr description) {
  // We don't add the exception to traces here, since it turns out that this path only gets hit by
  // intermediate exception handling.
  KJ_IF_SOME(i, worker.script->isolate->impl->inspector) {
    JSG_WITHIN_CONTEXT_SCOPE(*this, getContext(),
        [&](jsg::Lock& js) { jsg::sendExceptionToInspector(js, *i.get(), description); });
  }

  // Run with --verbose to log JS exceptions to stderr. Useful when running tests.
  KJ_LOG(INFO, "uncaught exception", description);
}

void Worker::Lock::logUncaughtException(UncaughtExceptionSource source,
    const jsg::JsValue& exception,
    const jsg::JsMessage& message,
    kj::Maybe<IoContext_IncomingRequest&> incomingRequest) {
  // Only add exception to trace when running within an I/O context with a tracer.
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    kj::Maybe<BaseTracer&> maybeTracer;
    KJ_IF_SOME(request, incomingRequest) {
      maybeTracer = request.getWorkerTracer();
    } else {
      maybeTracer = ioContext.getWorkerTracer();
    }
    KJ_IF_SOME(tracer, maybeTracer) {
      JSG_WITHIN_CONTEXT_SCOPE(*this, getContext(), [&](jsg::Lock& js) {
        addExceptionToTrace(impl->inner, ioContext, tracer, incomingRequest, source, exception,
            worker.getIsolate().getApi().getErrorInterfaceTypeHandler(*this));
      });
    }
  }

  logUncaughtExceptionToConsole(source, exception, message);
}

void Worker::Lock::logUncaughtExceptionToConsole(
    UncaughtExceptionSource source, const jsg::JsValue& exception, const jsg::JsMessage& message) {
  KJ_IF_SOME(i, worker.script->isolate->impl->inspector) {
    JSG_WITHIN_CONTEXT_SCOPE(*this, getContext(),
        [&](jsg::Lock& js) { sendExceptionToInspector(js, *i.get(), source, exception, message); });
  }

  // Run with --verbose to log JS exceptions to stderr. Useful when running tests.
  if (kj::_::Debug::shouldLog(::kj::LogSeverity::INFO)) {
    JSG_WITHIN_CONTEXT_SCOPE(*this, getContext(), [&](jsg::Lock& js) {
      // Try to log `error.stack` if it exists.
      KJ_IF_SOME(obj, exception.tryCast<jsg::JsObject>()) {
        auto stack = obj.get(js, "stack");
        if (!stack.isUndefined()) {
          KJ_LOG(INFO, "uncaught exception", source, stack);
          return;
        }
      } else {
        // Compiler gives a spurious warning if this `else` isn't here.
      }

      KJ_LOG(INFO, "uncaught exception", source, exception);
    });
  }
}

void Worker::Lock::logUncaughtExceptionToConsole(UncaughtExceptionSource source,
    kj::Exception&& exception,
    const jsg::JsErrorDescription& error) {
  jsg::Lock& js = *this;
  try {
    // Describing an internal exception logged and reported it, so the conversion is told not to
    // do so again and to refer to it by the same internal error id.
    auto jsError = js.exceptionToJsValue(kj::mv(exception),
        {
          .trusted = true,
          .alreadyDescribed = error,
        });
    logUncaughtExceptionToConsole(source, jsError.getHandle(js), jsg::JsMessage());
  } catch (const jsg::JsExceptionThrown&) {
    // An exception occurred while trying to convert the exception to a JS value.
    // With exceptionToJs, this should only happen if the isolate is terminating
    // because of a fatal error when trying to deserialize a tunneled exception
    // detail. In this case, we will want to log the original exception instead,
    // so let's try exceptionToJs again but this time ignoring the detail, and
    // if it throws again, we'll give up and propagate that exception to the
    // caller.
    auto jsError =
        js.exceptionToJsValue(exception.clone(), {.ignoreDetail = true, .alreadyDescribed = error});
    logUncaughtExceptionToConsole(source, jsError.getHandle(js), jsg::JsMessage());
  }
}

void Worker::Lock::reportPromiseRejectEvent(v8::PromiseRejectMessage& message) {
  getGlobalScope().emitPromiseRejection(*this, message.GetEvent(),
      jsg::V8Ref<v8::Promise>(getIsolate(), message.GetPromise()),
      jsg::V8Ref<v8::Value>(getIsolate(), message.GetValue()));
}

void Worker::Lock::validateHandlers(ValidationErrorReporter& errorReporter) {
  JSG_WITHIN_CONTEXT_SCOPE(*this, getContext(), [&](jsg::Lock& js) {
    kj::HashSet<kj::StringPtr> ignoredHandlers;
    ignoredHandlers.insert("alarm"_kj);
    ignoredHandlers.insert("unhandledrejection"_kj);
    ignoredHandlers.insert("rejectionhandled"_kj);

    // Helper function to collect methods from a prototype chain
    auto collectMethodsFromPrototypeChain = [&](jsg::JsValue startProto,
                                                kj::HashSet<kj::String>& seenNames) {
      // Find the prototype for `Object` by creating one.
      auto obj = js.obj();
      jsg::JsValue prototypeOfObject = obj.getPrototype(js);

      // Walk the prototype chain.
      jsg::JsValue proto = startProto;
      for (;;) {
        auto protoObj = KJ_UNWRAP_OR(proto.tryCast<jsg::JsObject>(), {
          errorReporter.addError(
              kj::str("Exported value's prototype chain does not end in Object."));
          return;
        });
        if (protoObj == prototypeOfObject) {
          // Reached the prototype for `Object`. Stop here.
          break;
        }

        // Awkwardly, the prototype's members are not typically enumerable, so we have to
        // enumerate them rather directly.
        jsg::JsArray properties = protoObj.getPropertyNames(js, jsg::KeyCollectionFilter::OWN_ONLY,
            jsg::PropertyFilter::SKIP_SYMBOLS, jsg::IndexFilter::SKIP_INDICES);
        for (auto i: kj::zeroTo(properties.size())) {
          auto name = properties.get(js, i).toString(js);
          if (name == "constructor"_kj) {
            // Don't treat special method `constructor` as an exported handler.
            continue;
          }

          if (!ignoredHandlers.contains(name)) {
            // Only report each method name once, even if it overrides a method in a superclass.
            seenNames.upsert(kj::mv(name), [&](auto&, auto&&) {});
          }
        }

        proto = protoObj.getPrototype(js);
      }
    };

    KJ_IF_SOME(c, worker.impl->context) {
      // Service workers syntax.
      auto handlerNames = api::JsEventTarget::from(js, *c).getListenerTypes(js);
      kj::Vector<kj::String> handlers;
      for (auto& name: handlerNames) {
        if (!ignoredHandlers.contains(kj::StringPtr(name))) {
          handlers.add(kj::mv(name));
        }
      }
      if (handlers.empty()) {
        errorReporter.addError(
            kj::str("No event handlers were registered. This script does nothing."));
      }
      errorReporter.addEntrypoint(kj::none, handlers.releaseAsArray());
    } else {
      auto report = [&](kj::Maybe<kj::StringPtr> name, api::ExportedHandler& exported) {
        auto handle = exported.self.getHandle(js);
        if (handle->IsArray()) {
          // HACK: jsg::DictWrapper is designed to treat arrays as not matching when a dict is
          //   expected. However, StructWrapper has no such restriction, and therefore an exported
          //   array will successfully produce an ExportedHandler (presumably with no handler
          //   functions), and hence we will see it here. Rather than try to correct this
          //   inconsistency between struct and dict handling (which could have unintended
          //   consequences), let's just work around by ignoring arrays here -- otherwise we'd
          //   report the array's indices as if they were handler names.
          errorReporter.addEntrypoint(name, kj::Array<kj::String>());
        } else {
          // Use a HashSet to avoid duplicates when methods exist both as own properties
          // and in the prototype chain
          kj::HashSet<kj::String> methodSet;

          // First, check for own properties (like a plain object literal).
          //
          // We deliberately read only the property names here, never their values. Reading
          // values (as `toDict()` does) invokes application-defined getters, which can throw
          // arbitrary exceptions and end up reported as an internal error instead of a
          // user-visible script error. The handler values themselves were already validated
          // when the export was unwrapped into an ExportedHandler, so we don't need them here.
          //
          jsg::JsArray ownProperties =
              jsg::JsObject(handle).getPropertyNames(js, jsg::KeyCollectionFilter::OWN_ONLY,
                  static_cast<jsg::PropertyFilter>(
                      jsg::PropertyFilter::ONLY_ENUMERABLE | jsg::PropertyFilter::SKIP_SYMBOLS),
                  jsg::IndexFilter::INCLUDE_INDICES);
          for (auto i: kj::zeroTo(ownProperties.size())) {
            auto propName = ownProperties.get(js, i).toString(js);
            if (!ignoredHandlers.contains(propName)) {
              methodSet.upsert(kj::mv(propName), [&](auto&, auto&&) {});
            }
          }

          // Then, check for methods in the prototype chain (like a class instance)
          js.withinHandleScope([&]() {
            collectMethodsFromPrototypeChain(jsg::JsObject(handle).getPrototype(js), methodSet);
          });

          // Convert HashSet to Array for reporting
          errorReporter.addEntrypoint(name, KJ_MAP(n, methodSet) { return kj::mv(n); });
        }
      };

      auto getEntrypointName = [&](kj::StringPtr key) -> kj::Maybe<kj::StringPtr> {
        if (key == "default"_kj) {
          return kj::none;
        } else {
          return key;
        }
      };

      for (auto& entry: worker.impl->namedHandlers) {
        report(getEntrypointName(entry.key), entry.value);
      }
      for (auto& entry: worker.impl->actorClasses) {
        KJ_IF_SOME(entrypointName, getEntrypointName(entry.key)) {
          errorReporter.addActorClass(entrypointName);
        } else {
          // Hmm, it appears someone tried to export a Durable Object class as a default
          // entrypoint. This doesn't actually work: the runtime will not allow this DO class
          // to be used, either for actors or as an entrypoint.
          //
          // TODO(someday): Make this a hard error. I'm hesitant to do it in my current change
          //   for fear that it'll break someone somewhere forcing a rollback. For now we log.
          LOG_PERIODICALLY(ERROR,
              "Exported actor class as default entrypoint. This doesn't work, but historically "
              "did not produce a startup-time error.");
        }
      }
      for (auto& entry: worker.impl->statelessClasses) {
        // We want to report all of the stateless class's members. To do this, we examine its
        // prototype, and its prototype's prototype, and so on, until we get to Object's
        // prototype, which we ignore.
        auto entrypointName = getEntrypointName(entry.key);
        kj::HashSet<kj::String> seenNames;

        js.withinHandleScope([&]() {
          // For stateless classes, we need to get the class's prototype property
          jsg::JsObject ctor(KJ_ASSERT_NONNULL(entry.value.tryGetHandle(js.v8Isolate)));
          jsg::JsValue proto = ctor.get(js, "prototype");
          collectMethodsFromPrototypeChain(proto, seenNames);
        });
        if (isBenchMode()) {
          // `workerd bench` runs only plain objects' bench() handlers. A class's methods are RPC
          // methods, so one named `bench` isn't a handler.
          seenNames.eraseMatch("bench"_kj);
        }

        errorReporter.addEntrypoint(entrypointName, KJ_MAP(n, seenNames) { return kj::mv(n); });
      }

      for (auto& entry: worker.impl->workflowClasses) {
        KJ_IF_SOME(entrypointName, getEntrypointName(entry.key)) {
          kj::HashSet<kj::String> seenNames;

          js.withinHandleScope([&]() {
            // For stateless classes, we need to get the class's prototype property
            jsg::JsObject ctor(KJ_ASSERT_NONNULL(entry.value.tryGetHandle(js.v8Isolate)));
            jsg::JsValue proto = ctor.get(js, "prototype");
            collectMethodsFromPrototypeChain(proto, seenNames);
          });
          if (isBenchMode()) {
            // As for WorkerEntrypoint classes, a method named `bench` isn't a handler.
            seenNames.eraseMatch("bench"_kj);
          }

          errorReporter.addWorkflowClass(entrypointName, KJ_MAP(n, seenNames) { return kj::mv(n); });
        } else {
        }
      }
    }
  });
}

// =======================================================================================
// AsyncLock implementation

namespace {

// Bridges the scheduler's observability callbacks onto the isolate observer.
class AsyncLockHooks final: public AsyncLockQueue<Worker::Isolate>::Hooks {
 public:
  explicit AsyncLockHooks(IsolateObserver::LockTiming& lockTiming): lockTiming(lockTiming) {}

  void waitingForOtherResource(kj::StringPtr id) override {
    lockTiming.waitingForOtherIsolate(id);
  }

  void reportAsyncInfo(
      uint currentLoad, bool coalesced, uint blockedByOtherResourceCount) override {
    lockTiming.reportAsyncInfo(currentLoad, coalesced, blockedByOtherResourceCount);
  }

 private:
  IsolateObserver::LockTiming& lockTiming;
};

}  // namespace

void Worker::Isolate::runInLockScope(
    LockType lockType, kj::FunctionParam<void(jsg::Lock&)> callback) const {
  jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
    Isolate::Impl::Lock recordedLock(*this, lockType, stackScope);
    callback(*recordedLock.lock);
  });
}

kj::Promise<Worker::AsyncLock> Worker::Isolate::takeAsyncLockWithoutRequest(
    SpanParent parentSpan) const {
  auto lockTiming = getMetrics().tryCreateLockTiming(kj::mv(parentSpan));
  return takeAsyncLockImpl(kj::mv(lockTiming));
}

kj::Promise<Worker::AsyncLock> Worker::Isolate::takeAsyncLock(RequestObserver& request) const {
  auto lockTiming = getMetrics().tryCreateLockTiming(kj::Maybe<RequestObserver&>(request));
  return takeAsyncLockImpl(kj::mv(lockTiming));
}

kj::Promise<Worker::AsyncLock> Worker::Isolate::takeAsyncLockImpl(
    kj::Maybe<kj::Own<IsolateObserver::LockTiming>> lockTiming) const {
  // Held on the coroutine frame so it outlives the wait below.
  kj::Maybe<AsyncLockHooks> hooks;
  kj::Maybe<AsyncLockQueue<Isolate>::Hooks&> hooksRef;
  KJ_IF_SOME(lt, lockTiming) {
    hooksRef = hooks.emplace(*lt);
  }

  auto lock = co_await asyncLockQueue.lock(kj::atomicAddRef(*this), hooksRef);
  co_return AsyncLock(kj::mv(lock), kj::mv(lockTiming));
}

kj::Promise<Worker::AsyncLock> Worker::takeAsyncLockWithoutRequest(SpanParent parentSpan) const {
  return script->getIsolate().takeAsyncLockWithoutRequest(kj::mv(parentSpan));
}

kj::Promise<Worker::AsyncLock> Worker::takeAsyncLock(RequestObserver& request) const {
  return script->getIsolate().takeAsyncLock(request);
}

kj::Promise<void> Worker::AsyncLock::whenThreadIdle() {
  return AsyncLockQueue<Isolate>::whenThreadIdle();
}

// =======================================================================================

// A proxy for OutputStream that internally buffers data as long as it's beyond a given limit.
// Also, it counts size of all the data it has seen (whether it has hit the limit or not).
//
// We use this in the Network tab to report response stats and preview [decompressed] bodies,
// but we don't want to keep buffering extremely large ones, so just discard buffered data
// upon hitting a limit and don't return any body to the devtools frontend afterwards.
class Worker::Isolate::LimitedBodyWrapper: public kj::OutputStream {
 public:
  LimitedBodyWrapper(size_t limit = 1 * 1024 * 1024): limit(limit) {
    if (limit > 0) {
      inner.emplace();
    }
  }

  KJ_DISALLOW_COPY_AND_MOVE(LimitedBodyWrapper);

  void reset() {
    this->inner = kj::none;
  }

  void write(kj::ArrayPtr<const byte> data) override {
    this->size += data.size();
    KJ_IF_SOME(inner, this->inner) {
      if (this->size <= this->limit) {
        inner.write(data);
      } else {
        reset();
      }
    }
  }

  size_t getWrittenSize() {
    return this->size;
  }

  kj::Maybe<kj::ArrayPtr<byte>> getArray() {
    KJ_IF_SOME(inner, this->inner) {
      return inner.getArray();
    } else {
      return kj::none;
    }
  }

 private:
  size_t size = 0;
  size_t limit = 0;
  kj::Maybe<kj::VectorOutputStream> inner;
};

struct MessageQueue {
  kj::Vector<kj::String> messages;
  size_t head;
  enum class Status { ACTIVE, CLOSED } status;
};

class Worker::Isolate::InspectorChannelImpl final: public v8_inspector::V8Inspector::Channel {
 public:
  InspectorChannelImpl(kj::Own<const Worker::Isolate> isolateParam,
      kj::Own<const kj::Executor> isolateThreadExecutor,
      kj::WebSocket& webSocket)
      : ioHandler(kj::mv(isolateThreadExecutor), webSocket),
        state(kj::heap<State>(this, kj::mv(isolateParam))) {
    ioHandler.connect(*this);
  }

  // Inspector sessions are for debugging, where synchronous locks are not an issue. We declare an
  // alternate spelling of the type so that all the individual locks below don't turn up in a search
  // for synchronous locks.
  using InspectorLock = Worker::Lock::TakeSynchronously;

  ~InspectorChannelImpl() noexcept try {
    // Stop message pump.
    ioHandler.disconnect();

    // Delete session under lock.
    auto state = this->state.lockExclusive();

    jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
      Isolate::Impl::Lock recordedLock(*state->get()->isolate, InspectorLock(kj::none), stackScope);
      if (state->get()->isolate->currentInspectorSession != kj::none) {
        const_cast<Isolate&>(*state->get()->isolate).disconnectInspector();
      }
      state->get()->teardownUnderLock();
    });
  } catch (...) {
    // Unfortunately since we're inheriting from Channel which declares a virtual destructor with
    // default exception constraints, we have to catch all exceptions here and log them.
    // But different kinds of exceptions call for different ways to stringify the exception.
    // kj::runCatchingExceptions() normally does this for us, but there's no way to use it while
    // wrapping the whole destructor (including destructors of members). So... we do a native
    // catch(...) and then we rethrow the exception inside a kj::runCatchingExceptions and then log
    // that. Yeah.
    //
    // TODO(cleanup): Maybe we could add a kj::stringifyCurrentException() or
    //     kj::logUncaughtException() or something?
    KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() { throw; })) {
      KJ_LOG(ERROR, "uncaught exception in ~Script() and the C++ standard is broken", exception);
    }
  }

  void disconnect() {
    // Fake like the client requested close. This will cause outgoingLoop() to exit and everything
    // will be cleaned up.
    ioHandler.disconnect();
  }

  [[nodiscard]] bool dispatchProtocolMessage(kj::String message,
      v8_inspector::V8InspectorSession& session,
      Isolate& isolate,
      jsg::V8StackScope& stackScope,
      Isolate::Impl::Lock& recordedLock) {
    capnp::MallocMessageBuilder messageBuilder;
    auto cmd = messageBuilder.initRoot<cdp::Command>();
    getCdpJsonCodec().decode(message, cmd);

    switch (cmd.which()) {
      case cdp::Command::UNKNOWN: {
        break;
      }
      case cdp::Command::NETWORK_ENABLE: {
        setNetworkEnabled(true);
        cmd.getNetworkEnable().initResult();
        break;
      }
      case cdp::Command::NETWORK_DISABLE: {
        setNetworkEnabled(false);
        cmd.getNetworkDisable().initResult();
        break;
      }
      case cdp::Command::NETWORK_GET_RESPONSE_BODY: {
        auto err = cmd.getNetworkGetResponseBody().initError();
        err.setCode(-32600);
        err.setMessage("Network.getResponseBody is not supported in this fork");
        break;
      }
      case cdp::Command::PROFILER_STOP: {
        KJ_IF_SOME(p, isolate.impl->profiler) {
          auto& lock = recordedLock.lock;
          stopProfiling(*lock, *p, cmd);
        }
        break;
      }
      case cdp::Command::PROFILER_START: {
        KJ_IF_SOME(p, isolate.impl->profiler) {
          auto& lock = recordedLock.lock;
          startProfiling(*lock, *p);
        }
        break;
      }
      case cdp::Command::PROFILER_SET_SAMPLING_INTERVAL: {
        KJ_IF_SOME(p, isolate.impl->profiler) {
          auto interval = cmd.getProfilerSetSamplingInterval().getParams().getInterval();
          setSamplingInterval(*p, interval);
        }
        break;
      }
      case cdp::Command::PROFILER_ENABLE: {
        auto& lock = recordedLock.lock;
        isolate.impl->profiler = kj::Own<v8::CpuProfiler>(
            v8::CpuProfiler::New(lock->v8Isolate, v8::kDebugNaming, v8::kLazyLogging),
            CpuProfilerDisposer::instance);
        break;
      }
      case cdp::Command::TAKE_HEAP_SNAPSHOT: {
        auto& lock = recordedLock.lock;
        takeHeapSnapshot(*lock, cmd.getTakeHeapSnapshot().getParams());
        break;
      }
      case cdp::Command::RUNTIME_GET_HEAP_USAGE: {
        auto& lock = recordedLock.lock;
        getHeapUsage(*lock, cmd.getRuntimeGetHeapUsage().initResult());
        break;
      }
    }

    if (!cmd.isUnknown()) {
      sendNotification(cmd);
      return false;
    }

    auto& lock = recordedLock.lock;

    // We have at times observed V8 bugs where the inspector queues a background task and
    // then synchronously waits for it to complete, which would deadlock if background
    // threads are disallowed. Since the inspector is in a process sandbox anyway, it's not
    // a big deal to just permit those background threads.
    AllowV8BackgroundThreadsScope allowBackgroundThreads;

    ExceptionOrDuration limitErrorOrTime = 0 * kj::NANOSECONDS;
    {
      auto limitScope = isolate.getLimitEnforcer().enterInspectorJs(*lock, limitErrorOrTime);
      session.dispatchProtocolMessage(jsg::toInspectorStringView(message).stringView);
    }

    // Run microtasks in case the user made an async call.
    if (!limitErrorOrTime.is<kj::Exception>()) {
      auto limitScope = isolate.getLimitEnforcer().enterInspectorJs(*lock, limitErrorOrTime);
      lock->runMicrotasks();
    } else {
      // Oops, we already exceeded the limit, so force the microtask queue to be thrown away.
      lock->terminateNextExecution();
      lock->runMicrotasks();
    }

    KJ_SWITCH_ONEOF(limitErrorOrTime) {
      KJ_CASE_ONEOF(limitError, kj::Exception) {
        lock->withinHandleScope([&] {
          // HACK: We want to print the error, but we need a context to do that.
          //   We don't know which contexts exist in this isolate, so I guess we have to
          //   create one. Ugh.
          auto dummyContext = v8::Context::New(lock->v8Isolate);
          // We need to set the highest used index in every context we create to be a nullptr
          // This is because we might later on call GetAlignedPointerFromEmbedderData which fails with
          // a fatal error if the array is smaller than the given index.
          jsg::setAlignedPointerInEmbedderData(
              dummyContext, jsg::ContextPointerSlot::MAX_POINTER_SLOT, nullptr);
          auto& inspector = *KJ_ASSERT_NONNULL(isolate.impl->inspector);
          inspector.contextCreated(v8_inspector::V8ContextInfo(dummyContext, 1,
              v8_inspector::StringView(reinterpret_cast<const uint8_t*>("Worker"), 6)));
          JSG_WITHIN_CONTEXT_SCOPE(*lock, dummyContext, [&](jsg::Lock& js) {
            jsg::sendExceptionToInspector(js, inspector,
                jsg::extractTunneledExceptionDescription(limitError.getDescription()));
          });
          inspector.contextDestroyed(dummyContext);
        });
      }
      KJ_CASE_ONEOF(startupTimeElapsed, kj::Duration) {}
    }

    return recordedLock.checkInWithLimitEnforcer(isolate);
  }

  kj::Promise<void> messagePump() {
    return ioHandler.messagePump();
  }

  void handleDispatchProtocolMessage(
      Worker::AsyncLock& asyncLock, kj::MutexGuarded<MessageQueue>& incomingQueue) {
    auto lockedState = state.lockExclusive();
    v8_inspector::V8InspectorSession& session = *lockedState->get()->session;
    Isolate& isolate = const_cast<Isolate&>(*lockedState->get()->isolate);
    jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
      Isolate::Impl::Lock recordedLock(isolate, asyncLock, stackScope);

      auto lockedQueue = incomingQueue.lockExclusive();
      if (lockedQueue->status != MessageQueue::Status::ACTIVE) {
        return;
      }

      auto messages = lockedQueue->messages.slice(lockedQueue->head, lockedQueue->messages.size());
      for (auto& message: messages) {
        bool condemned =
            dispatchProtocolMessage(kj::mv(message), session, isolate, stackScope, recordedLock);
        if (condemned) {
          lockedQueue.release();
          disconnect();
          return;
        }
      }
      lockedQueue->messages.clear();
      lockedQueue->head = 0;
    });
  }

  kj::Promise<void> dispatchProtocolMessages(kj::MutexGuarded<MessageQueue>& incomingQueue) {
    // This method is called on the I/O thread, which also adds messages to the `incomingQueue`.
    // So long as this method does not yield/resume mid-way, there is no concern about how
    // long the queue lock is held for whilst dispatching messages.
    auto i = kj::atomicAddRef(*this->state.lockExclusive()->get()->isolate);
    auto asyncLock = co_await i->takeAsyncLockWithoutRequest(nullptr);
    handleDispatchProtocolMessage(asyncLock, incomingQueue);
  }

  // ---------------------------------------------------------------------------
  // implements Channel
  //
  // Keep in mind that these methods will be called from various threads!

  void sendResponse(int callId, std::unique_ptr<v8_inspector::StringBuffer> message) override {
    // callId is encoded in the message, too. Unsure why this method even exists.
    sendNotification(kj::mv(message));
  }

  bool isNetworkEnabled() {
    return __atomic_load_n(&networkEnabled, __ATOMIC_RELAXED);
  }

  void setNetworkEnabled(bool enable) {
    __atomic_store_n(&networkEnabled, enable, __ATOMIC_RELAXED);
  }

  void sendNotification(kj::String message) {
    ioHandler.send(kj::mv(message));
  }

  template <typename T>
  void sendNotification(T&& message) {
    sendNotification(getCdpJsonCodec().encode(message));
  }

  void sendNotification(std::unique_ptr<v8_inspector::StringBuffer> message) override {
    sendNotification(kj::str(message->string()));
  }

  void flushProtocolNotifications() override {
    // Are we supposed to do anything here? There's no documentation, so who knows? Maybe we could
    // delay signaling the outgoing loop until this call?
  }

  // Dispatches one message whilst automatic CDP messages on the I/O worker thread is paused, called
  // on the thread executing the isolate whilst execution is suspended due to a breakpoint or
  // debugger statement.
  bool dispatchOneMessageDuringPause();

 private:
  // Class that manages the I/O for devtools connections. I/O is performed on the
  // thread associated with the InspectorService (the thread that calls attachInspector).
  // Most of the public API is intended for code running on the isolate thread, such as
  // the InspectorChannelImpl and the InspectorClient.
  class WebSocketIoHandler final {
   public:
    WebSocketIoHandler(kj::Own<const kj::Executor> isolateThreadExecutor, kj::WebSocket& webSocket)
        : isolateThreadExecutor(kj::mv(isolateThreadExecutor)),
          webSocket(webSocket) {
      // Assume we are being instantiated on the InspectorService thread, the thread that will do
      // I/O for CDP messages. Messages are delivered to the InspectorChannelImpl on the Isolate thread.
      outgoingQueueNotifier = XThreadNotifier::create();
    }

    // Sets the channel that messages are delivered to.
    void connect(InspectorChannelImpl& inspectorChannel) {
      channel = inspectorChannel;
    }

    void disconnect() {
      channel = kj::none;
      shutdown();
    }

    // Blocked the current thread until a message arrives. This is intended
    // for use in the InspectorClient when breakpoints are hit. The InspectorClient
    // has to remain in runMessageLoopOnPause() but still receive CDP messages
    // (e.g. resume).
    kj::Maybe<kj::String> waitForMessage() {
      return incomingQueue.when([](const MessageQueue& incomingQueue) {
        return (incomingQueue.head < incomingQueue.messages.size() ||
            incomingQueue.status == MessageQueue::Status::CLOSED);
      }, [](MessageQueue& incomingQueue) -> kj::Maybe<kj::String> {
        if (incomingQueue.status == MessageQueue::Status::CLOSED) return {};
        return pollMessage(incomingQueue);
      });
    }

    // Message pumping promise that should be evaluated on the InspectorService
    // thread.
    kj::Promise<void> messagePump() {
      // Although inspector I/O must happen on the InspectorService thread (to make sure breakpoints
      // don't block inspector I/O), inspector messages must be actually dispatched on the Isolate
      // thread. So, we run the dispatch loop on the Isolate thread.
      //
      // Note that the above comment is only really accurate in vanilla workerd. In the case of the
      // internal Cloudflare Workers runtime, `isolateThreadExecutor` may actually refer to the
      // current thread's `kj::Executor`. That's fine; calling `executeAsync()` on the current
      // thread's executor just posts the task to the event loop, and everything works as expected.

      // Since the dispatch loop and the receive loop communicate over a XThreadNotifier, and
      // XThreadNotifiers must be created on the thread which will call their `awaitNotification()`
      // function, we awkwardly perform two `executeAsync()`s here, one to create the
      // XThreadNotifier, then another to spawn the dispatch loop.
      //
      // We create a new XThreadNotifier for each `messagePump()` call, rather than try to re-use
      // one long-term, because XThreadNotifiers' `awaitNotification()` function is not cancel-safe.
      // That is, once its promise is cancelled, the notifier is broken.
      auto incomingQueueNotifier =
          co_await isolateThreadExecutor->executeAsync([]() { return XThreadNotifier::create(); });

      auto dispatchLoopPromise = isolateThreadExecutor->executeAsync(
          [this, notifier = kj::atomicAddRef(*incomingQueueNotifier)]() mutable {
        return dispatchLoop(kj::mv(notifier));
      });

      co_return co_await receiveLoop(kj::mv(incomingQueueNotifier))
          .exclusiveJoin(kj::mv(dispatchLoopPromise))
          .exclusiveJoin(transmitLoop());
    }

    void send(kj::String message) {
      auto lockedOutgoingQueue = outgoingQueue.lockExclusive();
      if (lockedOutgoingQueue->status == MessageQueue::Status::CLOSED) return;
      lockedOutgoingQueue->messages.add(kj::mv(message));
      outgoingQueueNotifier->notify();
    }

   private:
    static kj::Maybe<kj::String> pollMessage(MessageQueue& messageQueue) {
      if (messageQueue.head < messageQueue.messages.size()) {
        kj::String message = kj::mv(messageQueue.messages[messageQueue.head++]);
        if (messageQueue.head == messageQueue.messages.size()) {
          messageQueue.head = 0;
          messageQueue.messages.clear();
        }
        return kj::mv(message);
      }
      return {};
    }

    void shutdown() {
      // Drain incoming queue, the isolate thread may be waiting on it
      // on will notice it is closed if woken without any messages to
      // deliver in WebSocketIoWorker::waitForMessage().
      {
        auto lockedIncomingQueue = incomingQueue.lockExclusive();
        lockedIncomingQueue->head = 0;
        lockedIncomingQueue->messages.clear();
        lockedIncomingQueue->status = MessageQueue::Status::CLOSED;
      }
      {
        auto lockedOutgoingQueue = outgoingQueue.lockExclusive();
        lockedOutgoingQueue->status = MessageQueue::Status::CLOSED;
      }
      // Wake any waiters since queue status fields have been updated.
      outgoingQueueNotifier->notify();
    }

    // Must be called on the InspectorService thread.
    kj::Promise<void> receiveLoop(kj::Own<XThreadNotifier> incomingQueueNotifier) {
      for (;;) {
        auto message = co_await webSocket.receive(MAX_MESSAGE_SIZE);
        KJ_SWITCH_ONEOF(message) {
          KJ_CASE_ONEOF(text, kj::String) {
            incomingQueue.lockExclusive()->messages.add(kj::mv(text));
            incomingQueueNotifier->notify();
          }
          KJ_CASE_ONEOF(blob, kj::Array<byte>) {
            // Ignore.
          }
          KJ_CASE_ONEOF(close, kj::WebSocket::Close) {
            shutdown();
            // Pause here to give transmitLoop() the chance to finish and send a reply close.
            // When `transmitLoop()` ends, `messagePump()` as a whole will end, canceling
            // `receiveLoop()`.
            co_await kj::Promise<void>(kj::NEVER_DONE);
          }
        }
      }
    }

    // Must be called on the Isolate thread.
    kj::Promise<void> dispatchLoop(kj::Own<XThreadNotifier> incomingQueueNotifier) {
      for (;;) {
        co_await incomingQueueNotifier->awaitNotification();
        KJ_IF_SOME(c, channel) {
          co_await c.dispatchProtocolMessages(this->incomingQueue);
        }
      }
    }

    // Must be called on the InspectorService thread.
    kj::Promise<void> transmitLoop() {
      for (;;) {
        co_await outgoingQueueNotifier->awaitNotification();
        try {
          auto lockedOutgoingQueue = outgoingQueue.lockExclusive();
          auto messages = kj::mv(lockedOutgoingQueue->messages);
          bool receivedClose = lockedOutgoingQueue->status == MessageQueue::Status::CLOSED;
          lockedOutgoingQueue.release();
          co_await sendToWebSocket(kj::mv(messages));
          if (receivedClose) {
            co_await webSocket.close(1000, "client closed connection");
            co_return;
          }
        } catch (kj::Exception& e) {
          shutdown();
          throw;
        }
      }
    }

    kj::Promise<void> sendToWebSocket(kj::Vector<kj::String> messages) {
      for (auto& message: messages) {
        co_await webSocket.send(message);
      }
    }

    // We need access to the Isolate thread's kj::Executor to run the inspector dispatch loop. This
    // doesn't actually have to be an Own, because the Isolate thread will destroy the Isolate
    // before it exits, but it doesn't hurt.
    kj::Own<const kj::Executor> isolateThreadExecutor;

    kj::MutexGuarded<MessageQueue> incomingQueue;
    // The notifier for `incomingQueue`, `incomingQueueNotifier`, is created once per
    // `messagePump()` call, and never re-used, so it doesn't live here.

    kj::MutexGuarded<MessageQueue> outgoingQueue;
    // This XThreadNotifier must be created on the InspectorService thread.
    kj::Own<XThreadNotifier> outgoingQueueNotifier;

    kj::WebSocket& webSocket;        // only accessed on the InspectorService thread.
    std::atomic_bool receivedClose;  // accessed on any thread (only transitions false -> true).
    kj::Maybe<InspectorChannelImpl&> channel;  // only accessed on the isolate thread.

    // Sometimes the inspector protocol sends large messages. KJ defaults to a 1MB size limit
    // for WebSocket messages, which makes sense for production use cases, but for debug we should
    // be OK to go larger. So, we'll accept 128MB.
    static constexpr size_t MAX_MESSAGE_SIZE = 128u << 20;
  };

  WebSocketIoHandler ioHandler;

  void getHeapUsage(jsg::Lock& js, cdp::Runtime::Command::GetHeapUsage::Result::Builder result) {
    v8::HeapStatistics stats;
    js.v8Isolate->GetHeapStatistics(&stats);
    result.setUsedSize(stats.used_heap_size());
    result.setTotalSize(stats.total_heap_size());
    result.setBackingStorageSize(stats.external_memory());
    auto& cppHeap = KJ_ASSERT_NONNULL(js.v8Isolate->GetCppHeap());
    auto cppStats = cppHeap.CollectStatistics(cppgc::HeapStatistics::DetailLevel::kBrief);
    result.setEmbedderHeapUsedSize(cppStats.used_size_bytes);
  }

  void takeHeapSnapshot(
      jsg::Lock& js, cdp::HeapProfiler::Command::TakeHeapSnapshot::Params::Reader params) {
    struct Activity: public v8::ActivityControl {
      InspectorChannelImpl& channel;
      Activity(InspectorChannelImpl& channel): channel(channel) {}

      ControlOption ReportProgressValue(uint32_t done, uint32_t total) override {
        capnp::MallocMessageBuilder message;
        auto event = message.initRoot<cdp::Event>();
        auto progressParams = event.initReportHeapSnapshotProgress();
        progressParams.setDone(done);
        progressParams.setTotal(total);
        if (done == total) {
          progressParams.setFinished(true);
        }
        auto notification = getCdpJsonCodec().encode(event);
        channel.sendNotification(kj::mv(notification));
        return ControlOption::kContinue;
      }
    };

    struct Writer: public v8::OutputStream {
      InspectorChannelImpl& channel;

      Writer(InspectorChannelImpl& channel): channel(channel) {}
      void EndOfStream() override {}

      int GetChunkSize() override {
        return 65536;  // big chunks == faster
        // The chunk size here will determine the actual number of individual
        // messages that are sent. The default is... rather small. Experience
        // node and node-heapdump shows that this can be bumped up
        // much higher to get better performance. Here we use the value
        // that Node.js uses (see Node.js' FileOutputStream impl).
      }

      v8::OutputStream::WriteResult WriteAsciiChunk(char* data, int size) override {
        capnp::MallocMessageBuilder message;
        auto event = message.initRoot<cdp::Event>();

        auto params = event.initAddHeapSnapshotChunk();
        params.setChunk(kj::heapString(data, size));
        auto notification = getCdpJsonCodec().encode(event);
        channel.sendNotification(kj::mv(notification));

        return v8::OutputStream::WriteResult::kContinue;
      }
    };

    Activity activity(*this);
    Writer writer(*this);

    v8::HeapProfiler::HeapSnapshotOptions options{};
    if (params.getReportProgress()) {
      options.control = &activity;
    }
    if (params.getExposeInternals()) {
      options.snapshot_mode = v8::HeapProfiler::HeapSnapshotMode::kExposeInternals;
    }
    if (params.getCaptureNumericValue()) {
      options.numerics_mode = v8::HeapProfiler::NumericsMode::kExposeNumericValues;
    }

    auto profiler = js.v8Isolate->GetHeapProfiler();
    auto snapshot = kj::Own<const v8::HeapSnapshot>(
        profiler->TakeHeapSnapshot(options), HeapSnapshotDeleter::INSTANCE);
    snapshot->Serialize(&writer);
  }

  struct State {
    kj::Own<const Worker::Isolate> isolate;
    std::unique_ptr<v8_inspector::V8InspectorSession> session;

    State(InspectorChannelImpl* self, kj::Own<const Worker::Isolate> isolateParam)
        : isolate(kj::mv(isolateParam)),
          session(KJ_ASSERT_NONNULL(isolate->impl->inspector)
                      ->connect(1,
                          self,
                          v8_inspector::StringView(),
                          v8_inspector::V8Inspector::kFullyTrusted)) {}
    ~State() noexcept(false) {
      if (session != nullptr) {
        KJ_LOG(ERROR,
            "Deleting InspectorChannelImpl::State without having called "
            "teardownUnderLock()",
            kj::getStackTrace());

        // Isolate locks are recursive so it should be safe to lock here.
        jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
          Isolate::Impl::Lock recordedLock(*isolate, InspectorLock(kj::none), stackScope);
          session = nullptr;
        });
      }
    }

    // Must be called with the worker isolate locked. Should be called immediately before
    // destruction.
    void teardownUnderLock() {
      session = nullptr;
    }

    KJ_DISALLOW_COPY_AND_MOVE(State);
  };
  // Mutex ordering: You must lock this *before* locking the isolate.
  kj::MutexGuarded<kj::Own<State>> state;

  // Not under `state` lock due to lock ordering complications.
  volatile bool networkEnabled = false;
};

bool Worker::Isolate::InspectorChannelImpl::dispatchOneMessageDuringPause() {
  auto maybeMessage = ioHandler.waitForMessage();
  // We can be paused by either hitting a debugger statement in a script or from hitting
  // a breakpoint or someone hit break.
  KJ_IF_SOME(message, maybeMessage) {
    auto lockedState = this->state.lockExclusive();
    // Received a message whilst script is running, probably in a breakpoint.
    v8_inspector::V8InspectorSession& session = *lockedState->get()->session;
    // const_cast OK because the IoContext has the lock.
    Isolate& isolate = const_cast<Isolate&>(*lockedState->get()->isolate);
    Worker::Lock& workerLock = IoContext::current().getCurrentLock();
    Isolate::Impl::Lock& recordedLock = workerLock.impl->recordedLock;
    jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
      bool condemned =
          dispatchProtocolMessage(kj::mv(message), session, isolate, stackScope, recordedLock);
      if (condemned) disconnect();
    });
    return true;
  } else {
    // No message from waitForMessage() implies the connection is broken.
    return false;
  }
}

bool Worker::InspectorClient::dispatchOneMessageDuringPause(
    Worker::Isolate::InspectorChannelImpl& channel) {
  return channel.dispatchOneMessageDuringPause();
}

kj::Promise<void> Worker::Isolate::attachInspector(
    kj::Own<const kj::Executor> isolateThreadExecutor,
    kj::Timer& timer,
    kj::Duration timerOffset,
    kj::WebSocket& webSocket) const {
  KJ_REQUIRE(impl->inspector != kj::none);

  return jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
    Isolate::Impl::Lock recordedLock(
        *this, InspectorChannelImpl::InspectorLock(kj::none), stackScope);
    auto& lock = *recordedLock.lock;
    auto& lockedSelf = const_cast<Worker::Isolate&>(*this);

    // If another inspector was already connected, boot it, on the assumption that that connection
    // is dead and this is why the user reconnected. While we could actually allow both inspector
    // sessions to stay open (V8 supports this!), we'd then need to store a set of all connected
    // inspectors in order to be able to disconnect all of them in case of an isolate purge... let's
    // just not.
    lockedSelf.disconnectInspector();

    lockedSelf.impl->inspectorClient->setInspectorTimerInfo(timer, timerOffset);

    auto channel = kj::heap<Worker::Isolate::InspectorChannelImpl>(
        kj::atomicAddRef(*this), kj::mv(isolateThreadExecutor), webSocket);
    lockedSelf.currentInspectorSession = *channel;
    lockedSelf.impl->inspectorClient->setChannel(*channel);

    // Send any queued notifications.
    lock.withinHandleScope([&] {
      for (auto& notification: lockedSelf.impl->queuedNotifications) {
        channel->sendNotification(kj::mv(notification));
      }
      lockedSelf.impl->queuedNotifications.clear();
    });

    return channel->messagePump().attach(kj::mv(channel));
  });
}

void Worker::Isolate::disconnectInspector() {
  // If an inspector session is connected, proactively drop it, so as to force it to drop its
  // reference on the script, so that the script can be deleted.
  KJ_IF_SOME(current, currentInspectorSession) {
    current.disconnect();
    currentInspectorSession = kj::none;
  }
  impl->inspectorClient->resetChannel();
}

void Worker::Isolate::logWarning(kj::StringPtr description, Lock& lock) {
  if (impl->inspector != kj::none) {
    JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
      logMessage(js, static_cast<uint16_t>(cdp::LogType::WARNING), description);
    });
  }

  jsg::Lock& js = lock;
  if (loggingOptions.consoleMode == Worker::ConsoleMode::INSPECTOR_ONLY) {
    // Run with --verbose to log JS exceptions to stderr. Useful when running tests.
    KJ_LOG(INFO, "console warning", description);
  } else if (js.isPreparingSnapshot()) {
    deferConsoleLine({.text = kj::str(description), .toStderr = true});
  } else {
    writeConsoleLine(stderr, description);
  }

  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    KJ_IF_SOME(tracer, ioContext.getWorkerTracer()) {
      // json encoding is required over simply wrapping it in quotes to correctly escape the string.
      capnp::JsonCodec json;
      auto jsonDescription = kj::str("[", json.encode(capnp::Text::Reader(description)), "]");

      // The wrapped call needs a HandleScope on the stack, because
      // `getInvocationSpanContext()` probes the current async context for the
      // active user span, which creates V8 handles. Our callers are not
      // required to have a HandleScope and eg. the GC destructors in
      // worker-rpc.c++ reach here without one.  We establish one here.
      js.withinHandleScope([&] {
        auto timestamp = ioContext.now();
        tracer.addLog(ioContext.getInvocationSpanContext(), timestamp, LogLevel::WARN,
            kj::mv(jsonDescription));
      });
    }
  }
}

void Worker::Isolate::logWarningOnce(kj::StringPtr description, Lock& lock) {
  impl->warningOnceDescriptions.findOrCreate(description, [&] {
    logWarning(description, lock);
    return kj::str(description);
  });
}

void Worker::Isolate::deferConsoleLine(DeferredConsoleLine line) const {
  deferredConsoleLines.lockExclusive()->add(kj::mv(line));
}

void Worker::Isolate::flushDeferredConsoleOutput() {
  auto lines = kj::mv(*deferredConsoleLines.lockExclusive());
  for (auto& line: lines) {
    writeConsoleLine(line.toStderr ? stderr : stdout, line.text);
  }
}

void Worker::Isolate::logErrorOnce(kj::StringPtr description) {
  impl->errorOnceDescriptions.findOrCreate(description, [&] {
    KJ_LOG(ERROR, description);
    return kj::str(description);
  });
}

void Worker::Isolate::logMessage(jsg::Lock& js, uint16_t type, kj::StringPtr description) {
  if (impl->inspector != kj::none) {
    // We want to log a warning to the devtools console, as if `console.warn()` were called.
    // However, the only public interface to call the real `console.warn()` is via JavaScript,
    // where it could have been monkey-patched by the guest. We'd like to avoid having to worry
    // about that blowing up in our face. So instead we arrange to send the proper devtools
    // protocol messages ourselves.
    //
    // TODO(cleanup): It would be better if we could directly add the message to the inspector's
    //   console log (without calling through JavaScript). What we're doing here has some problems.
    //   In particular, if no client is connected yet, we attempt to queue up the messages to send
    //   later, much like the real inspector does. This is kind of complicated, and doesn't quite
    //   work right:
    //   - The messages won't necessarily be in the right order with normal console logs made at
    //     the same time (with identical timestamps).
    //   - In theory we should queue *all* logged warnings and deliver them to every future client,
    //     not just the next client to connect. But if we do that, we also need to respect the
    //     protocol command to clear the history when requested. This was further than I cared to
    //     go.
    //   To fix these problems, maybe we should just patch V8 with a direct interface into the
    //   inspector's own log. (Also, how does Chrome handle this?)

    js.withinHandleScope([&] {
      capnp::MallocMessageBuilder message;
      auto event = message.initRoot<cdp::Event>();

      auto params = event.initRuntimeConsoleApiCalled();
      params.setType(static_cast<cdp::LogType>(type));
      params.initArgs(1)[0].initString().setValue(description);
      params.setExecutionContextId(v8_inspector::V8ContextInfo::executionContextId(js.v8Context()));
      params.setTimestamp(impl->inspectorClient->currentTimeMS());
      stackTraceToCDP(js, params.initStackTrace());

      auto notification = getCdpJsonCodec().encode(event);
      KJ_IF_SOME(i, currentInspectorSession) {
        i.sendNotification(kj::mv(notification));
      } else {
        impl->queuedNotifications.add(kj::mv(notification));
      }
    });
  }
}

// =======================================================================================

struct Worker::Actor::Impl {
  Actor::Id actorId;
  Frankenvalue props;
  MakeStorageFunc makeStorage;

  kj::Own<ActorObserver> metrics;

  kj::Rc<NonHibernatableWebSocketCount> nonHibernatableWebSocketCount =
      kj::rc<NonHibernatableWebSocketCount>();

  // When a boolean, indicates whether a `transient` should exist. If true, it will be initialized
  // on the first `ensureConstructed()`.
  kj::OneOf<bool, jsg::JsRef<jsg::JsValue>> transient;

  kj::Maybe<kj::Own<ActorCacheInterface>> actorCache;
  kj::Maybe<StoredExternalHandler> storageExternalHandler;

  kj::Maybe<jsg::JsRef<jsg::JsObject>> ctxObject;

  // The class instance's onHibernate handler, read once when the instance is constructed.
  kj::Maybe<jsg::JsRef<jsg::JsFunction>> onHibernateHandler;

  kj::Maybe<rpc::Container::Client> container;
  jsg::Dict<kj::String> containerImages;
  kj::Maybe<FacetManager&> facetManager;
  kj::Maybe<ActorVersion> version;

  // Names the holder this actor belongs to, where the embedder supplies one. Actors of one holder
  // share it; sibling facets do not.
  kj::Maybe<uint64_t> holderToken;

  struct NoClass {};
  struct Initializing {};

  // If the actor is backed by a class, this field tracks the instance through its stages. The
  // instance is constructed as part of the first request to be delivered.
  kj::OneOf<NoClass,            // not class-based
      Worker::ActorClassInfo*,  // constructor not run yet
      Initializing,             // constructor currently running
      api::ExportedHandler,     // fully constructed
      kj::Exception             // constructor threw
      >
      classInstance;

  class HooksImpl final: public InputGate::Hooks,
                         public OutputGate::Hooks,
                         public ActorCache::Hooks,
                         private kj::TaskSet::ErrorHandler {
   public:
    HooksImpl(kj::Own<Loopback> loopback,
        TimerChannel& timerChannel,
        ActorObserver& metrics,
        kj::Duration outputGateTimeout)
        : loopback(kj::mv(loopback)),
          timerChannel(timerChannel),
          metrics(metrics),
          outputGateTimeout(outputGateTimeout) {}

    void inputGateLocked() override {
      metrics.inputGateLocked();
    }
    void inputGateReleased() override {
      metrics.inputGateReleased();
    }
    void inputGateWaiterAdded() override {
      metrics.inputGateWaiterAdded();
    }
    void inputGateWaiterRemoved() override {
      metrics.inputGateWaiterRemoved();
    }
    // Implements InputGate::Hooks.

    kj::Promise<void> makeTimeoutPromise() override {
      // See IsolateLimitEnforcer::getOutputGateTimeout() for why this is long.
      co_await timerChannel.afterLimitTimeout(outputGateTimeout);

      auto e = KJ_EXCEPTION(OVERLOADED,
          "broken.outputGateBroken; jsg.Error: Durable Object storage operation exceeded "
          "timeout which caused object to be reset.");
      e.setDetail(WALL_TIME_LIMIT_DETAIL_ID, kj::heapArray<kj::byte>(0));
      kj::throwException(kj::mv(e));
    }

    // Implements OutputGate::Hooks.

    void outputGateLocked() override {
      metrics.outputGateLocked();
    }
    void outputGateReleased() override {
      metrics.outputGateReleased();
    }
    void outputGateWaiterAdded() override {
      metrics.outputGateWaiterAdded();
    }
    void outputGateWaiterRemoved() override {
      metrics.outputGateWaiterRemoved();
    }

    // Implements ActorCache::Hooks

    void updateAlarmInMemory(kj::Maybe<kj::Date> newAlarmTime) override;
    void storageReadCompleted(kj::Duration latency) override {
      metrics.storageReadCompleted(latency);
    }
    void storageWriteCompleted(kj::Duration latency) override {
      metrics.storageWriteCompleted(latency);
    }

    void taskFailed(kj::Exception&& exception) override {
      LOG_EXCEPTION("alarmPreviewTaskCleanup", exception);
    }

    void cancelAlarmPreviewTask() {
      maybeAlarmPreviewTask = kj::none;
    }

   private:
    kj::Own<Loopback> loopback;  // only for updateAlarmInMemory()
    TimerChannel& timerChannel;  // only for afterLimitTimeout() and updateAlarmInMemory()
    ActorObserver& metrics;
    kj::Duration outputGateTimeout;

    kj::Maybe<kj::Promise<void>> maybeAlarmPreviewTask;

    // Holds displaced alarm tasks until the next turn of the event loop, so that replacing or
    // clearing the alarm from within the task itself doesn't destroy a running promise callback.
    kj::TaskSet alarmPreviewTaskCleanups{*this};
  };

  HooksImpl hooks;

  // Handles both input locks and request locks.
  InputGate inputGate;

  // Handles output locks.
  OutputGate outputGate;

  // Active actor events (request handlers, alarms, custom events, etc.) are registered with this
  // so they can be forcefully canceled when the Actor is aborted.
  kj::Canceler abortCanceler;

  // Covers the whole HTTP request including Stage 3 deferred proxies. See
  // getDeferredProxyCanceler() in worker.h.
  kj::Canceler deferredProxyCanceler;

  // `ioContext` is initialized upon delivery of the first request.
  kj::Maybe<kj::Own<IoContext>> ioContext;

  // If onBroken() is called while `ioContext` is still null, this is initialized. When
  // `ioContext` is constructed, this will be fulfilled with `ioContext.onAbort()`.
  kj::Maybe<kj::Own<kj::PromiseFulfiller<kj::Promise<void>>>> abortFulfiller;

  // The exception abort() stopped the actor with, unless the actor had already aborted itself, in
  // which case its IoContext has the reason. See requireNotAborted().
  kj::Maybe<kj::Exception> abortedWith;

  // The exception prepareForOnHibernate() closed admission with while the actor retires to run
  // its final onHibernate handler. See requireNotRetiring().
  kj::Maybe<kj::Exception> retiringWith;

  // Set once runOnHibernate() begins so onHibernate runs at most once per actor instance and
  // prepareForOnHibernate() cannot cancel an already-running idle hook.
  bool onHibernateStarted = false;

  // Task which periodically flushes metrics. Initialized after `ioContext` is initialized.
  kj::Maybe<kj::Promise<void>> metricsFlushLoopTask;

  // Allows sending requests back into this actor, recreating it as necessary. Safe to hold longer
  // than the Worker::Actor is alive.
  kj::Own<Loopback> loopback;

  TimerChannel& timerChannel;

  kj::StickyFlag shutdownFlag;

  // If this Actor has a HibernationManager, it means the Actor has recently accepted a Hibernatable
  // websocket. We eventually move the HibernationManager into the DeferredProxy task
  // (since it's long lived), but can still refer to the HibernationManager by passing a reference
  // in each CustomEvent.
  kj::Maybe<kj::Rc<HibernationManager>> hibernationManager;
  kj::Maybe<uint16_t> hibernationEventType;

  struct ScheduledAlarm {
    ScheduledAlarm(
        kj::Date scheduledTime, kj::PromiseFulfillerPair<WorkerInterface::AlarmOutcome> pf)
        : scheduledTime(scheduledTime),
          resultFulfiller(kj::mv(pf.fulfiller)),
          resultPromise(pf.promise.fork()) {}
    KJ_DISALLOW_COPY(ScheduledAlarm);
    ScheduledAlarm(ScheduledAlarm&&) = default;
    ~ScheduledAlarm() noexcept(false) {}

    kj::Date scheduledTime;
    WorkerInterface::AlarmFulfiller resultFulfiller;
    kj::ForkedPromise<WorkerInterface::AlarmOutcome> resultPromise;
    kj::Promise<void> cleanupPromise = resultPromise.addBranch().then(
        [](WorkerInterface::AlarmOutcome&&) {}, [](kj::Exception&&) {});
    // The first thing we do after we get a result should be to remove the running alarm (if we got
    // that far). So we grab the first branch now and ignore any results, before anyone else has a
    // chance to do so.
  };
  struct RunningAlarm {
    kj::Date scheduledTime;
    kj::ForkedPromise<WorkerInterface::AlarmOutcome> resultPromise;
  };
  // If valid, we have an alarm invocation that has not yet received an `AlarmFulfiller` and thus
  // is either waiting for a running alarm or its scheduled time.
  kj::Maybe<ScheduledAlarm> maybeScheduledAlarm;

  // If valid, we have an alarm invocation that has received an `AlarmFulfiller` and is currently
  // considered running. This alarm is no longer cancelable.
  kj::Maybe<RunningAlarm> maybeRunningAlarm;

  // This is a forked promise so that we can schedule and then cancel multiple alarms while an alarm
  // is running.
  kj::ForkedPromise<void> runningAlarmTask = kj::Promise<void>(kj::READY_NOW).fork();

  Impl(Worker::Actor& self,
      Actor::Id actorId,
      bool hasTransient,
      MakeActorCacheFunc makeActorCache,
      Frankenvalue props,
      MakeStorageFunc makeStorage,
      kj::Own<Loopback> loopback,
      TimerChannel& timerChannel,
      kj::Own<ActorObserver> metricsParam,
      kj::Maybe<kj::Rc<HibernationManager>> manager,
      kj::Maybe<uint16_t>& hibernationEventType,
      kj::Maybe<rpc::Container::Client> container,
      jsg::Dict<kj::String> containerImages,
      kj::Maybe<FacetManager&> facetManager)
      : actorId(kj::mv(actorId)),
        props(kj::mv(props)),
        makeStorage(kj::mv(makeStorage)),
        metrics(kj::mv(metricsParam)),
        transient(hasTransient),
        container(kj::mv(container)),
        containerImages(kj::mv(containerImages)),
        facetManager(facetManager),
        hooks(loopback->addRef(),
            timerChannel,
            *metrics,
            self.worker->getIsolate().getLimitEnforcer().getOutputGateTimeout()),
        inputGate(hooks),
        outputGate(hooks),
        loopback(kj::mv(loopback)),
        timerChannel(timerChannel),
        hibernationManager(kj::mv(manager)),
        hibernationEventType(kj::mv(hibernationEventType)) {
    actorCache =
        makeActorCache(self.worker->getIsolate().impl->actorCacheLru, outputGate, hooks, *metrics);
  }

  ~Impl() noexcept(false) {
    // Don't cancel anything if we weren't actually aborted.
    abortCanceler.release();
    deferredProxyCanceler.release();
  }
};

kj::Promise<Worker::AsyncLock> Worker::takeAsyncLockWhenActorCacheReady(
    kj::Date now, Actor& actor, RequestObserver& request) const {
  auto lockTiming =
      getIsolate().getMetrics().tryCreateLockTiming(kj::Maybe<RequestObserver&>(request));

  KJ_IF_SOME(c, actor.impl->actorCache) {
    KJ_IF_SOME(p, c.get()->evictStale(now)) {
      // Got backpressure, wait for it.
      // TODO(someday): Count this time period differently in lock timing data?
      co_await p;
    }
  }

  co_return co_await getIsolate().takeAsyncLockImpl(kj::mv(lockTiming));
}

Worker::Actor::Actor(const Worker& worker,
    kj::Maybe<RequestTracker&> tracker,
    Actor::Id actorId,
    bool hasTransient,
    MakeActorCacheFunc makeActorCache,
    kj::Maybe<kj::StringPtr> className,
    Frankenvalue props,
    MakeStorageFunc makeStorage,
    kj::Own<Loopback> loopback,
    TimerChannel& timerChannel,
    kj::Own<ActorObserver> metrics,
    kj::Maybe<kj::Rc<HibernationManager>> manager,
    kj::Maybe<uint16_t> hibernationEventType,
    kj::Maybe<rpc::Container::Client> container,
    jsg::Dict<kj::String> containerImages,
    kj::Maybe<FacetManager&> facetManager,
    kj::Maybe<ActorVersion> version,
    kj::Maybe<uint64_t> holderToken,
    kj::Maybe<kj::Own<WaitUntilTaskTracker>> waitUntilTaskTracker)
    : worker(kj::atomicAddRef(worker)),
      tracker(tracker.map([](RequestTracker& tracker) { return tracker.addRef(); })),
      waitUntilTaskTracker(kj::mv(waitUntilTaskTracker)) {
  impl = kj::heap<Impl>(*this, kj::mv(actorId), hasTransient, kj::mv(makeActorCache), kj::mv(props),
      kj::mv(makeStorage), kj::mv(loopback), timerChannel, kj::mv(metrics), kj::mv(manager),
      hibernationEventType, kj::mv(container), kj::mv(containerImages), facetManager);
  impl->version = kj::mv(version);
  impl->holderToken = holderToken;

  KJ_IF_SOME(c, className) {
    KJ_IF_SOME(cls, worker.impl->actorClasses.find(c)) {
      // const_cast OK because we're just storing the pointer and will only use this under lock.
      impl->classInstance = const_cast<ActorClassInfo*>(&cls);
    } else {
      auto e = KJ_EXCEPTION(FAILED, "broken.ignored; no such actor class", c);
      e.setDetail(jsg::EXCEPTION_IS_USER_ERROR, kj::heapArray<kj::byte>(0));
      kj::throwException(kj::mv(e));
    }
  } else {
    impl->classInstance = Impl::NoClass();
  }

  // Attach only once this actor is fully built: attaching releases events queued while the previous
  // generation went away, and delivering one reaches straight back into `impl`.
  KJ_IF_SOME(m, impl->hibernationManager) {
    if (ownsHibernatedSockets(*m)) {
      attachHibernationManager(*m);
    } else {
      // Another actor's sockets. Letting go leaves them with the actor they belong to, and lets
      // this actor build its own manager if it accepts a hibernatable WebSocket.
      impl->hibernationManager = kj::none;
    }
  }
}

void Worker::Actor::ensureConstructed(IoContext& context) {
  KJ_IF_SOME(info, impl->classInstance.tryGet<ActorClassInfo*>()) {
    // IMPORTANT: We need to set the state to "Initializing" synchronously, before
    // ensureConstructedImpl() actually executes and acquires the input lock.
    // This prevents multiple concurrent initialization attempts if multiple calls to
    // ensureConstructed() arrive back-to-back.
    //
    // This doesn't create a race condition with getHandler() because InputGate::wait()
    // synchronously adds the caller to the wait queue, even though it completes
    // asynchronously. Any call to getHandler() that arrives after this point will
    // have to wait for the input lock, which is only acquired and released by
    // ensureConstructedImpl() when it completes initialization.
    //
    // So the "actor still initializing" error in getHandler() should be impossible
    // unless a code path is bypassing the input lock mechanism.
    context.addWaitUntil(ensureConstructedImpl(context, *info));
    impl->classInstance = Impl::Initializing();
  }
}

namespace {

// Reads the onHibernate handler from an actor's class instance. If the read throws, e.g. from a
// Proxy trap, the error is reported to the user and the instance is treated as having no handler,
// so that construction still succeeds.
kj::Maybe<jsg::JsRef<jsg::JsFunction>> readOnHibernateHandler(
    Worker::Lock& lock, jsg::JsObject instance) {
  jsg::Lock& js = lock;
  return js.tryCatch([&]() -> kj::Maybe<jsg::JsRef<jsg::JsFunction>> {
    auto value = instance.get(js, js.symbolInternal(api::ON_HIBERNATE_SYMBOL_KEY));
    return value.tryCast<jsg::JsFunction>().map(
        [&](jsg::JsFunction handler) { return jsg::JsRef<jsg::JsFunction>(js, handler); });
  }, [&](jsg::Value exception) -> kj::Maybe<jsg::JsRef<jsg::JsFunction>> {
    lock.logUncaughtException(
        UncaughtExceptionSource::ON_HIBERNATE_HANDLER, jsg::JsValue(exception.getHandle(js)));
    return kj::none;
  });
}

}  // namespace

kj::Promise<void> Worker::Actor::ensureConstructedImpl(IoContext& context, ActorClassInfo& info) {
  InputGate::Lock inputLock = co_await impl->inputGate.wait(context.getCurrentTraceSpan());

  try {
    bool containerRunning = false;
    KJ_IF_SOME(c, impl->container) {
      // We need to do an RPC to check if the container is running.
      // TODO(perf): It would be nice if we could have started this RPC earlier, e.g. in parallel
      //   with starting the script, and also if we could save the status across hibernations. But
      //   that would require some refactoring, and this RPC should (eventally) be local, so it's
      //   not a huge deal.
      auto statusRequest =
          c.statusRequest(capnp::MessageSize{4 + capnp::sizeInWords<rpc::SpanContext>(), 0});
      KJ_IF_SOME(spanContext, context.getCurrentTraceSpan().toSpanContext()) {
        spanContext.toCapnp(statusRequest.initSpanContext());
      }
      auto status = co_await statusRequest.send();
      containerRunning = status.getRunning();
    }

    co_await context.run([this, &info, containerRunning](Worker::Lock& lock, IoContext& context) {
      jsg::Lock& js = lock;

      kj::Maybe<jsg::Ref<api::DurableObjectStorage>> storage;
      KJ_IF_SOME(c, impl->actorCache) {
        storage = impl->makeStorage(lock, worker->getIsolate().getApi(), *c);
      }

      auto containerImages = jsg::Dict<kj::String>{
        .fields =
            KJ_MAP(field, impl->containerImages.fields) {
        return jsg::Dict<kj::String>::Field{
          .name = kj::str(field.name),
          .value = kj::str(field.value),
        };
      },
      };

      auto ctx = js.alloc<api::DurableObjectState>(js, cloneId(),
          jsg::JsValue(KJ_ASSERT_NONNULL(lock.getWorker().impl->ctxExports).getHandle(js)),
          impl->props.toJs(js), kj::mv(storage), kj::mv(impl->container), containerRunning,
          kj::mv(containerImages), impl->facetManager,
          impl->version.map([](ActorVersion& v) { return v.clone(); }));

      auto handler =
          info.cls(lock, ctx.addRef(), KJ_ASSERT_NONNULL(lock.getWorker().impl->env).addRef(js));

      // Since we JUST passed `ctx` into the class constructor, it definitely has a handle
      // attached. Let's grab it and stash it to implement getCtx().
      auto ctxHandle = jsg::JsObject(KJ_ASSERT_NONNULL(ctx.tryGetHandle(js)));
      impl->ctxObject = jsg::JsRef<jsg::JsObject>(js, ctxHandle);

      // HACK: We set handler.env to undefined because we already passed the real env into the
      //   constructor, and we want the handler methods to act like they take just one parameter.
      //   We do the same for handler.ctx, as ExecutionContext related tasks are performed
      //   on the actor's state field instead.
      handler.env = js.v8Ref(js.v8Undefined());
      handler.ctx = kj::none;
      handler.missingSuperclass = info.missingSuperclass;

      impl->onHibernateHandler =
          readOnHibernateHandler(lock, jsg::JsObject(handler.self.getHandle(js)));

      context.setEntrypointHandler(js, jsg::JsObject(handler.self.getHandle(js)));

      impl->classInstance = kj::mv(handler);

      impl->metrics->constructorCompleted(
          HasOnHibernateHandler(impl->onHibernateHandler != kj::none));
    }, inputLock.addRef(context.getCurrentTraceSpan()));
    // We addRef() the inputLock above rather than kj::mv() it so that the lock remains held
    // through the catch block below, if an exception is thrown. This is important since we
    // MUST update `impl->classInstance` to something other than `Initializing` before we
    // release the lock.
  } catch (...) {
    // Get the KJ exception
    auto e = kj::getCaughtExceptionAsKj();

    jsg::annotateBroken(e, "broken.constructorFailed");

    context.abort(e.clone());
    impl->classInstance = kj::mv(e);
  }
}

Worker::Actor::~Actor() noexcept(false) {
  // Note: We do not need an isolate lock to destroy the actor impl. Everything in it is specific
  // to our thread, or is a handle that can be dropped outside of the lock.

  selfRef->invalidate();
}

void Worker::Actor::shutdown(uint16_t reasonCode, kj::Maybe<const kj::Exception&> error) {
  // We're officially canceling all background work and we're going to destruct the Actor as soon
  // as all IoContexts that reference it go out of scope. We might still log additional
  // periodic messages, and that's good because we might care about that information. That said,
  // we're officially "broken" from this point because we cannot service background work and our
  // capability server should have triggered this (potentially indirectly) via its destructor.
  KJ_IF_SOME(r, impl->ioContext) {
    impl->metrics->shutdown(reasonCode, r.get()->getLimitEnforcer());
  } else {
    // The actor was shut down before the IoContext was even constructed, so no metrics are
    // written.
  }

  shutdownActorCache(error);

  impl->shutdownFlag.signal();
}

void Worker::Actor::shutdownActorCache(kj::Maybe<const kj::Exception&> error) {
  KJ_IF_SOME(ac, impl->actorCache) {
    ac.get()->shutdown(error);
  } else {
    // The actor was aborted before the actor cache was constructed, nothing to do.
  }
}

namespace {

kj::Exception makeInFlightActorError(const kj::Exception& error) {
  // Every event the canceler holds had entered the actor, so its handler may have run: mark the
  // failure so that callers do not retry it as one that was never delivered.
  auto inFlightError = error.clone();
  jsg::setActorDeliveryPosition(inFlightError, jsg::ActorDeliveryPosition::MAY_HAVE_RUN_USER_CODE);
  return inFlightError;
}

[[noreturn]] void throwActorRefusal(const kj::Exception& reason) {
  // A new exception, so that the events already failing with the abort keep their own.
  auto refusal = kj::Exception(
      kj::Exception::Type::DISCONNECTED, __FILE__, __LINE__, kj::str(reason.getDescription()));
  jsg::setActorDeliveryPosition(refusal, jsg::ActorDeliveryPosition::NOT_DELIVERED);
  kj::throwException(kj::mv(refusal));
}

}  // namespace

void Worker::Actor::abort(const kj::Exception& error, uint16_t reasonCode) {
  KJ_IF_SOME(ctx, impl->ioContext) {
    KJ_IF_SOME(reason, ctx->getAbortReason()) {
      // Let in-flight events unwind with their own failures. During forced retirement we already
      // canceled the HTTP handlers, but the proxies we kept for onHibernate don't observe the
      // IoContext abort. Stop them here even if the hook itself called ctx.abort().
      if (impl->retiringWith != kj::none) {
        impl->deferredProxyCanceler.cancel(makeInFlightActorError(reason));
      }
      impl->shutdownFlag.signal();
      return;
    }
    impl->metrics->shutdown(reasonCode, ctx->getLimitEnforcer());
    ctx->abort(error.clone());
  } else {
    shutdownActorCache(error);
  }
  impl->abortedWith = error.clone();
  impl->shutdownFlag.signal();

  // Now hard-cancel everything that might be using the actor, including deferred proxies.
  // Canceling tasks can queue more tasks (especially drain() tasks), so keep canceling across
  // both cancelers until both are empty.
  auto inFlightError = makeInFlightActorError(error);
  while (!impl->abortCanceler.isEmpty() || !impl->deferredProxyCanceler.isEmpty()) {
    impl->abortCanceler.cancel(inFlightError);
    impl->deferredProxyCanceler.cancel(inFlightError);
  }

  KJ_IF_SOME(ctx, impl->ioContext) {
    if (ctx->hasCurrentIncomingRequest()) {
      // This should never happen, but if it does we'll defer killing the ioContext for fear of
      // creating UaFs.
      DEBUG_FATAL_RELEASE_LOG(ERROR, "abortCanceler wasn't able to cancel all IncomingRequests");
    } else {
      // Eagerly kill off the IoContext itself to ensure that all tasks are canceled, reentry
      // callbacks are dead, etc.
      impl->metricsFlushLoopTask = kj::none;
      impl->ioContext = kj::none;
    }
  }
}

bool Worker::Actor::prepareForOnHibernate(const kj::Exception& error) {
  if (!hasOnHibernateHandler() || impl->abortedWith != kj::none || impl->retiringWith != kj::none) {
    return false;
  }

  IoContext& ctx = KJ_UNWRAP_OR(getIoContext(), return false);
  if (ctx.getAbortReason() != kj::none || impl->inputGate.isBroken() ||
      impl->outputGate.isBroken()) {
    return false;
  }

  // Close admission to new non-onHibernate events before canceling anything, so no destructor or
  // read loop triggered during cancellation can re-enter this actor.
  impl->retiringWith = error.clone();

  ctx.prepareForOnHibernate([&]() {
    // Stop hibernatable WebSocket read loops and alarm preview tasks inside cancelEvents (after
    // IoContext's first cancelPending() pass and while cancelingForOnHibernate is active) so any
    // suspended webSocketMessage() or preview-alarm event has its pending subrequests and spans
    // canceled while its IncomingRequest is still current, and canceling the read loop does not
    // trigger handleSocketTermination() and drop the socket.
    KJ_IF_SOME(hm, impl->hibernationManager) {
      hm->stopInboundEvents();
    }
    impl->hooks.cancelAlarmPreviewTask();
    impl->abortCanceler.cancel(makeInFlightActorError(error));
    impl->maybeScheduledAlarm = kj::none;
  });

  if (ctx.hasCurrentIncomingRequest()) {
    DEBUG_FATAL_RELEASE_LOG(
        ERROR, "prepareForOnHibernate wasn't able to cancel all IncomingRequests");
    return false;
  }

  if (ctx.getAbortReason() != kj::none || impl->inputGate.isBroken() ||
      impl->inputGate.isLocked() || impl->outputGate.isBroken()) {
    return false;
  }

  return true;
}

kj::Promise<void> Worker::Actor::onShutdown() {
  return impl->shutdownFlag.whenSignaled();
}

kj::Promise<void> Worker::Actor::onBroken() {
  // TODO(soon): Detect and report other cases of brokenness, as described in worker.capnp.

  kj::Promise<void> abortPromise = nullptr;

  KJ_IF_SOME(rc, impl->ioContext) {
    abortPromise = rc.get()->onAbort();
  } else {
    auto paf = kj::newPromiseAndFulfiller<kj::Promise<void>>();
    abortPromise = kj::mv(paf.promise);
    impl->abortFulfiller = kj::mv(paf.fulfiller);
  }

  return abortPromise;
}

kj::Canceler& Worker::Actor::getAbortCanceler() {
  return impl->abortCanceler;
}

kj::Canceler& Worker::Actor::getDeferredProxyCanceler() {
  return impl->deferredProxyCanceler;
}

const Worker::Actor::Id& Worker::Actor::getId() {
  return impl->actorId;
}

bool Worker::Actor::idsEqual(const Id& a, const Id& b) {
  if (a.which() != b.which()) return false;

  KJ_SWITCH_ONEOF(a) {
    KJ_CASE_ONEOF(actorId, kj::Own<ActorIdFactory::ActorId>) {
      return actorId->equals(*b.get<kj::Own<ActorIdFactory::ActorId>>());
    }
    KJ_CASE_ONEOF(str, kj::String) {
      return str == b.get<kj::String>();
    }
  }
  KJ_UNREACHABLE;
}

Worker::Actor::Id Worker::Actor::cloneId(Worker::Actor::Id& id) {
  KJ_SWITCH_ONEOF(id) {
    KJ_CASE_ONEOF(coloLocalId, kj::String) {
      return kj::str(coloLocalId);
    }
    KJ_CASE_ONEOF(globalId, kj::Own<ActorIdFactory::ActorId>) {
      return globalId->clone();
    }
  }
  KJ_UNREACHABLE;
}

Worker::Actor::Id Worker::Actor::cloneId() {
  return cloneId(impl->actorId);
}

kj::Maybe<jsg::JsRef<jsg::JsValue>> Worker::Actor::getTransient(Worker::Lock& lock) {
  KJ_REQUIRE(&lock.getWorker() == worker.get());

  if (impl->transient.tryGet<bool>().orDefault(false)) {
    // First call and `hasTransient` was true. Initialize it now, since we have the lock.
    jsg::Lock& js = lock;
    impl->transient.init<jsg::JsRef<jsg::JsValue>>(js, js.obj());
  }

  return impl->transient.tryGet<jsg::JsRef<jsg::JsValue>>().map(
      [&](jsg::JsRef<jsg::JsValue>& val) { return val.addRef(lock); });
}

kj::Maybe<ActorCacheInterface&> Worker::Actor::getPersistent() {
  return impl->actorCache;
}

StoredExternalHandler& Worker::Actor::getOrCreateStoredExternalHandler() {
  KJ_IF_SOME(handler, impl->storageExternalHandler) {
    return handler;
  }

  KJ_IF_SOME(ac, impl->actorCache) {
    KJ_IF_SOME(kv, ac->getSqliteKv()) {
      return impl->storageExternalHandler.emplace(*ac, kv);
    }
  }

  JSG_FAIL_REQUIRE(DOMDataCloneError,
      "Storing RPC stubs in Durable Object KV storage is only supported when using the SQLite "
      "storage backend.");
}

kj::Maybe<StoredExternalHandler&> Worker::Actor::getStoredExternalHandler() {
  return impl->storageExternalHandler;
}

kj::Own<Worker::Actor::Loopback> Worker::Actor::getLoopback() {
  return impl->loopback->addRef();
}

kj::Maybe<jsg::Ref<api::DurableObjectStorage>> Worker::Actor::makeStorageForSwSyntax(
    Worker::Lock& lock) {
  return impl->actorCache.map([&](kj::Own<ActorCacheInterface>& cache) {
    return impl->makeStorage(lock, worker->getIsolate().getApi(), *cache);
  });
}

bool Worker::Actor::isFacet() {
  KJ_IF_SOME(fm, impl->facetManager) {
    return fm.getDepth() > 0;
  }
  return false;
}

void Worker::Actor::assertCanSetAlarm() {
  KJ_SWITCH_ONEOF(impl->classInstance) {
    KJ_CASE_ONEOF(_, Impl::NoClass) {
      // Once upon a time, we allowed actors without classes. Let's make a nicer message if we
      // we somehow see a classless actor attempt to run an alarm in the wild.
      JSG_FAIL_REQUIRE(
          TypeError, "Your Durable Object must be class-based in order to call setAlarm()");
    }
    KJ_CASE_ONEOF(_, Worker::ActorClassInfo*) {
      KJ_FAIL_ASSERT("setAlarm() invoked before Durable Object ctor");
    }
    KJ_CASE_ONEOF(_, Impl::Initializing) {
      // We don't explicitly know if we have an alarm handler or not, so just let it happen. We'll
      // handle it when we go to run the alarm.
      return;
    }
    KJ_CASE_ONEOF(handler, api::ExportedHandler) {
      JSG_REQUIRE(handler.alarm != kj::none, TypeError,
          "Your Durable Object class must have an alarm() handler in order to call setAlarm()");
      return;
    }
    KJ_CASE_ONEOF(exception, kj::Exception) {
      // We've failed in the ctor, might as well just throw that exception for now.
      kj::throwException(exception.clone());
    }
  }
  KJ_UNREACHABLE;
}

void Worker::Actor::Impl::HooksImpl::updateAlarmInMemory(kj::Maybe<kj::Date> newTime) {
  // The running alarm handler can update the alarm, and runAlarm() itself clears it after the
  // handler finishes, so this can be called from within the old task. Defer destroying the old
  // task to a later turn rather than destroying it here, while one of its callbacks is running.
  if (maybeAlarmPreviewTask != kj::none) {
    alarmPreviewTaskCleanups.add(kj::yield().attach(kj::mv(maybeAlarmPreviewTask)));
  }

  if (newTime == kj::none) {
    maybeAlarmPreviewTask = kj::none;
    return;
  }

  auto scheduledTime = KJ_ASSERT_NONNULL(newTime);

  auto retry = kj::coCapture([this, originalTime = scheduledTime]() -> kj::Promise<void> {
    kj::Date scheduledTime = originalTime;

    for (auto i: kj::zeroTo(WorkerInterface::ALARM_RETRY_MAX_TRIES)) {
      co_await timerChannel.atTime(scheduledTime);
      auto result = co_await loopback->getWorker(IoChannelFactory::SubrequestMetadata{})
                        ->runAlarm(originalTime, i);

      if (result.outcome == EventOutcome::OK || !result.retry) {
        break;
      }

      auto delay = (WorkerInterface::ALARM_RETRY_START_SECONDS << i++) * kj::SECONDS;
      scheduledTime = timerChannel.now() + delay;
    }
  });

  maybeAlarmPreviewTask = retry();
}

kj::Maybe<kj::Promise<WorkerInterface::AlarmOutcome>> Worker::Actor::getAlarm(
    kj::Date scheduledTime) {
  KJ_IF_SOME(runningAlarm, impl->maybeRunningAlarm) {
    if (runningAlarm.scheduledTime == scheduledTime) {
      // The running alarm has the same time, we can just wait for it.
      return runningAlarm.resultPromise.addBranch();
    }
  }

  KJ_IF_SOME(scheduledAlarm, impl->maybeScheduledAlarm) {
    if (scheduledAlarm.scheduledTime == scheduledTime) {
      // The scheduled alarm has the same time, we can just wait for it.
      return scheduledAlarm.resultPromise.addBranch();
    }
  }

  return kj::none;
}

kj::Maybe<kj::Date> Worker::Actor::getRunningAlarmTime() {
  return impl->maybeRunningAlarm.map([](Impl::RunningAlarm& alarm) { return alarm.scheduledTime; });
}

kj::Promise<WorkerInterface::ScheduleAlarmResult> Worker::Actor::scheduleAlarm(
    kj::Date scheduledTime) {
  KJ_IF_SOME(runningAlarm, impl->maybeRunningAlarm) {
    if (runningAlarm.scheduledTime == scheduledTime) {
      // The running alarm has the same time, we can just wait for it.
      auto result = co_await runningAlarm.resultPromise;
      co_return result;
    }
  }

  KJ_IF_SOME(scheduledAlarm, impl->maybeScheduledAlarm) {
    // We had a previously scheduled alarm, let's cancel it.
    scheduledAlarm.resultFulfiller.cancel();
    impl->maybeScheduledAlarm = kj::none;
  }

  KJ_IASSERT(impl->maybeScheduledAlarm == kj::none);
  auto& scheduledAlarm = impl->maybeScheduledAlarm.emplace(
      scheduledTime, kj::newPromiseAndFulfiller<WorkerInterface::AlarmOutcome>());

  // Probably don't need to use kj::coCapture for this but doing so just to be on the
  // safe side...
  auto whenCanceled =
      (kj::coCapture([&scheduledAlarm]() -> kj::Promise<WorkerInterface::ScheduleAlarmResult> {
    // We've been cancelled, so return that result. Note that we cannot be resolved any other
    // way until we return an AlarmFulfiller below.
    co_return co_await scheduledAlarm.resultPromise;
  }))();

  // Date.now() < scheduledTime when the alarm comes in, since we subtract elapsed CPU time from
  // the time of last I/O in the implementation of Date.now(). This difference could be used to
  // implement a Spectre timer, so we have to wait a little longer until
  // `Date.now() == scheduledTime`. Note that this also means that we could invoke ahead of its
  // `scheduledTime` and we'll delay until appropriate, this may be useful in cases of clock skew.

  co_return co_await handleAlarm(scheduledTime).exclusiveJoin(kj::mv(whenCanceled));
}

kj::Promise<WorkerInterface::ScheduleAlarmResult> Worker::Actor::handleAlarm(
    kj::Date scheduledTime) {
  // Let's wait for any running alarm to cleanup before we even delay.
  co_await impl->runningAlarmTask;

  co_await KJ_ASSERT_NONNULL(impl->ioContext)->atTime(scheduledTime);
  // It's time to run! Let's tear apart the scheduled alarm and make a running alarm.

  // `maybeScheduledAlarm` should have the same value we emplaced above. If another call to
  // `scheduleAlarm()` emplaced a new value, then `whenCanceled` should have resolved which
  // cancels this this promise chain.
  auto scheduledAlarm = KJ_ASSERT_NONNULL(kj::mv(impl->maybeScheduledAlarm));
  impl->maybeScheduledAlarm = kj::none;

  impl->maybeRunningAlarm.emplace(Impl::RunningAlarm{
    .scheduledTime = scheduledAlarm.scheduledTime,
    .resultPromise = kj::mv(scheduledAlarm.resultPromise),
  });
  impl->runningAlarmTask = scheduledAlarm.cleanupPromise
                               .attach(kj::defer([&impl = *impl]() {
    // As soon as we get fulfilled or rejected, let's unset this alarm as the running alarm.
    //
    // NOTE: We could get here during `Actor`'s destructor, which in turn calls `Actor::Impl`'s
    // destructor, which destroys `runningAlarmTask`, which is us. But in this case, `actor.impl`
    // is already nulled out (the pointer gets nulled before the destructor runs). This is why we
    // captured `impl` by reference above, rather than capturing `this`.
    impl.maybeRunningAlarm = kj::none;
  })).eagerlyEvaluate([](kj::Exception&& e) {
    LOG_EXCEPTION("actorAlarmCleanup", e);
  }).fork();
  co_return kj::mv(scheduledAlarm.resultFulfiller);
}

kj::Maybe<api::ExportedHandler&> Worker::Actor::getHandler() {
  KJ_SWITCH_ONEOF(impl->classInstance) {
    KJ_CASE_ONEOF(_, Impl::NoClass) {
      return kj::none;
    }
    KJ_CASE_ONEOF(_, Worker::ActorClassInfo*) {
      KJ_FAIL_ASSERT("ensureConstructed() wasn't called");
    }
    KJ_CASE_ONEOF(_, Impl::Initializing) {
      // This shouldn't be possible because ensureConstructed() would have initiated the
      // construction task which would have taken an input lock as well as the isolate lock,
      // which should have prevented any other code from executing on the actor until they
      // were released.
      KJ_FAIL_ASSERT("actor still initializing when getHandler() called");
    }
    KJ_CASE_ONEOF(handler, api::ExportedHandler) {
      return handler;
    }
    KJ_CASE_ONEOF(exception, kj::Exception) {
      kj::throwException(exception.clone());
    }
  }
  KJ_UNREACHABLE;
}

ActorObserver& Worker::Actor::getMetrics() {
  return *impl->metrics;
}

kj::Rc<NonHibernatableWebSocketCount> Worker::Actor::getNonHibernatableWebSocketCount() {
  return impl->nonHibernatableWebSocketCount.addRef();
}

kj::Own<Worker::Actor::WaitUntilTaskHandle> Worker::Actor::addedWaitUntilTask() {
  KJ_IF_SOME(tracker, waitUntilTaskTracker) {
    return tracker->registerTask();
  }
  return kj::Own<WaitUntilTaskHandle>();
}

InputGate& Worker::Actor::getInputGate() {
  return impl->inputGate;
}

OutputGate& Worker::Actor::getOutputGate() {
  return impl->outputGate;
}

void Worker::Actor::requireNotAborted() {
  // A hard abort keeps its reason even after it releases the IoContext. An existing IoContext can
  // also have aborted on its own.
  auto reason = impl->abortedWith.map([](kj::Exception& e) { return e.clone(); });
  if (reason == kj::none) {
    KJ_IF_SOME(ctx, impl->ioContext) {
      reason = ctx->getAbortReason();
    }
  }

  KJ_IF_SOME(e, reason) {
    throwActorRefusal(e);
  }
}

void Worker::Actor::requireNotRetiring() {
  KJ_IF_SOME(e, impl->retiringWith) {
    throwActorRefusal(e);
  }
}

kj::Maybe<kj::Exception> Worker::Actor::getRetireReason() {
  return impl->retiringWith.map([](kj::Exception& e) { return e.clone(); });
}

kj::Maybe<IoContext&> Worker::Actor::getIoContext() {
  return impl->ioContext.map([](kj::Own<IoContext>& rc) -> IoContext& { return *rc; });
}

void Worker::Actor::setIoContext(kj::Own<IoContext> context) {
  KJ_REQUIRE(impl->ioContext == kj::none);
  KJ_IF_SOME(f, impl->abortFulfiller) {
    f.get()->fulfill(context->onAbort());
    impl->abortFulfiller = kj::none;
  }
  auto& limitEnforcer = context->getLimitEnforcer();
  impl->ioContext = kj::mv(context);
  impl->metricsFlushLoopTask =
      impl->metrics->flushLoop(impl->timerChannel, limitEnforcer)
          .eagerlyEvaluate([](kj::Exception&& e) { LOG_EXCEPTION("actorMetricsFlushLoop", e); });
}

jsg::JsObject Worker::Actor::getCtx(jsg::Lock& js) {
  return KJ_REQUIRE_NONNULL(impl->ctxObject).getHandle(js);
}

jsg::JsValue Worker::Actor::getEnv(jsg::Lock& js) {
  return jsg::JsValue(KJ_REQUIRE_NONNULL(worker->impl->env).getHandle(js));
}

kj::Maybe<kj::Rc<Worker::Actor::HibernationManager>> Worker::Actor::getHibernationManager() {
  return impl->hibernationManager.map([](kj::Rc<HibernationManager>& hib) { return hib.addRef(); });
}

kj::Maybe<uint64_t> Worker::Actor::getHolderToken() {
  return impl->holderToken;
}

bool Worker::Actor::ownsHibernatedSockets(HibernationManager& manager) {
  KJ_IF_SOME(owner, manager.getOwningActor()) {
    // The owner is still running, so nothing was handed over. Another actor taking the manager
    // would redirect the owner's events to itself.
    return &owner == this;
  }

  // The owner is gone, which is what a code update or an eviction leaves behind. Its sockets pass
  // to the next actor of the same holder, and to nothing else.
  KJ_IF_SOME(ownerToken, manager.getOwningHolderToken()) {
    KJ_IF_SOME(token, getHolderToken()) {
      return token == ownerToken;
    }
    return false;
  }

  // No token to compare, so fall back to the ID. That admits a sibling facet, which uses its
  // parent's ID by default, so embedders running facets are expected to supply a token.
  KJ_IF_SOME(ownerId, manager.getOwningActorId()) {
    return idsEqual(ownerId, getId());
  }

  // Never owned, so there is nothing to inherit and nothing to disturb.
  return true;
}

void Worker::Actor::attachHibernationManager(HibernationManager& manager) {
  // Not the cleanest way to provide hibernation manager with a timer channel reference, but
  // where HibernationManager is constructed (actor-state), we don't have a timer channel ref.
  manager.setTimerChannel(impl->timerChannel);

  manager.setOwningActor(*this);

  // The loopback goes last: supplying it releases events the manager queued while it had no actor,
  // and those dispatch against the owning actor set just above.
  manager.setLoopback(impl->loopback->addRef());
}

void Worker::Actor::setHibernationManager(kj::Rc<HibernationManager> hib) {
  KJ_REQUIRE(impl->hibernationManager == kj::none);

  // A manager built by acceptWebSocket() already points here, but an adopted one still carries the
  // loopback and owning actor of the outgoing generation. Leaving those in place would send its
  // events to a dead generation, or queue them for a loopback nothing will supply.
  attachHibernationManager(*hib);

  impl->hibernationManager = kj::mv(hib);
}

kj::Maybe<uint16_t> Worker::Actor::getHibernationEventType() {
  return impl->hibernationEventType;
}

kj::Own<Worker::Actor::WeakRef> Worker::Actor::getWeakRef() {
  return kj::addRef(*selfRef);
}

kj::Own<Worker::Actor> Worker::Actor::addRef() {
  KJ_IF_SOME(t, tracker) {
    // We can attachToThisReference() here, attached object's lifetime being tied to refcounted
    // instance is deliberate.
    return kj::addRef(*this).attachToThisReference(t.get()->startRequest());
  } else {
    return kj::addRef(*this);
  }
}

namespace {

// Best-effort bound on draining queued WebSocket outgoing pumps after `onHibernate` finishes and
// storage writes flush, so a stalled peer cannot hold up hibernation or waiting requests.
constexpr kj::Duration ON_HIBERNATE_WS_DRAIN_TIMEOUT = 2 * kj::SECONDS;

// Calls the actor's onHibernate handler and waits for it to settle, up to the handler's budget.
kj::Promise<EventOutcome> callOnHibernateHandler(Worker::Lock& lock,
    IoContext& context,
    jsg::JsFunction handler,
    jsg::JsValue instance,
    Worker::Actor::HibernationReason reason) {
  jsg::Lock& js = lock;
  auto info = js.obj();
  info.set(js, "reason", js.str(kj::str(reason)));
  info.recursivelyFreeze(js);

  // Unlike an alarm timeout, this doesn't abort the IoContext. The caller then cancels whatever
  // the handler left running and flushes the writes it made.
  auto timeout =
      context.afterLimitTimeout(context.getLimitEnforcer().getOnHibernateLimit()).then([]() {
    LOG_NOSENTRY(WARNING, "onHibernate handler exceeded its allowed execution time");
    return EventOutcome::EXCEEDED_WALL_TIME;
  });

  auto promise = js.toVoidPromise(handler.call(js, instance, info));
  return context.awaitJs(js, kj::mv(promise)).then([]() {
    return EventOutcome::OK;
  }).exclusiveJoin(kj::mv(timeout));
}

// Classifies a failed handler run like a failed alarm: a limit the handler exceeded, otherwise
// EXCEPTION for an error attributable to the handler and CANCELED for an internal one.
EventOutcome onHibernateFailureOutcome(
    IoContext& context, IoContext::IncomingRequest& request, kj::Exception&& e) {
  request.getMetrics().reportFailure(e);
  bool isUserError = jsg::isTunneledException(e.getDescription()) ||
      e.getDetail(jsg::EXCEPTION_IS_USER_ERROR) != kj::none;
  context.logUncaughtExceptionAsync(
      UncaughtExceptionSource::ON_HIBERNATE_HANDLER, kj::mv(e), request);

  KJ_IF_SOME(outcome, context.getLimitEnforcer().getLimitsExceeded()) {
    return outcome;
  }
  return isUserError ? EventOutcome::EXCEPTION : EventOutcome::CANCELED;
}

}  // namespace

bool Worker::Actor::hasOnHibernateHandler() {
  // A handler implies the instance was constructed in an IoContext, so if there is none, the
  // actor has already been shut down, e.g. by an abort. Once runOnHibernate() has started, the
  // handler cannot run again on this actor instance.
  return impl->onHibernateHandler != kj::none && impl->ioContext != kj::none &&
      !impl->onHibernateStarted;
}

kj::Promise<EventOutcome> Worker::Actor::runOnHibernate(
    kj::Own<IoContext::IncomingRequest> incomingRequest, HibernationReason reason) {
  impl->onHibernateStarted = true;
  IoContext& context = incomingRequest->getContext();
  // Cross-context actions queued while the actor was idle are dropped rather than run with the
  // handler: they would use up its CPU budget, and the cleanup below would cancel whatever they
  // start. Those queued once its request is current still run, since the handler may await them.
  incomingRequest->delivered("onHibernate"_kj, DropQueuedCrossContextActions::YES);
  context.getLimitEnforcer().limitOnHibernateCpu();

  // An event canceled before the handler settles, e.g. by abort(), never reaches the report below.
  bool reported = false;
  KJ_DEFER(if (!reported) {
    incomingRequest->getMetrics().reportCanceled();
    impl->metrics->onHibernateFinished(EventOutcome::CANCELED);
  });

  // Nothing may run in the actor after its handler. The cleanup also runs if the event is canceled
  // while the handler is pending.
  KJ_DEFER(incomingRequest->cancelPendingWorkForHibernation());

  // An abort between the event's dispatch and here cancels it too. One the handler causes, e.g.
  // with ctx.abort(), is a failure of the handler.
  KJ_IF_SOME(e, context.getAbortReason()) {
    kj::throwFatalException(kj::mv(e));
  }

  EventOutcome outcome;
  KJ_TRY {
    outcome = co_await context.run(
        [reason](Worker::Lock& lock, IoContext& context) -> kj::Promise<EventOutcome> {
      auto traceScope = context.makeRequestTraceScope(lock);
      jsg::Lock& js = lock;
      auto& actor = KJ_ASSERT_NONNULL(context.getActor());
      auto& handler = KJ_ASSERT_NONNULL(actor.impl->onHibernateHandler);
      auto& instance = KJ_ASSERT_NONNULL(actor.impl->classInstance.tryGet<api::ExportedHandler>());
      return callOnHibernateHandler(
          lock, context, handler.getHandle(js), jsg::JsValue(instance.self.getHandle(js)), reason);
    });
  }
  KJ_CATCH(e) {
    outcome = onHibernateFailureOutcome(context, *incomingRequest, kj::mv(e));
  }
  impl->metrics->onHibernateFinished(outcome);
  reported = true;
  KJ_IF_SOME(t, incomingRequest->getWorkerTracer()) {
    t.setReturn(context.now());
  }
  co_return outcome;
}

kj::Promise<void> Worker::Actor::flushAfterOnHibernate() {
  // The writes the handler made must be flushed before a successor can read storage. A failed
  // flush rejects, as does a broken output gate or an aborted IoContext: each leaves the actor
  // broken. `self` keeps the actor alive without the request tracking that addRef() adds.
  return impl->abortCanceler.wrap(
      kj::coCapture([self = kj::addRef(*this)]() mutable -> kj::Promise<void> {
    auto requireNotAborted = [&self]() -> IoContext& {
      IoContext& context = KJ_UNWRAP_OR(self->getIoContext(), {
        kj::throwFatalException(
            KJ_EXCEPTION(DISCONNECTED, "actor was shut down after its onHibernate handler ran"));
      });
      KJ_IF_SOME(e, context.getAbortReason()) {
        kj::throwFatalException(kj::mv(e));
      }
      return context;
    };
    // The canceler doesn't cancel this for an abort() that came before it. An in-flight flush
    // outlives the abort, and might never complete.
    requireNotAborted();
    KJ_IF_SOME(persistent, self->getPersistent()) {
      KJ_IF_SOME(flush, persistent.onNoPendingFlush(SpanParent(nullptr))) {
        co_await flush;
      }
    }
    if (self->impl->outputGate.isBroken()) {
      co_await self->impl->outputGate.onBroken();
    }
    IoContext& context = requireNotAborted();
    if (context.hasPendingWebSocketPumps()) {
      // Storage flush above released the output gate, so any ws.send() / ws.close() queued by
      // onHibernate can now write to the wire. Drain them best-effort so a stalled peer cannot
      // hold up hibernation or waiting requests indefinitely.
      auto timeout =
          self->impl->timerChannel.afterLimitTimeout(ON_HIBERNATE_WS_DRAIN_TIMEOUT).then([]() {
        LOG_NOSENTRY(WARNING, "onHibernate WebSocket drain exceeded its allowed time");
      });
      co_await context.drainWebSocketPumps().exclusiveJoin(kj::mv(timeout));
      requireNotAborted();
    }
  })());
}

// =======================================================================================

uint Worker::Isolate::getCurrentLoad() const {
  return asyncLockQueue.getCurrentLoad();
}

uint Worker::Isolate::getLockSuccessCount() const {
  return __atomic_load_n(&impl->lockSuccessCount, __ATOMIC_RELAXED);
}

kj::Own<const Worker::Script> Worker::Isolate::newScript(kj::StringPtr scriptId,
    const Script::Source& source,
    IsolateObserver::StartType startType,
    SpanParent parentSpan,
    kj::Own<workerd::VirtualFileSystem> vfs,
    kj::Maybe<ValidationErrorReporter&> errorReporter,
    kj::Maybe<kj::Own<api::pyodide::ArtifactBundler_State>> artifacts,
    kj::Maybe<kj::Arc<workerd::jsg::modules::ModuleRegistry>> maybeNewModuleRegistry) const {
  // Script doesn't already exist, so compile it.
  return kj::atomicRefcounted<Script>(kj::atomicAddRef(*this), scriptId, source, startType,
      errorReporter, kj::mv(artifacts), kj::mv(parentSpan), kj::mv(vfs),
      kj::mv(maybeNewModuleRegistry));
}

void Worker::Isolate::startedRequest() const {
  inFlightRequests.fetch_add(1);
}

kj::Maybe<kj::Promise<void>> Worker::Isolate::completedRequest() const {
  limitEnforcer->completedRequest(id);
  if (inFlightRequests.fetch_sub(1) == 1 &&
      (v8Loading.load() || !util::Autogate::isEnabled(util::AutogateKey::NO_IDLE_GC)) &&
      !idleNotificationPending.exchange(true)) {
    return notifyV8WhenIdle(getWeakRef());
  }
  return kj::none;
}

kj::Promise<void> Worker::Isolate::notifyV8WhenIdle(kj::Own<const WeakIsolateRef> weakIsolate) {
  {
    // Cleared before `inFlightRequests` is read, so that a request completing after the read
    // starts a new task, and on cancellation, so that the isolate's other threads still can.
    auto clearPending = kj::defer([&weakIsolate]() {
      KJ_IF_SOME(isolate, weakIsolate->tryAddStrongRef()) {
        isolate->idleNotificationPending.store(false);
      }
    });
    co_await AsyncLock::whenThreadIdle();
  }

  auto isolate = KJ_UNWRAP_OR(weakIsolate->tryAddStrongRef(), co_return);
  if (isolate->inFlightRequests.load() != 0) co_return;

  // A thread queued for the lock means the isolate is in use by something that is not a request,
  // such as a prewarm or a dynamic import, so it is not idle. Waiting behind it would also keep
  // this thread from taking any other isolate's lock.
  auto queueLock =
      KJ_UNWRAP_OR(isolate->asyncLockQueue.tryLock(kj::atomicAddRef(*isolate)), co_return);
  auto lockTiming = isolate->getMetrics().tryCreateLockTiming(SpanParent(nullptr));
  KJ_IF_SOME(lt, lockTiming) {
    lt->reportAsyncInfo(0, false, 0);
  }
  AsyncLock asyncLock(kj::mv(queueLock), kj::mv(lockTiming));
  isolate->runInLockScope(asyncLock, [&](jsg::Lock& js) {
    // A request delivered in the meantime gets its own notification when it completes.
    if (isolate->inFlightRequests.load() == 0) {
      js.v8Isolate->SetIsLoading(false);
      isolate->v8Loading.store(false);
      if (isolate->getLimitEnforcer().exitJs(js)) {
        const_cast<Isolate&>(*isolate).disconnectInspector();
      }
    }
  });
}

bool Worker::Isolate::isInspectorEnabled() const {
  return impl->inspector != kj::none;
}

kj::Maybe<kj::Own<AsyncTraceListener>> Worker::Isolate::newAsyncTraceInspectorSink() const {
  KJ_IF_SOME(i, impl->inspector) {
    if (impl->inspectorClient->hasSession()) {
      return workerd::newAsyncTraceInspectorSink(*i, impl->v8Isolate);
    }
  }
  return kj::none;
}

kj::Maybe<v8_inspector::V8Inspector&> Worker::Isolate::tryGetV8Inspector() const {
  KJ_IF_SOME(i, impl->inspector) {
    return *i.get();
  }
  return kj::none;
}

namespace {

// We only run the inspector within process sandboxes. There, it is safe to query the real clock
// for some things, and we do so because we may not have a IoContext available to get
// Spectre-safe time.

// Monotonic time in seconds with millisecond precision.
double getMonotonicTimeForProcessSandboxOnly() {
  KJ_REQUIRE(!isMultiTenantProcess(), "precise timing not safe in multi-tenant processes");
  auto timePoint = kj::systemPreciseMonotonicClock().now();
  return (timePoint - kj::origin<kj::TimePoint>()) / kj::MILLISECONDS / 1e3;
}

// Wall time in seconds with millisecond precision.
double getWallTimeForProcessSandboxOnly() {
  KJ_REQUIRE(!isMultiTenantProcess(), "precise timing not safe in multi-tenant processes");
  auto timePoint = kj::systemPreciseCalendarClock().now();
  return (timePoint - kj::UNIX_EPOCH) / kj::MILLISECONDS / 1e3;
}
}  // namespace

class Worker::Isolate::ResponseStreamWrapper final: public kj::AsyncOutputStream {
 public:
  ResponseStreamWrapper(kj::Own<const Isolate> isolate,
      kj::String requestId,
      kj::Own<kj::AsyncOutputStream> inner,
      api::StreamEncoding encoding,
      RequestObserver& requestMetrics)
      : constIsolate(kj::mv(isolate)),
        requestId(kj::mv(requestId)),
        inner(kj::mv(inner)),
        requestMetrics(requestMetrics) {
    if (encoding == api::StreamEncoding::GZIP) {
      compStream.emplace().init<kj::GzipOutputStream>(decodedBuf, kj::GzipOutputStream::DECOMPRESS);
    } else if (encoding == api::StreamEncoding::BROTLI) {
      compStream.emplace().init<kj::BrotliOutputStream>(
          decodedBuf, kj::BrotliOutputStream::DECOMPRESS);
    }
  }

  ~ResponseStreamWrapper() noexcept(false) {
    // It's possible that we already have an isolate lock, in which case we
    // don't want to grab another one. Here, we can determine if we have a
    // lock by checking if there is a current IoContext, if we do then we
    // definitely have a current lock.
    // While it is possible for us to have an isolate lock without a current
    // IoContext, it is quite unlikely that we'd be cleaning up a
    // ResponseStreamWrapper in that situation, so checking for the current
    // IoContext should work fine.
    if (IoContext::hasCurrent()) {
      reportToInspector();
    } else {
      // In this case we assume we don't have a lock and need to grab one.
      // If we continue to get warnings that we're taking the isolate lock
      // recursively here, that means we're cleaning these outside of the
      // IoContext but still have the isolate lock. In that case, we would
      // likely need to add an API to jsg::Lock to get the current lock
      // rather than relying on the IoContext.
      jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
        Isolate::Impl::Lock recordedLock(*constIsolate, InspectorLock(requestMetrics), stackScope);
        reportToInspector();
      });
    }
  }

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    reportBytes(buffer);
    return inner->write(buffer);
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    for (auto& piece: pieces) {
      reportBytes(piece);
    }
    return inner->write(pieces);
  }
  void reportBytes(kj::ArrayPtr<const byte> buffer) {
    if (buffer.size() == 0) {
      return;
    }

    rawSize += buffer.size();

    auto prevDecodedSize = decodedBuf.getWrittenSize();
    KJ_IF_SOME(comp, compStream) {
      KJ_SWITCH_ONEOF(comp) {
        KJ_CASE_ONEOF(gzip, kj::GzipOutputStream) {
          // On invalid gzip discard the previously decoded body and rethrow to stop the stream.
          // This way we will report sizes up to this point but won't read any more invalid data.
          KJ_ON_SCOPE_FAILURE(decodedBuf.reset());

          gzip.write(buffer);
          gzip.flush();
        }
        KJ_CASE_ONEOF(brotli, kj::BrotliOutputStream) {
          KJ_ON_SCOPE_FAILURE(decodedBuf.reset());

          brotli.write(buffer);
          brotli.flush();
        }
      }
    } else {
      decodedBuf.write(buffer);
    }
    auto decodedChunkSize = decodedBuf.getWrittenSize() - prevDecodedSize;

    jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) {
      Isolate::Impl::Lock recordedLock(*constIsolate, InspectorLock(requestMetrics), stackScope);
      auto& isolate = const_cast<Isolate&>(*constIsolate);

      KJ_IF_SOME(i, isolate.currentInspectorSession) {
        capnp::MallocMessageBuilder message;

        auto event = message.initRoot<cdp::Event>();

        auto params = event.initNetworkDataReceived();
        params.setRequestId(requestId);
        params.setEncodedDataLength(buffer.size());
        params.setDataLength(decodedChunkSize);
        params.setTimestamp(getMonotonicTimeForProcessSandboxOnly());

        i.sendNotification(event);
      }
    });
  }

  // Intentionally not wrapping `tryPumpFrom` to force consumer to use `write` in a loop which,
  // in turn, will report each chunk to the inspector to show progress of a slow response.
  //
  // tryWriteSync() is likewise intentionally not overridden. The inherited default always
  // declines, forcing every chunk through write() above so that it is reported to the
  // inspector. Do NOT add a forwarding override that calls reportBytes(): reportBytes()
  // unconditionally acquires the isolate lock, and unlike write() -- which is only invoked
  // from the response pump without the isolate lock held -- tryWriteSync() is reached from
  // paths that already hold it (e.g. a JS writer.write() taking the internal controller's
  // synchronous fast path through EncodedAsyncOutputStream), so it would recursively acquire
  // the lock. This wrapper only exists while an inspector session has network inspection
  // enabled, so the lost fast path is not a concern.

  kj::Promise<void> whenWriteDisconnected() override {
    return inner->whenWriteDisconnected();
  }

 private:
  using InspectorLock = InspectorChannelImpl::InspectorLock;

  kj::Own<const Isolate> constIsolate;
  kj::String requestId;
  kj::Own<kj::AsyncOutputStream> inner;
  size_t rawSize = 0;
  LimitedBodyWrapper decodedBuf;
  kj::Maybe<kj::OneOf<kj::GzipOutputStream, kj::BrotliOutputStream>> compStream;
  RequestObserver& requestMetrics;

  // Called when the wrapper is destroyed.
  // This should only ever be called when we are holding the isolate lock.
  void reportToInspector() {
    auto& isolate = const_cast<Isolate&>(*constIsolate);

    KJ_IF_SOME(i, isolate.currentInspectorSession) {
      capnp::MallocMessageBuilder message;

      auto event = message.initRoot<cdp::Event>();

      auto params = event.initNetworkLoadingFinished();
      params.setRequestId(requestId);
      params.setEncodedDataLength(rawSize);
      params.setTimestamp(getMonotonicTimeForProcessSandboxOnly());
      auto response = params.initCfResponse();
      KJ_IF_SOME(body, decodedBuf.getArray()) {
        response.setBase64Encoded(true);
        response.setBody(kj::encodeBase64(body));
      }

      i.sendNotification(event);
    }
  }
};

class Worker::Isolate::SubrequestClient final: public WorkerInterface, public kj::PtrTarget {
 public:
  explicit SubrequestClient(kj::Own<const Isolate> isolate,
      kj::Own<WorkerInterface> inner,
      kj::HttpHeaderId contentEncodingHeaderId,
      RequestObserver& requestMetrics)
      : constIsolate(kj::mv(isolate)),
        inner(kj::mv(inner)),
        contentEncodingHeaderId(contentEncodingHeaderId),
        requestMetrics(kj::addRef(requestMetrics)) {}
  KJ_DISALLOW_COPY_AND_MOVE(SubrequestClient);
  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override;
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      kj::HttpService::ConnectResponse& tunnel,
      kj::HttpConnectSettings settings) override;
  kj::Promise<void> prewarm(kj::StringPtr url) override;
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override;
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override;
  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override;
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override;

 private:
  kj::Own<const Isolate> constIsolate;
  kj::Own<WorkerInterface> inner;
  kj::HttpHeaderId contentEncodingHeaderId;
  kj::Own<RequestObserver> requestMetrics;
};

kj::Promise<void> Worker::Isolate::SubrequestClient::request(kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& requestBody,
    kj::HttpService::Response& response) {
  using InspectorLock = InspectorChannelImpl::InspectorLock;

  auto signalRequest = [this, method, urlCopy = kj::str(url),
                           headersCopy = headers.clone()]() -> kj::Maybe<kj::String> {
    return jsg::runInV8Stack([&](jsg::V8StackScope& stackScope) -> kj::Maybe<kj::String> {
      Isolate::Impl::Lock recordedLock(*constIsolate, InspectorLock(*requestMetrics), stackScope);
      auto& lock = *recordedLock.lock;
      auto& isolate = const_cast<Isolate&>(*constIsolate);

      if (isolate.currentInspectorSession == kj::none) {
        return kj::none;
      }

      auto& i = KJ_ASSERT_NONNULL(isolate.currentInspectorSession);
      if (!i.isNetworkEnabled()) {
        return kj::none;
      }

      return lock.withinHandleScope([&] {
        auto requestId = kj::str(isolate.nextRequestId++);

        capnp::MallocMessageBuilder message;

        auto event = message.initRoot<cdp::Event>();

        auto params = event.initNetworkRequestWillBeSent();
        params.setRequestId(requestId);
        params.setLoaderId("");
        params.setTimestamp(getMonotonicTimeForProcessSandboxOnly());
        params.setWallTime(getWallTimeForProcessSandboxOnly());
        params.setType(cdp::Page::ResourceType::FETCH);

        auto initiator = params.initInitiator();
        initiator.setType(cdp::Network::Initiator::Type::SCRIPT);
        stackTraceToCDP(lock, initiator.initStack());

        auto request = params.initRequest();
        request.setUrl(urlCopy);
        request.setMethod(kj::str(method));

        headersToCDP(headersCopy, request.initHeaders());

        i.sendNotification(event);
        return kj::mv(requestId);
      });
    });
  };

  auto signalResponse =
      [this](kj::String requestId, uint statusCode, kj::StringPtr statusText,
          const kj::HttpHeaders& headers,
          kj::Own<kj::AsyncOutputStream> responseBody) -> kj::Own<kj::AsyncOutputStream> {
    // Note that we cannot take the isolate lock here, because if this is a worker-to-worker
    // subrequest, the destination isolate's lock may already be held, and we can't take multiple
    // isolate locks at once as this could lead to deadlock if the lock orders aren't consistent.
    //
    // Meanwhile, though, `statusText` and `headers` may point to things that will go away
    // immediately after we return. So, let's construct our message now, so that we don't have to
    // make redundant copies.
    //
    // Note that signalResponse() is only called at all if signalRequest() determined that network
    // inspection is enabled.

    auto message = kj::heap<capnp::MallocMessageBuilder>();

    auto event = message->initRoot<cdp::Event>();

    auto params = event.initNetworkResponseReceived();
    params.setRequestId(requestId);
    params.setTimestamp(getMonotonicTimeForProcessSandboxOnly());
    params.setType(cdp::Page::ResourceType::OTHER);

    auto response = params.initResponse();
    response.setStatus(statusCode);
    response.setStatusText(statusText);
    response.setProtocol("http/1.1");
    KJ_IF_SOME(type, headers.get(kj::HttpHeaderId::CONTENT_TYPE)) {
      KJ_IF_SOME(parsed, MimeType::tryParse(type, MimeType::IGNORE_PARAMS)) {
        response.setMimeType(parsed.toString());

        // Normally Chrome would know what it's loading based on an element or API used for
        // the request. We don't have that privilege, but still want network filters to work,
        // so we do our best-effort guess of the resource type based on its mime type.
        if (MimeType::HTML == parsed || MimeType::XHTML == parsed) {
          params.setType(cdp::Page::ResourceType::DOCUMENT);
        } else if (MimeType::CSS == parsed) {
          params.setType(cdp::Page::ResourceType::STYLESHEET);
        } else if (MimeType::isJavascript(parsed)) {
          params.setType(cdp::Page::ResourceType::SCRIPT);
        } else if (MimeType::isImage(parsed)) {
          params.setType(cdp::Page::ResourceType::IMAGE);
        } else if (MimeType::isAudio(parsed) || MimeType::isVideo(parsed)) {
          params.setType(cdp::Page::ResourceType::MEDIA);
        } else if (MimeType::isFont(parsed)) {
          params.setType(cdp::Page::ResourceType::FONT);
        } else if (MimeType::MANIFEST_JSON == parsed) {
          params.setType(cdp::Page::ResourceType::MANIFEST);
        } else if (MimeType::VTT == parsed) {
          params.setType(cdp::Page::ResourceType::TEXT_TRACK);
        } else if (MimeType::EVENT_STREAM == parsed) {
          params.setType(cdp::Page::ResourceType::EVENT_SOURCE);
        } else if (MimeType::isXml(parsed) || MimeType::isJson(parsed)) {
          params.setType(cdp::Page::ResourceType::XHR);
        }

      } else {
        response.setMimeType(MimeType::PLAINTEXT_STRING);
      }
    } else {
      response.setMimeType(MimeType::PLAINTEXT_STRING);
    }
    headersToCDP(headers, response.initHeaders());

    auto encoding = api::StreamEncoding::IDENTITY;
    KJ_IF_SOME(encodingStr, headers.get(contentEncodingHeaderId)) {
      if (encodingStr == "gzip") {
        encoding = api::StreamEncoding::GZIP;
      } else if (encodingStr == "br") {
        encoding = api::StreamEncoding::BROTLI;
      }
    }

    // Defer to a later turn of the event loop so that it's safe to take a lock.
    return kj::newPromisedStream(kj::evalLater(
        [weakThis = addWeakToThis(), responseBody = kj::mv(responseBody), message = kj::mv(message),
            event, encoding,
            requestId = kj::mv(requestId)]() mutable -> kj::Own<kj::AsyncOutputStream> {
      auto& self = KJ_REQUIRE_NONNULL(
          weakThis.tryGet(), "SubrequestClient destroyed before response was inspected");
      // Now we know we can lock...
      return jsg::runInV8Stack(
          [&](jsg::V8StackScope& stackScope) mutable -> kj::Own<kj::AsyncOutputStream> {
        Isolate::Impl::Lock recordedLock(
            *self.constIsolate, InspectorLock(*self.requestMetrics), stackScope);
        auto& isolate = const_cast<Isolate&>(*self.constIsolate);

        // We shouldn't even get here if network inspection isn't active since signalRequest() would
        // have returned null... but double-check anyway.
        if (isolate.currentInspectorSession == kj::none) {
          return kj::mv(responseBody);
        }

        auto& i = KJ_ASSERT_NONNULL(isolate.currentInspectorSession);
        if (!i.isNetworkEnabled()) {
          return kj::mv(responseBody);
        }

        i.sendNotification(event);

        return kj::heap<ResponseStreamWrapper>(kj::atomicAddRef(*self.constIsolate),
            kj::mv(requestId), kj::mv(responseBody), encoding, *self.requestMetrics);
      });
    }));
  };
  using SignalResponse = decltype(signalResponse);

  class ResponseWrapper final: public kj::HttpService::Response {
   public:
    ResponseWrapper(
        kj::HttpService::Response& inner, kj::String requestId, SignalResponse signalResponse)
        : inner(inner),
          requestId(kj::mv(requestId)),
          signalResponse(kj::mv(signalResponse)) {}

    kj::Own<kj::AsyncOutputStream> send(uint statusCode,
        kj::StringPtr statusText,
        const kj::HttpHeaders& headers,
        kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
      auto body = inner.send(statusCode, statusText, headers, expectedBodySize);
      return signalResponse(kj::mv(requestId), statusCode, statusText, headers, kj::mv(body));
    }

    kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
      auto webSocket = inner.acceptWebSocket(headers);
      // TODO(someday): Support sending WebSocket frames over CDP. For now we fake an empty
      //   response.
      signalResponse(kj::mv(requestId), 101, "Switching Protocols", headers, newNullOutputStream());
      return kj::mv(webSocket);
    }

   private:
    kj::HttpService::Response& inner;
    kj::String requestId;
    SignalResponse signalResponse;
  };

  // For accurate lock metrics, we want to avoid taking a recursive isolate lock, so we postpone
  // the request until a later turn of the event loop.
  auto maybeRequestId = co_await kj::evalLater(kj::mv(signalRequest));

  // While we checked above that the headers are valid, let's check again
  // after the co_await...
  KJ_IF_SOME(rid, maybeRequestId) {
    ResponseWrapper wrapper(response, kj::mv(rid), kj::mv(signalResponse));
    co_await inner->request(method, url, headers, requestBody, wrapper);
  } else {
    co_await inner->request(method, url, headers, requestBody, response);
  }
}

kj::Promise<void> Worker::Isolate::SubrequestClient::connect(kj::StringPtr host,
    const kj::HttpHeaders& headers,
    kj::AsyncIoStream& connection,
    kj::HttpService::ConnectResponse& tunnel,
    kj::HttpConnectSettings settings) {
  // TODO(someday): EW-7116 Figure out how to represent TCP connections in the devtools network tab.
  return inner->connect(host, headers, connection, tunnel, kj::mv(settings));
}

// TODO(someday): Log other kinds of subrequests?
kj::Promise<void> Worker::Isolate::SubrequestClient::prewarm(kj::StringPtr url) {
  return inner->prewarm(url);
}
kj::Promise<WorkerInterface::ScheduledResult> Worker::Isolate::SubrequestClient::runScheduled(
    kj::Date scheduledTime, kj::StringPtr cron) {
  return inner->runScheduled(scheduledTime, cron);
}
kj::Promise<WorkerInterface::AlarmResult> Worker::Isolate::SubrequestClient::runAlarm(
    kj::Date scheduledTime, uint32_t retryCount) {
  return inner->runAlarm(scheduledTime, retryCount);
}
kj::Promise<kj::Maybe<kj::Date>> Worker::Isolate::SubrequestClient::abandonAlarm(
    kj::Date scheduledTime) {
  return inner->abandonAlarm(scheduledTime);
}
kj::Promise<WorkerInterface::CustomEvent::Result> Worker::Isolate::SubrequestClient::customEvent(
    kj::Own<CustomEvent> event) {
  return inner->customEvent(kj::mv(event));
}

kj::Own<WorkerInterface> Worker::Isolate::wrapSubrequestClient(kj::Own<WorkerInterface> client,
    kj::HttpHeaderId contentEncodingHeaderId,
    RequestObserver& requestMetrics) const {
  if (impl->inspector != kj::none) {
    client = kj::heap<SubrequestClient>(
        kj::atomicAddRef(*this), kj::mv(client), contentEncodingHeaderId, requestMetrics);
  }

  return client;
}

}  // namespace workerd
