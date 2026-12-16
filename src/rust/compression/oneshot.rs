// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The driver behind node:zlib's one-shot functions (`deflateSync()`, `brotliCompress()`, ...):
//! runs a context over the whole input, growing the output up to `maxOutputLength`.

use crate::node::CompressionError;
use crate::node::Context;

/// The output grows by this much at a time.
pub const ZLIB_PERFORMANT_CHUNK_SIZE: usize = 40 * 1024;

/// Why a one-shot call failed.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum OneShotError {
    /// The library failed, as the context reports it.
    Compression(CompressionError),
    /// The output would be larger than `maxOutputLength`, which is given.
    TooLarge(usize),
    /// The context refused to work: see `Context::work()`.
    Refused(&'static str),
    /// The allocator refused memory for the output.
    OutOfMemory,
}

/// Runs `ctx` over `input`, with the flush mode the caller set.
///
/// The output buffer starts at one chunk and grows by doubling, as Node.js' does, never past
/// `max_output`. Its space is left uninitialized, as C++'s is: the context writes it.
///
/// # Errors
///
/// The context's error, `TooLarge` if the output does not fit in `max_output` bytes, or
/// `OutOfMemory` if the output buffer cannot grow.
#[expect(
    unsafe_code,
    reason = "keeps the output the context wrote into the spare capacity"
)]
pub fn process<C: Context>(
    ctx: &mut C,
    mut input: &[u8],
    max_output: usize,
) -> Result<Vec<u8>, OneShotError> {
    let chunk = ZLIB_PERFORMANT_CHUNK_SIZE.min(max_output);
    // The space offered to the context: `buffer.len()` bytes of it are output. The first pass
    // grows it to one chunk.
    let mut capacity = 0;
    let mut buffer = Vec::new();
    loop {
        // Room for up to another chunk, but never past the maximum: the output still to come
        // may fit in less.
        let size = buffer.len();
        let wanted = (size + chunk).min(max_output);
        if wanted > capacity {
            let doubled = if capacity == 0 { 4 } else { capacity * 2 };
            capacity = max_output.min(wanted.max(doubled));
            buffer
                .try_reserve_exact(capacity - size)
                .map_err(|_| OneShotError::OutOfMemory)?;
        }

        let offered = capacity - size;
        ctx.work(input, (&mut buffer.spare_capacity_mut()[..offered]).into())
            .map_err(OneShotError::Refused)?;
        if let Some(error) = ctx.error() {
            return Err(OneShotError::Compression(error));
        }
        let avail_out = ctx.avail_out();
        // SAFETY: by Context's contract, work() initialized the first `offered - avail_out`
        // bytes of the space it was given.
        unsafe { buffer.set_len(size + offered - avail_out) };
        input = &input[input.len() - ctx.avail_in()..];

        if avail_out == 0 && buffer.len() >= max_output {
            // The output filled maxOutputLength. If the stream is done, it fits exactly;
            // otherwise the output is larger.
            if !ctx.is_stream_end() {
                return Err(OneShotError::TooLarge(max_output));
            }
            break;
        }
        if avail_out != 0 {
            break;
        }
    }
    Ok(buffer)
}

#[cfg(test)]
#[path = "oneshot-test.rs"]
mod tests;
