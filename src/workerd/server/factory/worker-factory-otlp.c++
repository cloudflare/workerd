// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"

namespace workerd::server {

namespace {

// Hands a worker's export requests to the server's exporter (server/otlp_export.rs), which
// queues and posts them.
class RustOtlpSpanExporter final: public OtlpSpanExporter {
 public:
  explicit RustOtlpSpanExporter(::rust::Box<OtlpExportHandle> handle): handle(kj::mv(handle)) {}

  void exportSpans(kj::Array<const kj::byte> request, uint spanCount) override {
    otlp_export(*handle, OtlpSignal::TRACES,
        ::rust::Slice<const kj::byte>(request.begin(), request.size()), spanCount);
  }

  void exportLogs(kj::Array<const kj::byte> request, uint recordCount) override {
    otlp_export(*handle, OtlpSignal::LOGS,
        ::rust::Slice<const kj::byte>(request.begin(), request.size()), recordCount);
  }

 private:
  ::rust::Box<OtlpExportHandle> handle;
};

}  // namespace

void worker_set_otlp_exporter(const CompiledWorker& worker,
    ::rust::Box<OtlpExportHandle> exporter,
    const OtlpExportSettings& settings) {
  auto& impl = worker.getImpl();
  impl.otlpExporter = kj::rc<RustOtlpSpanExporter>(kj::mv(exporter));
  impl.otlpExportsLogs = settings.export_logs;
  impl.otlpSampleRatio = settings.sample_ratio;
  impl.otlpInstanceId =
      kj::str(kj::ArrayPtr<const char>(settings.instance_id.data(), settings.instance_id.size()));
}

}  // namespace workerd::server
