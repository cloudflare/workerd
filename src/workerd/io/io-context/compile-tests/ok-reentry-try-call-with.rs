// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A JS RPC call that tells a call that couldn't start from one that failed once started, as C++
// `JsRpcTargetBase::call()` annotates only the exceptions of the call's promise.
use io_context::ReentryCallback;

/// How a call failed.
pub enum Failure {
    /// The call couldn't start; returned as it is.
    NotStarted(String),
    /// The call failed once started; annotated.
    Failed(String),
}

pub async fn call(callback: &ReentryCallback<u32, u32>, arg: u32) -> Result<u32, Failure> {
    let call = callback
        .try_call_with(arg)
        .map_err(|exception| Failure::NotStarted(exception.to_string()))?;
    call.await
        .map_err(|exception| Failure::Failed(format!("remote.{exception}")))
}
