// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The server's end-to-end tests, each a server on a config driven from the test, as
//! `server-test.c++`'s are; new server tests go here. The harness is `harness.rs`, its C++ is
//! `server-test-support.{h,c++}`.

#[path = "server-test/harness.rs"]
mod harness;
#[path = "server-test/http.rs"]
mod http;
#[path = "server-test/http-options.rs"]
mod http_options;
#[path = "server-test/tail.rs"]
mod tail;

wd_test_main::main!(setup = harness::start_process; harness::tests, http, http_options, tail);
