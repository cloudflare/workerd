// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "span-url-tags.h"

#include <workerd/io/span-test-util.h>

#include <kj/test.h>

namespace workerd {
namespace {

// The tags setUrlTags() gives a span for `url`, one per line in the order they are exported in.
kj::String urlTags(kj::StringPtr url) {
  auto observer = kj::rc<RecordingObserver>();
  auto& recorded = *observer;
  {
    SpanBuilder span(observer.addRef(), "fetch"_kjc);
    setUrlTags(span, url);
  }
  auto lines = KJ_MAP(tag, recorded.tags) { return describeTag(tag.key, tag.value); };
  return kj::strArray(lines, "\n");
}

KJ_TEST("setUrlTags splits an absolute URL into its parts") {
  // The credentials and the fragment stay in url.full and are in no part.
  KJ_EXPECT(urlTags("https://user:pass@example.com:8443/a/b?x=1&y#frag"_kj) ==
      R"(url.full = "https://user:pass@example.com:8443/a/b?x=1&y#frag"
url.scheme = "https"
server.address = "example.com"
server.port = 8443
url.path = "/a/b"
url.query = "x=1&y")"_kj);

  // url.full is the URL as given; the parts are those of the parsed URL.
  KJ_EXPECT(urlTags("HTTP://EXAMPLE.com/a/../b"_kj) ==
      R"(url.full = "HTTP://EXAMPLE.com/a/../b"
url.scheme = "http"
server.address = "example.com"
url.path = "/b")"_kj);

  KJ_EXPECT(urlTags("ws://example.com:8080/socket"_kj) ==
      R"(url.full = "ws://example.com:8080/socket"
url.scheme = "ws"
server.address = "example.com"
server.port = 8080
url.path = "/socket")"_kj);
}

KJ_TEST("setUrlTags leaves out a default port and an empty query") {
  for (auto url: {"https://example.com:443/p"_kj, "https://example.com/p?"_kj}) {
    KJ_EXPECT(urlTags(url) == kj::str("url.full = \"", url, R"("
url.scheme = "https"
server.address = "example.com"
url.path = "/p")"),
        url);
  }

  // An IPv6 address keeps its brackets, and a URL without a path has the root path.
  KJ_EXPECT(urlTags("http://[::1]:80"_kj) ==
      R"(url.full = "http://[::1]:80"
url.scheme = "http"
server.address = "[::1]"
url.path = "/")"_kj);

  // Only the question mark that starts the query is not part of it.
  KJ_EXPECT(urlTags("http://example.com/??a"_kj) ==
      R"(url.full = "http://example.com/??a"
url.scheme = "http"
server.address = "example.com"
url.path = "/"
url.query = "?a")"_kj);
}

KJ_TEST("setUrlTags sets only url.full for a URL that is not absolute") {
  for (auto url: {"/relative/path?x=1"_kj, "example.com/path"_kj, "not a url"_kj, ""_kj}) {
    KJ_EXPECT(urlTags(url) == kj::str("url.full = \"", url, "\""), url);
  }
}

KJ_TEST("setUrlTags does nothing for a span that is not observed") {
  SpanBuilder span(nullptr);
  setUrlTags(span, "https://example.com/"_kj);
  KJ_EXPECT(!span.isObserved());
}

}  // namespace
}  // namespace workerd
