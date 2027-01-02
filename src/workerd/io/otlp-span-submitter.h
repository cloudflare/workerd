// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Export of user spans, and optionally of an invocation's logs, to an OTLP/HTTP collector,
// independent of any worker tracer. startExportedUserSpan() opens the span whose descendants are
// exported together, and startExportedInvocationSpan() an invocation's (see
// BaseTracer::setStartInvocationSpanFunc()). OtlpSpanSubmitter is the SpanSubmitter that turns
// those spans into encoded ExportTraceServiceRequests, and the logs into
// ExportLogsServiceRequests; how they map onto OTLP and how they are batched is decided in Rust
// (src/rust/otlp). An OtlpSpanExporter says where the requests go.

#include <workerd/io/script-version.capnp.h>
#include <workerd/io/tracer.h>
#include <workerd/rust/otlp/bridge.rs.h>
#include <workerd/util/strong-bool.h>

namespace workerd {

// Whether the query is cut from `url.full` and `url.query` left out.
WD_STRONG_BOOL(RedactQueryString);
// Whether an invocation's logs are exported along with its spans.
WD_STRONG_BOOL(ExportLogs);
// Whether an invocation whose logs are exported also gets a record of its own.
WD_STRONG_BOOL(ExportInvocationLog);

// Where an OtlpSpanSubmitter's spans go, and which spans it takes. Submitters share ownership
// through kj::Rc because they may outlive the tracer.
class OtlpSpanExporter {
 public:
  virtual ~OtlpSpanExporter() noexcept(false) = default;

  // `request` is an encoded ExportTraceServiceRequest holding `spanCount` spans. Failures are the
  // exporter's to handle: this is called while spans close, including from the submitter's
  // destructor.
  virtual void exportSpans(kj::Array<const kj::byte> request, uint spanCount) = 0;

  // `request` is an encoded ExportLogsServiceRequest holding `recordCount` log records, for a
  // collector's `/v1/logs`. Only called for a submitter with ExportLogs::YES.
  virtual void exportLogs(kj::Array<const kj::byte> request, uint recordCount) {}

  // Spans the submitter refused because too many were open, or the id was already open.
  virtual void spansDropped(uint count) {}

  // Whether a span opened by the runtime, or by user code, is exported under this name. Neither
  // is asked about the invocation's root span, which is always exported.
  virtual bool exportsRuntimeSpan(const kj::ConstString& operationName) {
    return true;
  }
  virtual bool exportsUserSpan(const kj::ConstString& operationName) {
    return true;
  }
};

// What exported spans belong to: `service.name`, followed in the OTLP resource by the rest under
// the names the streaming tail worker's OTel conversion gives them. The entrypoint and Durable
// Object id are also set on every span.
struct OtlpServiceInfo {
  kj::StringPtr serviceName;
  kj::Maybe<kj::StringPtr> scriptName;
  kj::Maybe<ScriptVersion::Reader> scriptVersion;
  kj::Maybe<kj::StringPtr> dispatchNamespace;
  kj::ArrayPtr<const kj::String> scriptTags = nullptr;
  kj::Maybe<kj::StringPtr> entrypoint;
  kj::Maybe<kj::StringPtr> durableObjectId;
  kj::Maybe<const tracing::TracePreview&> preview;
  kj::Maybe<kj::StringPtr> colo;
  kj::Maybe<kj::StringPtr> region;
  // `service.instance.id`: in a workerd cluster, the node's id.
  kj::Maybe<kj::StringPtr> instanceId;
};

// The OTLP resource attributes that follow `service.name`, and the tags set on every span.
kj::Array<Span::Tag> makeOtlpResource(const OtlpServiceInfo& service);
kj::Array<Span::Tag> makeOtlpIdentityTags(const OtlpServiceInfo& service);

// The user tracing submitter that exports one span tree through an OtlpSpanExporter. It serves
// the whole tree, because UserSpanObserver::newChild() shares the submitter. A span is held from
// its open to its close; closed spans are batched and exported when the root span closes or the
// batch grows large. Spans that close after the root (waitUntil, Durable Object handoff) are
// exported as they close, because the submitter's destruction, which exports whatever is left,
// may wait for a garbage collection. It holds no tracer or request state, so stale SpanParents
// held in async context storage are safe.
//
// A span carries the links added while it was open. At close it gets the default tags and
// `cloudflare.invocation.sequence.number`, counted in open order so the root is 1. Its other
// attributes are the tags it was given, with the query redacted if RedactQueryString says so,
// whether the runtime or user code made the span. `fetch` spans to a binding's internal host are
// not exported. Spans still open when the submitter is destroyed are closed then and flagged with
// `cloudflare.warning.type` of `span_not_ended`.
//
// With ExportLogs::YES it also takes the invocation's logs and exceptions as log records carrying
// the same resource and default tags, and the log tags, to which setLogTags() adds. They are
// batched like spans, go out when the root span closes, and one at a time after that. With
// ExportInvocationLog::YES as well, the root span's close adds a `cloudflare.invocation` record
// made from the root (see LogBuffer::add_invocation() in src/rust/otlp/logs.rs), the counterpart
// of the streaming tail's invocation log.
//
// With ExportSpans::NO only the root span is recorded, and no span is exported: it serves the
// logs of an invocation whose trace is not sampled, which still go out when it closes and still
// get their invocation record.
class OtlpSpanSubmitter final: public SpanSubmitter, public InvocationLogSubmitter {
 public:
  struct Options {
    // The OTLP resource: `service.name` followed by `resource`.
    kj::StringPtr serviceName;
    kj::ArrayPtr<const Span::Tag> resource = nullptr;
    // Applied to every span at close without overriding the span's own tags.
    kj::ArrayPtr<const Span::Tag> defaultTags = nullptr;
    // Applied to every log record, the invocation record included, as the default tags are, after
    // them. For what describes the logs but not every span, such as the rate they were sampled at.
    kj::ArrayPtr<const Span::Tag> logTags = nullptr;
    RedactQueryString redactQueryString = RedactQueryString::NO;
    // In predictable mode span ids count up from 1 with this as their top byte, so that tests can
    // tell apart the spans of submitters that share a trace.
    uint8_t predictableSpanSpace = 0;
    ExportLogs exportLogs = ExportLogs::NO;
    ExportSpans exportSpans = ExportSpans::YES;
    ExportInvocationLog exportInvocationLog = ExportInvocationLog::NO;
  };

