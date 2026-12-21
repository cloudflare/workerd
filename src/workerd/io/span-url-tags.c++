// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "span-url-tags.h"

#include <workerd/jsg/url.h>

namespace workerd {

namespace {

template <typename Span>
void setUrlTagsImpl(Span& span, kj::StringPtr url) {
  span.setTag("url.full"_kjc, url);
  // An unobserved span keeps no tags, so the URL is not worth parsing for it.
  if (!span.isObserved()) return;
  KJ_IF_SOME(parsed, jsg::Url::tryParse(url)) {
    // The protocol ends in a colon, and a query starts with a question mark.
    auto protocol = parsed.getProtocol();
    span.setTag("url.scheme"_kjc, kj::str(protocol.first(protocol.size() - 1)));
    span.setTag("server.address"_kjc, kj::str(parsed.getHostname()));
    auto port = parsed.getComponents().port;
    if (port != jsg::Url::Components::OMITTED) {
      span.setTag("server.port"_kjc, static_cast<int64_t>(port));
    }
    span.setTag("url.path"_kjc, kj::str(parsed.getPathname()));
    auto search = parsed.getSearch();
    if (search.size() > 1) {
      span.setTag("url.query"_kjc, kj::str(search.slice(1)));
    }
  }
}

}  // namespace

void setUrlTags(SpanBuilder& span, kj::StringPtr url) {
  setUrlTagsImpl(span, url);
}

void setUrlTags(TraceContext& span, kj::StringPtr url) {
  setUrlTagsImpl(span, url);
}

}  // namespace workerd
