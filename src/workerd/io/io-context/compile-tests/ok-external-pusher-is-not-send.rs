// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The C++ ExternalPusherImpl's refcount is not atomic, so a reference to it can't leave the
// IoContext's event loop: it is neither `Send` nor `Sync`.
//
// This asserts the missing impls rather than failing to compile where it crosses threads, as
// io-channels does for its channels: rustc reports one error for each field of `KjRc` that is not
// `Send`, and a snippet's annotations must not depend on how many errors rustc reports.
use io_context::ExternalPusher;
use static_assertions::assert_not_impl_any;

assert_not_impl_any!(ExternalPusher: Send, Sync);
