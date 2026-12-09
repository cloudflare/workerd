// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ffi.h"

#include <workerd/rust/kj/http.rs.h>

#include <kj/compat/http.h>

static_assert(sizeof(kj::rust::HttpConnectSettings) == 16, "HttpConnectSettings size mismatch");
static_assert(alignof(kj::rust::HttpConnectSettings) == alignof(uint64_t),
    "HttpConnectSettings alignment mismatch");

using namespace kj_rs;

namespace kj::rust {

// This stays out-of-line because HttpConnectSettings is defined in the generated cxx bridge
// header, and ffi.h cannot include that header without creating an include cycle.
kj::Promise<void> connect(HttpService& service,
    ::rust::Slice<const kj::byte> host,
    const HttpHeaders& headers,
    AsyncIoStream& connection,
    ConnectResponse& response,
    HttpConnectSettings settings) {
  // The service may refer to the host until its promise resolves, so the copy lives in the
  // coroutine frame.
  auto strHost = kj::str(host.as<Kj>().asChars());
  co_await service.connect(strHost, headers, connection, response,
      {
        .useTls = settings.use_tls,
        .tlsStarter = settings.tls_starter,
      });
}

}  // namespace kj::rust
