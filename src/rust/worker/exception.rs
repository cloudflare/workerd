// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// NOTE: Constants in this file must match `workerd/util/exception.h`

/// If an exception is thrown for exceeding CPU time limits, it will contain this detail.
pub const CPU_LIMIT_DETAIL_ID: u64 = 0xfdcb_787b_a424_0576;

/// If an exception is thrown for exceeding memory limits, it will contain this detail.
pub const MEMORY_LIMIT_DETAIL_ID: u64 = 0xbaf7_6dd7_ce5b_d8cf;

/// If an exception is thrown for exceeding wall time limits, it will contain this detail.
pub const WALL_TIME_LIMIT_DETAIL_ID: u64 = 0x6e8f_2b4a_1c9d_3e5b;

/// If an exception is thrown for worker killed before start, it will contain this detail.
pub const SCRIPT_KILLED_DETAIL_ID: u64 = 0xf893_5d57_9c20_da70;

/// An exception propagated after `IncomingRequest::delivered()` contains this detail, which is
/// empty: C++ `WORKER_REQUEST_DELIVERED_DETAIL_ID` (`workerd/io/worker-interface.h`).
pub const WORKER_REQUEST_DELIVERED_DETAIL_ID: u64 = 0x9d3c_7f2e_6b1a_8450;

/// Marks `exception` as propagated after `IncomingRequest::delivered()`.
///
/// Adds the detail that does so unless `exception` has it, as C++ `markExceptionAsDelivered()`
/// (`workerd/io/worker-interface.h`) does: any path that delivers a request adds it before it
/// propagates an exception. The exception is changed in place, so it keeps everything else it
/// carries, such as its context and stack trace.
#[must_use]
pub fn mark_as_delivered(mut exception: cxx::KjException) -> cxx::KjException {
    if exception
        .detail(WORKER_REQUEST_DELIVERED_DETAIL_ID)
        .is_none()
    {
        exception.set_detail(WORKER_REQUEST_DELIVERED_DETAIL_ID, &[]);
    }
    exception
}

#[cfg(test)]
#[path = "exception-test.rs"]
mod tests;
