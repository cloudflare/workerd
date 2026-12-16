// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "performance.h"

#include "performance-bootstrap.h"

#include <workerd/io/io-util.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/io/worker.h>

#include <kj/encoding.h>

namespace workerd::api {

kj::Maybe<kj::Own<jsg::Wrappable>> Performance::snapshotClone() const {
  if (!entries.empty() || hasEventListeners()) return kj::none;
  // The current isolate's limit enforcer, not `isolateLimitEnforcer`: this runs in the zygote, to
  // produce the copy stored in the SnapshotArtifact, and again in every Worker started from that
  // snapshot, on the stored copy, to produce the instance attached to the restored wrapper. The
  // member would hand each Worker the zygote's enforcer, destroyed with the zygote's isolate. For
  // the same reason the stored copy refers to a dead enforcer, and nothing but this method may be
  // called on it.
  auto& js = jsg::Lock::current();
  return ownAsWrappable(
      kj::refcounted<Performance>(js, Worker::Isolate::from(js).getLimitEnforcer()));
}

double Performance::now(jsg::Lock& js) {
  // We define performance.now() for compatibility purposes, but due to Spectre concerns it
  // returns exactly what Date.now() returns.
  isolateLimitEnforcer.markPerfEvent("performance_now"_kjc);
  return dateNow();
}

v8::Local<v8::FunctionTemplate> getPerformanceTemplateForBootstrap(jsg::Lock& js) {
  return js.getTemplateFor<Performance>();
}

v8::CppHeapPointerTagRange getPerformanceTagRangeForBootstrap(jsg::Lock& js) {
  return js.getWrappableTagRangeFor<Performance>();
}

double performanceNowForBootstrap(
    jsg::Lock& js, v8::Local<v8::Object> instance, v8::CppHeapPointerTagRange tagRange) {
  // The signature check accepts exactly the wrappers built from Performance's template, so this
  // reads the C++ object straight out of the wrapper, as JSG's own method dispatch does.
  auto& self = jsg::downcastWrappable<Performance>(
      *jsg::Wrappable::unwrapFromShimInRangeOrAbort(js.v8Isolate, instance, tagRange));
  return self.now(js);
}

jsg::JsObject getPerformancePrototypeForBootstrap(jsg::Lock& js) {
  return js.getPrototypeFor<Performance>();
}

namespace {
// The value a mark or measure keeps as its `detail`: a structured clone of the caller's value.
// Throws a DataCloneError when the value can't be cloned.
jsg::Optional<jsg::JsRef<jsg::JsValue>> entryDetail(
    jsg::Lock& js, jsg::Optional<jsg::JsRef<jsg::JsValue>> detail) {
  KJ_IF_SOME(d, detail) {
    return jsg::JsRef(js, d.getHandle(js).structuredClone(js));
  }
  return kj::none;
}

// The read-only attributes of the PerformanceTiming interface. The User Timing spec resolves these
// names from navigation timing, which exists only in a Window, so measure() rejects them.
constexpr kj::StringPtr PERFORMANCE_TIMING_NAMES[] = {"navigationStart"_kj, "unloadEventStart"_kj,
  "unloadEventEnd"_kj, "redirectStart"_kj, "redirectEnd"_kj, "fetchStart"_kj,
  "domainLookupStart"_kj, "domainLookupEnd"_kj, "connectStart"_kj, "connectEnd"_kj,
  "secureConnectionStart"_kj, "requestStart"_kj, "responseStart"_kj, "responseEnd"_kj,
  "domLoading"_kj, "domInteractive"_kj, "domContentLoadedEventStart"_kj,
  "domContentLoadedEventEnd"_kj, "domComplete"_kj, "loadEventStart"_kj, "loadEventEnd"_kj};

// Implements the timestamp branch of the spec's "convert a mark to a timestamp". NaN passes.
double requireTimestamp(double time, kj::StringPtr what) {
  JSG_REQUIRE(!(time < 0), TypeError, "The ", what, " cannot be negative.");
  return time;
}

}  // namespace

jsg::Ref<PerformanceMark> PerformanceMark::constructor(
    jsg::Lock& js, kj::String name, jsg::Optional<Options> maybeOptions) {
  auto options = kj::mv(maybeOptions).orDefault({});
  KJ_IF_SOME(startTime, options.startTime) {
    requireTimestamp(startTime, "startTime"_kj);
  }
  return js.alloc<PerformanceMark>(kj::mv(name), entryDetail(js, kj::mv(options.detail)),
      options.startTime.orDefault([]() { return dateNow(); }));
}

jsg::JsObject PerformanceMark::toJSON(jsg::Lock& js) {
  auto obj = js.objNoProto();
  obj.set(js, "name"_kj, js.str(name));
  obj.set(js, "entryType"_kj, js.str(entryType));
  obj.set(js, "startTime"_kj, js.num(startTime));
  obj.set(js, "duration"_kj, js.num(duration));
  KJ_IF_SOME(d, detail) {
    obj.set(js, "detail"_kj, d.getHandle(js));
  }
  return kj::mv(obj);
}

jsg::JsObject PerformanceMeasure::toJSON(jsg::Lock& js) {
  auto obj = js.objNoProto();
  obj.set(js, "name"_kj, js.str(name));
  obj.set(js, "entryType"_kj, js.str(entryType));
  obj.set(js, "startTime"_kj, js.num(startTime));
  obj.set(js, "duration"_kj, js.num(duration));
  KJ_IF_SOME(d, detail) {
    obj.set(js, "detail"_kj, d.getHandle(js));
  }
  return kj::mv(obj);
}

jsg::JsObject PerformanceEntry::toJSON(jsg::Lock& js) {
  auto obj = js.objNoProto();
  obj.set(js, "name"_kj, js.str(name));
  obj.set(js, "entryType"_kj, js.str(entryType));
  obj.set(js, "startTime"_kj, js.num(startTime));
  obj.set(js, "duration"_kj, js.num(duration));
  return kj::mv(obj);
}

jsg::JsObject PerformanceResourceTiming::toJSON(jsg::Lock& js) {
  JSG_FAIL_REQUIRE(Error, "PerformanceResourceTiming.toJSON is not implemented"_kj);
}

jsg::JsObject PerformanceNodeTiming::toJSON(jsg::Lock& js) {
  auto obj = js.objNoProto();
  obj.set(js, "name"_kj, js.str(name));
  obj.set(js, "entryType"_kj, js.str(entryType));
  obj.set(js, "startTime"_kj, js.num(startTime));
  obj.set(js, "duration"_kj, js.num(duration));
  obj.set(js, "nodeStart"_kj, js.num(0));
  obj.set(js, "v8Start"_kj, js.num(0));
  obj.set(js, "bootstrapComplete"_kj, js.num(0));
  obj.set(js, "environment"_kj, js.num(0));
  obj.set(js, "loopStart"_kj, js.num(0));
  obj.set(js, "loopExit"_kj, js.num(0));
  obj.set(js, "idleTime"_kj, js.num(0));
  // Include uvMetricsInfo in the JSON representation
  auto uvObj = js.objNoProto();
  uvObj.set(js, "loopCount"_kj, js.num(0));
  uvObj.set(js, "events"_kj, js.num(0));
  uvObj.set(js, "eventsWaiting"_kj, js.num(0));
  obj.set(js, "uvMetricsInfo"_kj, uvObj);
  return kj::mv(obj);
}

void Performance::clearMarks(jsg::Optional<kj::String> name) {
  kj::Vector<jsg::Ref<PerformanceEntry>> filtered;

  KJ_IF_SOME(n, name) {
    for (auto& entry: entries) {
      if (entry->getName() != n) {
        filtered.add(kj::mv(entry));
      }
    }
  } else {
    for (auto& entry: entries) {
      if (entry->getEntryType() != "mark") {
        filtered.add(kj::mv(entry));
      }
    }
  }

  entries = filtered.releaseAsArray();
}

void Performance::clearMeasures(jsg::Optional<kj::String> name) {
  kj::Vector<jsg::Ref<PerformanceEntry>> filtered;

  KJ_IF_SOME(n, name) {
    for (auto& entry: entries) {
      if (entry->getName() != n) {
        filtered.add(kj::mv(entry));
      }
    }
  } else {
    for (auto& entry: entries) {
      if (entry->getEntryType() != "measure") {
        filtered.add(kj::mv(entry));
      }
    }
  }

  entries = filtered.releaseAsArray();
}

void Performance::clearResourceTimings() {
  kj::Vector<jsg::Ref<PerformanceEntry>> filtered;

  // Remove entries where entryType is "resource" or "navigation"
  for (auto& entry: entries) {
    auto entryType = entry->getEntryType();
    if (entryType != "resource"_kj && entryType != "navigation"_kj) {
      filtered.add(kj::mv(entry));
    }
  }

  entries = filtered.releaseAsArray();
}

kj::ArrayPtr<jsg::Ref<PerformanceEntry>> Performance::getEntries() {
  return entries;
}

kj::Array<jsg::Ref<PerformanceEntry>> Performance::getEntriesByName(
    kj::String name, jsg::Optional<kj::String> type) {
  kj::Vector<jsg::Ref<PerformanceEntry>> filtered;

  for (auto& entry: entries) {
    if (entry->getName() == name) {
      KJ_IF_SOME(t, type) {
        if (entry->getEntryType() == t) {
          filtered.add(entry.addRef());
        }
      } else {
        filtered.add(entry.addRef());
      }
    }
  }

  return filtered.releaseAsArray();
}

kj::Array<jsg::Ref<PerformanceEntry>> Performance::getEntriesByType(kj::String type) {
  kj::Vector<jsg::Ref<PerformanceEntry>> filtered;

  for (auto& entry: entries) {
    if (entry->getEntryType() == type) {
      filtered.add(entry.addRef());
    }
  }

  return filtered.releaseAsArray();
}

kj::ArrayPtr<jsg::Ref<PerformanceEntry>> PerformanceObserverEntryList::getEntries() {
  return {};
}

kj::ArrayPtr<jsg::Ref<PerformanceEntry>> PerformanceObserverEntryList::getEntriesByType(
    kj::String type) {
  return {};
}

kj::ArrayPtr<jsg::Ref<PerformanceEntry>> PerformanceObserverEntryList::getEntriesByName(
    kj::String name, jsg::Optional<kj::String> type) {
  return {};
}

jsg::Ref<PerformanceMark> Performance::mark(
    jsg::Lock& js, kj::String name, jsg::Optional<PerformanceMark::Options> options) {
  // TODO(someday): Include `name` in the perf event name?
  isolateLimitEnforcer.markPerfEvent("performance_mark"_kjc);
  auto mark = PerformanceMark::constructor(js, kj::mv(name), kj::mv(options));
  entries.add(mark.addRef());
  return mark;
}

kj::Maybe<double> Performance::findMarkTime(kj::StringPtr name) {
  for (auto& entry: entries) {
    if (entry->getName() == name && entry->getEntryType() == "mark"_kj) {
      return entry->getStartTime();
    }
  }
  return kj::none;
}

double Performance::convertMarkToTimestamp(kj::StringPtr mark) {
  for (auto name: PERFORMANCE_TIMING_NAMES) {
    JSG_REQUIRE(mark != name, TypeError, "Cannot convert \"", mark,
        "\" to a timestamp: PerformanceTiming attributes exist only in a Window.");
  }
  KJ_IF_SOME(time, findMarkTime(mark)) {
    return time;
  }
  JSG_FAIL_REQUIRE(DOMSyntaxError, "The mark \"", mark, "\" does not exist.");
}

jsg::Ref<PerformanceMeasure> Performance::measure(jsg::Lock& js,
    kj::String measureName,
    jsg::Optional<kj::OneOf<PerformanceMeasure::Options, kj::String>> measureOptionsOrStartMark,
    jsg::Optional<kj::String> maybeEndMark) {
  isolateLimitEnforcer.markPerfEvent("performance_measure"_kjc);
  kj::Maybe<PerformanceMeasure::Options&> maybeOptions;
  kj::Maybe<kj::StringPtr> maybeStartMark;
  KJ_IF_SOME(startOrOptions, measureOptionsOrStartMark) {
    KJ_SWITCH_ONEOF(startOrOptions) {
      KJ_CASE_ONEOF(startMark, kj::String) {
        maybeStartMark = startMark;
      }
      KJ_CASE_ONEOF(options, PerformanceMeasure::Options) {
        maybeOptions = options;
      }
    }
  }

  kj::Maybe<double> start;
  kj::Maybe<double> end;
  kj::Maybe<double> duration;
  KJ_IF_SOME(options, maybeOptions) {
    bool hasStart = options.start != kj::none;
    bool hasEnd = options.end != kj::none;
    bool hasDuration = options.duration != kj::none;
    if (hasStart || hasEnd || hasDuration || options.detail != kj::none) {
      JSG_REQUIRE(maybeEndMark == kj::none, TypeError,
          "measure() cannot take both an options object and an end mark.");
      JSG_REQUIRE(hasStart || hasEnd, TypeError, "The measure options must include start or end.");
      JSG_REQUIRE(!(hasStart && hasEnd && hasDuration), TypeError,
          "The measure options cannot include start, end and duration together.");
    }
    start = options.start.map([](double t) { return requireTimestamp(t, "start"_kj); });
    end = options.end.map([](double t) { return requireTimestamp(t, "end"_kj); });
    duration = options.duration.map([](double t) { return requireTimestamp(t, "duration"_kj); });
  }

  double endTime = [&]() {
    KJ_IF_SOME(endMark, maybeEndMark) {
      return convertMarkToTimestamp(endMark);
    }
    KJ_IF_SOME(e, end) {
      return e;
    }
    KJ_IF_SOME(s, start) {
      KJ_IF_SOME(d, duration) {
        return s + d;
      }
    }
    return dateNow();
  }();

  double startTime = [&]() {
    KJ_IF_SOME(s, start) {
      return s;
    }
    KJ_IF_SOME(d, duration) {
      KJ_IF_SOME(e, end) {
        return e - d;
      }
    }
    KJ_IF_SOME(startMark, maybeStartMark) {
      return convertMarkToTimestamp(startMark);
    }
    return 0.0;
  }();

  jsg::Optional<jsg::JsRef<jsg::JsValue>> detail;
  KJ_IF_SOME(options, maybeOptions) {
    detail = entryDetail(js, kj::mv(options.detail));
  }
  double measureDuration = endTime >= startTime ? endTime - startTime : 0;
  auto measure =
      js.alloc<PerformanceMeasure>(kj::mv(measureName), kj::mv(detail), startTime, measureDuration);
  entries.add(measure.addRef());
  return measure;
}

void Performance::setResourceTimingBufferSize(uint32_t size) {
  // No-op stub for compatibility. Resource timing is not applicable in the Workers context,
  // but we avoid throwing so that isomorphic code calling this defensively does not break.
}

jsg::JsObject Performance::toJSON(jsg::Lock& js) {
  auto obj = js.objNoProto();
  obj.set(js, "timeOrigin"_kj, js.num(getTimeOrigin()));
  return kj::mv(obj);
}

jsg::Ref<PerformanceObserver> PerformanceObserver::constructor(jsg::Lock& js, Callback callback) {
  return js.alloc<PerformanceObserver>(js, callback);
}

void PerformanceObserver::disconnect() {
  // Leaving it as a no-op for now.
}

void PerformanceObserver::observe(jsg::Optional<ObserveOptions> options) {
  // Leaving it as a no-op for now.
}

kj::Array<jsg::Ref<PerformanceEntry>> PerformanceObserver::takeRecords() {
  return {};
}
kj::ArrayPtr<const kj::StringPtr> PerformanceObserver::getSupportedEntryTypes() {
  return supportedEntryTypes.asPtr();
}

Performance::EventLoopUtilization Performance::eventLoopUtilization() {
  // Return stub values - actual event loop utilization metrics are not available in workerd.
  // This provides compatibility with code that expects Node.js-style performance APIs.
  return EventLoopUtilization{
    .idle = 0,
    .active = 0,
    .utilization = 0,
  };
}

jsg::Ref<PerformanceNodeTiming> Performance::getNodeTiming(jsg::Lock& js) {
  return js.alloc<PerformanceNodeTiming>();
}

void Performance::markResourceTiming() {
  // No-op stub - resource timing is not applicable in the Workers context.
  // This provides compatibility with code that expects this API to exist.
}

jsg::Function<void()> Performance::timerify(jsg::Lock& js, jsg::Function<void()> fn) {
  // We currently don't support timerify, so we just return the function as is.
  return kj::mv(fn);
}

jsg::Optional<uint32_t> EventCounts::get(kj::String eventType) {
  KJ_IF_SOME(count, eventCounts.find(eventType)) {
    return count;
  }
  return kj::none;
}

bool EventCounts::has(kj::String eventType) {
  return eventCounts.find(eventType) != kj::none;
}

uint32_t EventCounts::getSize() {
  return eventCounts.size();
}

jsg::Ref<EventCounts::EntryIterator> EventCounts::entries(jsg::Lock& js) {
  return jsg::alloc<EntryIterator>(IteratorState(JSG_THIS));
}

kj::Maybe<EventCounts::EntryIteratorType> EventCounts::entryIteratorNext(
    jsg::Lock& js, IteratorState& state) {
  if (state.index >= state.entries.size()) {
    return kj::none;
  }
  auto& entry = state.entries[state.index++];
  // Return [key, value] as an array
  return kj::arr(kj::str(kj::get<0>(entry)), kj::str(kj::get<1>(entry)));
}

jsg::Ref<EventCounts::KeyIterator> EventCounts::keys(jsg::Lock& js) {
  return jsg::alloc<KeyIterator>(IteratorState(JSG_THIS));
}

kj::Maybe<EventCounts::KeyIteratorType> EventCounts::keyIteratorNext(
    jsg::Lock& js, IteratorState& state) {
  if (state.index >= state.entries.size()) {
    return kj::none;
  }
  auto& entry = state.entries[state.index++];
  return kj::str(kj::get<0>(entry));
}

jsg::Ref<EventCounts::ValueIterator> EventCounts::values(jsg::Lock& js) {
  return jsg::alloc<ValueIterator>(IteratorState(JSG_THIS));
}

kj::Maybe<EventCounts::ValueIteratorType> EventCounts::valueIteratorNext(
    jsg::Lock& js, IteratorState& state) {
  if (state.index >= state.entries.size()) {
    return kj::none;
  }
  auto& entry = state.entries[state.index++];
  return kj::get<1>(entry);
}

void EventCounts::forEach(jsg::Lock& js,
    jsg::Function<void(uint32_t, kj::String, jsg::Ref<EventCounts>)> callback,
    jsg::Optional<jsg::JsValue> thisArg) {
  // Since we don't track events, this is effectively a no-op
  for (auto& entry: eventCounts) {
    callback(js, entry.value, kj::str(entry.key), JSG_THIS);
  }
}

jsg::Ref<EventCounts> Performance::getEventCounts(jsg::Lock& js) {
  // Return a new EventCounts instance (currently empty as we don't track events)
  return js.alloc<EventCounts>();
}

}  // namespace workerd::api
