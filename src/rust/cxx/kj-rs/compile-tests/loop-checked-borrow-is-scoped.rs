// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A borrow of the value lasts only for the closure that checked its event loop, so it cannot be
// held across an `.await` and used after the loop has moved to another OS thread.
pub fn t(value: &kj_rs::LoopChecked<u32>) -> Result<&u32, cxx::KjException> {
    value.with(|v| v) //~ ERROR lifetime may not live long enough
}