  // `context`'s trace id and flags are shared by every span. The root span is `rootSpanId`, or
  // takes the first span id if that is null; see getRootSpanId(). `options` is only read during
  // construction.
  OtlpSpanSubmitter(kj::EntropySource& entropySource,
      kj::Rc<OtlpSpanExporter> exporter,
      const tracing::SpanContext& context,
      Options options,
      tracing::SpanId rootSpanId = tracing::SpanId::nullId);
  ~OtlpSpanSubmitter() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(OtlpSpanSubmitter);

  kj::Date getTime() override;

  bool submitSpanOpen(tracing::SpanId spanId,
      tracing::SpanId parentSpanId,
      kj::ConstString operationName,
      kj::Date startTime) override;
  bool submitUserSpanOpen(tracing::SpanId spanId,
      tracing::SpanId parentSpanId,
      kj::ConstString operationName,
      kj::Date startTime) override;
  // `startTime` is unused: the span keeps the one it was opened with.
  void submitSpanClose(
      tracing::SpanId spanId, kj::Date startTime, kj::Date endTime, Span::TagMap&& tags) override;
  void submitSpanUpdate(tracing::SpanId spanId, tracing::SpanUpdate&& update) override;
  // Links accumulate on the span, in order and duplicates included, until it closes.
  void submitSpanLinks(tracing::SpanId spanId, tracing::SpanLinks links) override;
  void submitSpanException(tracing::SpanId spanId,
      kj::Date timestamp,
      kj::Maybe<tracing::Exception::Code> code,
      kj::String name,
      kj::String message,
      kj::Maybe<kj::String> stack) override;

  void submitLog(tracing::SpanId spanId,
      kj::Date timestamp,
      LogLevel level,
      kj::ArrayPtr<const char> message,
      tracing::LogTruncated truncated,
      const tracing::LogErrorInfo& errorInfo) override;
  void submitException(tracing::SpanId spanId,
      kj::Date timestamp,
      kj::StringPtr name,
      kj::StringPtr message,
      kj::Maybe<kj::StringPtr> stack) override;
  // Added to Options::logTags. The query is redacted from a URL among them as from a span's, and
  // a long string is then cut (see MAX_DEFAULT_STRING_BYTES in src/rust/otlp/logs.rs).
  void setLogTags(kj::ArrayPtr<const Span::Tag> tags) override;

  tracing::SpanId makeSpanId() override;
  tracing::SpanId getRootSpanId() const {
    return rootSpanId;
  }

 private:
  bool open(tracing::SpanId spanId,
      tracing::SpanId parentSpanId,
      kj::StringPtr operationName,
      kj::Date startTime);
  void exportBatch(rust::otlp::Batch batch);
  void exportLogs(rust::otlp::LogBatch batch);
  // Adds the invocation record, if it is due, and hands out the logs.
  void flushLogs();

  kj::EntropySource& entropySource;
  uint64_t predictableSpanId;
  kj::Rc<OtlpSpanExporter> exporter;
  tracing::SpanId rootSpanId;
  ExportSpans exportSpans;
  ::rust::Box<rust::otlp::SpanBuffer> buffer;
  // Null without ExportLogs::YES.
  kj::Maybe<::rust::Box<rust::otlp::LogBuffer>> logs;
};

// Opens a span named `operationName` whose spans, its own and its descendants', are exported
// through `exporter` by an OtlpSpanSubmitter with `options`. It continues `context`'s trace with
// its sampling decision, under `context`'s span if it has one. `spanId` is the span's own when it
// already has one, as an invocation's does (see BaseTracer::setStartInvocationSpanFunc()).
// `entropySource` must outlive every one of those spans.
SpanBuilder startExportedUserSpan(kj::EntropySource& entropySource,
    kj::Rc<OtlpSpanExporter> exporter,
    const tracing::SpanContext& context,
    const OtlpSpanSubmitter::Options& options,
    kj::ConstString operationName,
    tracing::SpanId spanId = tracing::SpanId::nullId);

// Opens the span of an invocation whose ids are `context`'s trace and `spanId`, as
// startExportedUserSpan() does, for BaseTracer::setStartInvocationSpanFunc(). With
// ExportLogs::YES in `options`, the same submitter takes the invocation's logs.
StartedInvocationSpan startExportedInvocationSpan(kj::EntropySource& entropySource,
    kj::Rc<OtlpSpanExporter> exporter,
    const tracing::SpanContext& context,
    const OtlpSpanSubmitter::Options& options,
    tracing::SpanId spanId);

}  // namespace workerd
