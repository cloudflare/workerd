// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/otlp-span-submitter.h>

#include <rust/cxx.h>

namespace workerd::server {

struct OtlpExportHandle;
struct OtlpExportSettings;

// The server's OTLP exporter (server/otlp_export.rs) as workers' span submitters see it: hands
// their export requests to the server's queues, and says how each worker's invocations are
// exported. The server builds one and passes a reference with each request of a worker whose
// invocations it exports.
//
// TODO(cleanup): Remove this adapter once WorkerTracer and OtlpSpanSubmitter move to Rust: the
// submitter can then hold the server's exporter itself.
class RustOtlpSpanExporter final: public OtlpSpanExporter {
 public:
  RustOtlpSpanExporter(::rust::Box<OtlpExportHandle> handle, const OtlpExportSettings& settings);
  ~RustOtlpSpanExporter() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(RustOtlpSpanExporter);

  void exportSpans(kj::Array<const kj::byte> request, uint spanCount) override;
  void exportLogs(kj::Array<const kj::byte> request, uint recordCount) override;

  // Whether invocations export their logs too.
  bool exportsLogs() const {
    return exportsLogs_;
  }
  // The share of traces without an upstream sampling decision that are exported.
  double getSampleRatio() const {
    return sampleRatio;
  }
  // Each span's `service.instance.id`, if any.
  kj::Maybe<kj::StringPtr> getInstanceId() const;

 private:
  ::rust::Box<OtlpExportHandle> handle;
  bool exportsLogs_;
  double sampleRatio;
  kj::String instanceId;
};

kj::Rc<RustOtlpSpanExporter> new_rust_otlp_span_exporter(
    ::rust::Box<OtlpExportHandle> handle, const OtlpExportSettings& settings);

}  // namespace workerd::server
