// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/tracer.h>

namespace workerd {

class NullSpanSubmitter final: public SpanSubmitter {
 public:
  explicit NullSpanSubmitter(tracing::SpanId spanId = tracing::SpanId(1)): spanId(spanId) {}

  bool submitSpanOpen(tracing::SpanId, tracing::SpanId, kj::ConstString, kj::Date) override {
    return true;
  }
  void submitSpanClose(tracing::SpanId, kj::Date, kj::Date, Span::TagMap&&) override {}
  void submitSpanUpdate(tracing::SpanId, tracing::SpanUpdate&&) override {}
  void submitSpanException(tracing::SpanId,
      kj::Date,
      kj::Maybe<tracing::Exception::Code>,
      kj::String,
      kj::String,
      kj::Maybe<kj::String>) override {}
  tracing::SpanId makeSpanId() override {
    return spanId;
  }

 private:
  tracing::SpanId spanId;
};

}  // namespace workerd
