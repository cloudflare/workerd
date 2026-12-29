// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <kj/string.h>

namespace workerd::api {

// Marks a runtime disposer that can be dropped when forwarding a result through JS RPC.
// It either does nothing or only disposes JS RPC stubs that serialization transfers.
inline constexpr auto STUBS_ONLY_RESULT_DISPOSER_KEY =
    "cloudflare:rpc:stubs-only-result-disposer"_kjc;

}  // namespace workerd::api
