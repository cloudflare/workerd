// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-otlp.h"

#include <workerd/server/server/bridge.rs.h>

namespace workerd::server {

RustOtlpSpanExporter::RustOtlpSpanExporter(
    ::rust::Box<OtlpExportHandle> handle, const OtlpExportSettings& settings)
    : handle(kj::mv(handle)),
      exportsLogs_(settings.export_logs),
      sampleRatio(settings.sample_ratio),
      instanceId(kj::str(
          kj::ArrayPtr<const char>(settings.instance_id.data(), settings.instance_id.size()))) {}

RustOtlpSpanExporter::~RustOtlpSpanExporter() noexcept(false) = default;

void RustOtlpSpanExporter::exportSpans(kj::Array<const kj::byte> request, uint spanCount) {
  otlp_export(*handle, OtlpSignal::TRACES,
      ::rust::Slice<const kj::byte>(request.begin(), request.size()), spanCount);
}

void RustOtlpSpanExporter::exportLogs(kj::Array<const kj::byte> request, uint recordCount) {
  otlp_export(*handle, OtlpSignal::LOGS,
      ::rust::Slice<const kj::byte>(request.begin(), request.size()), recordCount);
}

kj::Maybe<kj::StringPtr> RustOtlpSpanExporter::getInstanceId() const {
  if (instanceId == nullptr) return kj::none;
  return instanceId.asPtr();
}

kj::Rc<RustOtlpSpanExporter> new_rust_otlp_span_exporter(
    ::rust::Box<OtlpExportHandle> handle, const OtlpExportSettings& settings) {
  return kj::rc<RustOtlpSpanExporter>(kj::mv(handle), settings);
}

}  // namespace workerd::server
