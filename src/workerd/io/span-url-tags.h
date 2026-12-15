// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/trace.h>

namespace workerd {

// Sets `url.full` on a span the runtime makes for an HTTP request, and with it the parts of the
// URL that OpenTelemetry's HTTP conventions also report on their own: `url.scheme`,
// `server.address`, `server.port` when the URL names a port other than its scheme's default,
// `url.path`, and `url.query` when the URL has a query. A URL that is not absolute, such as the
// relative URL of a legacy Durable Object request, sets `url.full` only.
//
// The span's creator sets the parts because nothing downstream can: an exporter that derived them
// from `url.full` would also add them to the spans of user code, which chooses its own attributes.
void setUrlTags(SpanBuilder& span, kj::StringPtr url);
void setUrlTags(TraceContext& span, kj::StringPtr url);

}  // namespace workerd
