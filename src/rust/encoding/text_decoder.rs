// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The decoding behind the TypeScript `TextDecoder`.
//!
//! `src/per_isolate/text-decoder.ts` implements the WHATWG Encoding Standard's interface
//! (<https://encoding.spec.whatwg.org/#interface-textdecoder>) over [`TextDecoderUtil`] and
//! [`TextDecoderState`].

#![allow(
    unsafe_code,
    reason = "TextDecoderUtil reads directly from V8 buffer backing stores, calls simdutf, \
              and hands C++ its constructor through a cxx bridge"
)]

use std::cell::RefCell;
use std::mem::MaybeUninit;
use std::pin::Pin;
use std::ptr::NonNull;

use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;
use jsg_macros::jsg_static_constant;

#[cxx::bridge(namespace = "workerd::rust::encoding")]
mod ffi {
    #[namespace = "workerd::rust::jsg"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg/ffi.h");
        include!("workerd/rust/jsg/v8.rs.h");

        type Isolate = jsg::v8::ffi::Isolate;
        type MaybeLocal = jsg::v8::ffi::MaybeLocal;
    }
    unsafe extern "C++" {
        include!("workerd/rust/encoding/simdutf_shims.h");
        include!("workerd/rust/encoding/text_decoder_shims.h");

        type IcuConverter;

        // simdutf's functions and ICU converter C APIs are noexcept.
        #[nothrow]
        unsafe fn simdutf_validate_ascii(input: *const u8, length: usize) -> bool;
        #[nothrow]
        unsafe fn simdutf_validate_utf16le(input: *const u16, length: usize) -> bool;
        #[nothrow]
        fn icu_converter_open(name: &str, fatal: bool) -> UniquePtr<IcuConverter>;
        #[nothrow]
        unsafe fn icu_converter_decode_step(
            cnv: Pin<&mut IcuConverter>,
            input: &[u8],
            output: *mut u16,
            output_len: usize,
            flush: bool,
            read_out: &mut usize,
            written_out: &mut usize,
        ) -> u8;
        #[nothrow]
        fn icu_converter_reset(cnv: Pin<&mut IcuConverter>);
    }
    extern "Rust" {
        unsafe fn text_decoder_util(isolate: *mut Isolate) -> MaybeLocal;
    }
}

// SAFETY: ICU's `UConverter` owns no thread-local state and is safe to move between threads
// together with its isolate (matching C++ `IcuDecoder`).
unsafe impl Send for ffi::IcuConverter {}

/// All 39 WHATWG encodings (excluding `replacement`), mapping opaque `u32` ids handed to JS back
/// to `encoding_rs::Encoding` pointers.
const ENCODINGS: [&encoding_rs::Encoding; 39] = [
    encoding_rs::UTF_8,
    encoding_rs::UTF_16LE,
    encoding_rs::UTF_16BE,
    encoding_rs::BIG5,
    encoding_rs::EUC_JP,
    encoding_rs::EUC_KR,
    encoding_rs::GB18030,
    encoding_rs::GBK,
    encoding_rs::ISO_2022_JP,
    encoding_rs::SHIFT_JIS,
    encoding_rs::IBM866,
    encoding_rs::ISO_8859_2,
    encoding_rs::ISO_8859_3,
    encoding_rs::ISO_8859_4,
    encoding_rs::ISO_8859_5,
    encoding_rs::ISO_8859_6,
    encoding_rs::ISO_8859_7,
    encoding_rs::ISO_8859_8,
    encoding_rs::ISO_8859_8_I,
    encoding_rs::ISO_8859_10,
    encoding_rs::ISO_8859_13,
    encoding_rs::ISO_8859_14,
    encoding_rs::ISO_8859_15,
    encoding_rs::ISO_8859_16,
    encoding_rs::KOI8_R,
    encoding_rs::KOI8_U,
    encoding_rs::MACINTOSH,
    encoding_rs::WINDOWS_874,
    encoding_rs::WINDOWS_1250,
    encoding_rs::WINDOWS_1251,
    encoding_rs::WINDOWS_1252,
    encoding_rs::WINDOWS_1253,
    encoding_rs::WINDOWS_1254,
    encoding_rs::WINDOWS_1255,
    encoding_rs::WINDOWS_1256,
    encoding_rs::WINDOWS_1257,
    encoding_rs::WINDOWS_1258,
    encoding_rs::X_MAC_CYRILLIC,
    encoding_rs::X_USER_DEFINED,
];

const UTF8_BOM: [u8; 3] = [0xEF, 0xBB, 0xBF];
const UTF16_BOM: u16 = 0xFEFF;

fn is_unicode_encoding(enc: &'static encoding_rs::Encoding) -> bool {
    enc == encoding_rs::UTF_8 || enc == encoding_rs::UTF_16LE || enc == encoding_rs::UTF_16BE
}

/// Returns the ICU converter name and cache slot index (`0..6`) for legacy CJK decoding (when
/// `text_decoder_cjk_decoder` is off), or `None` for non-CJK encodings. GBK maps to `"gb18030"`
/// to match C++ `IcuDecoder::create` and WHATWG section 10.1.1.
fn icu_cjk_spec(enc: &'static encoding_rs::Encoding) -> Option<(&'static str, usize)> {
    if enc == encoding_rs::BIG5 {
        Some(("big5", 0))
    } else if enc == encoding_rs::EUC_JP {
        Some(("euc-jp", 1))
    } else if enc == encoding_rs::EUC_KR {
        Some(("euc-kr", 2))
    } else if enc == encoding_rs::GB18030 || enc == encoding_rs::GBK {
        Some(("gb18030", 3))
    } else if enc == encoding_rs::ISO_2022_JP {
        Some(("iso-2022-jp", 4))
    } else if enc == encoding_rs::SHIFT_JIS {
        Some(("shift_jis", 5))
    } else {
        None
    }
}

fn is_cjk(enc: &'static encoding_rs::Encoding) -> bool {
    icu_cjk_spec(enc).is_some()
}

const FLAG_FATAL: u32 = 1 << 0;
const FLAG_IGNORE_BOM: u32 = 1 << 1;
const FLAG_REPLACE_SURROGATES: u32 = 1 << 2;
const FLAG_LEGACY_CJK: u32 = 1 << 3;

#[derive(Clone, Copy)]
struct DecoderFlags(u32);

impl DecoderFlags {
    fn fatal(self) -> bool {
        (self.0 & FLAG_FATAL) != 0
    }

    fn ignore_bom(self) -> bool {
        (self.0 & FLAG_IGNORE_BOM) != 0
    }

    fn replace_surrogates(self) -> bool {
        (self.0 & FLAG_REPLACE_SURROGATES) != 0
    }

    fn with_replace_surrogates(self) -> Self {
        Self(self.0 | FLAG_REPLACE_SURROGATES)
    }

    fn legacy_cjk(self) -> bool {
        (self.0 & FLAG_LEGACY_CJK) != 0
    }
}

/// Streaming state reused across `TextDecoder` streams on a single instance.
///
/// Implements `jsg::SnapshotTransfer` conditionally: an idle (flushed) instance clones into a
/// startup snapshot as a fresh decoder, while a mid-stream instance refuses the snapshot,
/// matching C++ `TextDecoder::snapshotClone()`.
#[jsg_resource(custom_memory_info)]
pub struct TextDecoderState {
    encoding_id: u32,
    flags: u32,
    inner: RefCell<StreamDecoder>,
}

impl jsg::VisitForMemoryInfo for TextDecoderState {
    fn visit_for_memory_info(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        if let Ok(inner) = self.inner.try_borrow() {
            tracker.track_field(c"carry", &inner.carry);
        }
    }
}

impl jsg::SnapshotTransfer for TextDecoderState {
    type Snapshot = u64;

    fn can_snapshot(&self) -> bool {
        self.inner.try_borrow().is_ok_and(|s| !s.mid_stream)
    }

    fn snapshot(&self) -> Self::Snapshot {
        (u64::from(self.encoding_id) << 32) | u64::from(self.flags)
    }

    fn restore(&packed: &Self::Snapshot) -> Self {
        let encoding_id = (packed >> 32) as u32;
        #[expect(
            clippy::cast_possible_truncation,
            reason = "lower 32 bits store the original u32 flags"
        )]
        let flags = packed as u32;
        let encoding = ENCODINGS[encoding_id as usize];
        Self {
            encoding_id,
            flags,
            inner: RefCell::new(StreamDecoder::new(encoding, flags)),
        }
    }
}

#[jsg_resource]
impl TextDecoderState {
    /// Decodes a chunk through this streaming state. When `flush` is true, flushes pending bytes
    /// and resets the state (even if fatal mode throws).
    ///
    /// # Errors
    ///
    /// Returns a `TypeError` on malformed input in fatal mode, or a `RangeError` if the decoded
    /// string exceeds `v8::String::MAX_LENGTH`.
    #[jsg_method]
    pub fn decode<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        input: v8::Local<'s, v8::Value>,
        flush: bool,
    ) -> jsg::Result<v8::Local<'s, v8::String>> {
        let mut decoder = self.inner.borrow_mut();
        let input_bytes = match InputBytes::from_value(input) {
            Ok(bytes) => bytes,
            Err(err) => {
                if flush {
                    decoder.reset();
                }
                return Err(err);
            }
        };
        // SAFETY: as in `TextDecoderUtil::decode()`.
        let bytes = unsafe { input_bytes.as_slice() };
        decode_streaming(lock, &mut decoder, bytes, flush)
    }
}

/// Tracks UTF-16LE byte-parity state while a stream is backed by `encoding_rs::Decoder`.
enum Utf16LeTracking {
    /// On a 2-byte boundary.
    Aligned,
    /// One odd trailing byte is buffered in `inner`.
    OddByte(u8),
}

enum DecoderInner {
    EncodingRs(encoding_rs::Decoder),
    Icu(cxx::UniquePtr<ffi::IcuConverter>),
}

struct StreamDecoder {
    encoding: &'static encoding_rs::Encoding,
    flags: DecoderFlags,
    /// True while a stream is open (after a non-flush decode, cleared on flush).
    mid_stream: bool,
    /// True once the stream has decoded past any leading BOM (either on a fast path or via a
    /// successful slow-path chunk that produced output).
    bom_seen: bool,
    /// Parity state for UTF-16LE streams backed by `inner`, used to detect when `inner` returns
    /// to a clean code-unit boundary and can be dropped to resume the fast path.
    utf16le_tracking: Utf16LeTracking,
    /// Lazily constructed decoder: `encoding_rs::Decoder` (without BOM handling; BOM stripping is
    /// applied to the first decoded output) for normal encodings, or an ICU `UConverter` for CJK
    /// encodings when `FLAG_LEGACY_CJK` is set.
    inner: Option<DecoderInner>,
    /// Input left unread when a fatal CJK streaming decode threw; prepended to the next chunk.
    carry: Vec<u8>,
}

// `StreamDecoder` holds only native Rust/C++ state (no V8 handles or `jsg::Rc`s).
jsg::jsg_traced_unchecked!(StreamDecoder);

impl StreamDecoder {
    fn new(encoding: &'static encoding_rs::Encoding, flags: u32) -> Self {
        Self {
            encoding,
            flags: DecoderFlags(flags),
            mid_stream: false,
            bom_seen: false,
            utf16le_tracking: Utf16LeTracking::Aligned,
            inner: None,
            carry: Vec::new(),
        }
    }

    fn reset(&mut self) {
        self.inner = None;
        self.mid_stream = false;
        self.bom_seen = false;
        self.utf16le_tracking = Utf16LeTracking::Aligned;
        self.carry.clear();
    }

    /// Updates UTF-16LE boundary tracking after a successful non-flush decode through `inner`.
    /// When the chunk ends on a 2-byte boundary without a trailing lead surrogate, `inner` has
    /// no pending byte or surrogate and is dropped so subsequent chunks resume the UTF-16LE fast
    /// path (matching C++ `IcuDecoder`).
    fn update_utf16le_after_chunk(&mut self, input: &[u8]) {
        debug_assert!(!input.is_empty());
        let prev_odd = match self.utf16le_tracking {
            Utf16LeTracking::Aligned => None,
            Utf16LeTracking::OddByte(b) => Some(b),
        };
        if (usize::from(prev_odd.is_some()) + input.len()) % 2 == 1 {
            self.utf16le_tracking = Utf16LeTracking::OddByte(input[input.len() - 1]);
            return;
        }
        self.utf16le_tracking = Utf16LeTracking::Aligned;
        let last_unit = match prev_odd {
            Some(prev) if input.len() == 1 => u16::from_le_bytes([prev, input[0]]),
            _ => u16::from_le_bytes([input[input.len() - 2], input[input.len() - 1]]),
        };
        if !is_lead_surrogate(last_unit) {
            self.inner = None;
        }
    }

    /// True if a UTF-8 decoder has no buffered bytes and is past any pending BOM state (or has
    /// never been instantiated yet, in which case an ASCII chunk cannot start a BOM).
    fn is_utf8_neutral(&self) -> bool {
        if !self.carry.is_empty() {
            return false;
        }
        match &self.inner {
            None => true,
            Some(DecoderInner::EncodingRs(decoder)) => {
                decoder.latin1_byte_compatible_up_to(&[]).is_some()
            }
            Some(DecoderInner::Icu(_)) => false,
        }
    }
}

/// `TextDecoder`'s label resolution and decoding, as static methods that take their arguments
/// already validated and converted by `src/per_isolate/text-decoder.ts`.
#[jsg_resource]
pub struct TextDecoderUtil;

#[jsg_resource]
impl TextDecoderUtil {
    #[jsg_static_constant]
    pub const FLAG_FATAL: u32 = FLAG_FATAL;
    #[jsg_static_constant]
    pub const FLAG_IGNORE_BOM: u32 = FLAG_IGNORE_BOM;
    #[jsg_static_constant]
    pub const FLAG_REPLACE_SURROGATES: u32 = FLAG_REPLACE_SURROGATES;
    #[jsg_static_constant]
    pub const FLAG_LEGACY_CJK: u32 = FLAG_LEGACY_CJK;

    /// Resolves a WHATWG encoding label (excluding `replacement`) to its opaque encoding id, or
    /// `None` (`undefined` in JS) if the label is invalid or maps to `replacement`.
    #[jsg_method]
    pub fn resolve_label<'s>(lock: &mut jsg::Lock<'s>, label: jsg::JsString<'s>) -> Option<u32> {
        let s: v8::Local<'_, v8::String> = label.into();
        s.with_value_view(lock, |view| match view {
            v8::StringView::OneByte(bytes) => resolve_label_bytes(bytes),
            v8::StringView::TwoByte(units) => resolve_label_two_byte(units),
        })
        .map(|(id, _)| id)
    }

    /// Returns the canonical lowercase WHATWG name for `encoding_id`. Called at most once per
    /// encoding id by `src/per_isolate/text-decoder.ts`, which caches the resulting V8 string.
    ///
    /// # Errors
    ///
    /// Fails only if `encoding_id` is out of range.
    #[jsg_method]
    pub fn encoding_name<'s>(
        lock: &mut jsg::Lock<'s>,
        encoding_id: u32,
    ) -> jsg::Result<v8::Local<'s, v8::String>> {
        let encoding = encoding_by_id(encoding_id)?;
        let name = encoding.name().to_ascii_lowercase();
        new_one_byte_string(lock, name.as_bytes())
    }

    /// One-shot decode (`stream: false`) without allocating a [`TextDecoderState`].
    ///
    /// # Errors
    ///
    /// Returns a `TypeError` on malformed input in fatal mode, or a `RangeError` if the decoded
    /// string exceeds `v8::String::MAX_LENGTH`.
    #[jsg_method]
    pub fn decode<'s>(
        lock: &mut jsg::Lock<'s>,
        encoding_id: u32,
        flags: u32,
        input: v8::Local<'s, v8::Value>,
    ) -> jsg::Result<v8::Local<'s, v8::String>> {
        let encoding = encoding_by_id(encoding_id)?;
        let input_bytes = InputBytes::from_value(input)?;
        // SAFETY: `input` stays live in the current HandleScope, `InputBytes::from_value` copied
        // any `SharedArrayBuffer` (or view over one) in C++ so borrowed pointers only address
        // isolate-local unshared memory with no concurrent writer, `jsg::v8` materialized any
        // on-heap typed array off-heap and validated view bounds against `ByteLength()`, and
        // `decode_one_shot` never runs JavaScript.
        let bytes = unsafe { input_bytes.as_slice() };
        decode_one_shot(lock, encoding, flags, bytes)
    }

    /// Allocates streaming state for a `TextDecoder` entering streaming mode.
    ///
    /// # Errors
    ///
    /// Fails only if `encoding_id` is out of range.
    #[jsg_method]
    pub fn create_state(
        lock: &mut jsg::Lock<'_>,
        encoding_id: u32,
        flags: u32,
    ) -> jsg::Result<jsg::Rc<TextDecoderState>> {
        let encoding = encoding_by_id(encoding_id)?;
        Ok(jsg::Rc::new(
            lock,
            TextDecoderState {
                encoding_id,
                flags,
                inner: RefCell::new(StreamDecoder::new(encoding, flags)),
            },
        ))
    }
}

fn encoding_index(enc: &'static encoding_rs::Encoding) -> Option<usize> {
    ENCODINGS.iter().position(|&e| e == enc)
}

fn encoding_by_id(encoding_id: u32) -> jsg::Result<&'static encoding_rs::Encoding> {
    ENCODINGS
        .get(encoding_id as usize)
        .copied()
        .ok_or_else(|| jsg::Error::new_range_error("Invalid encoding id"))
}

fn failed_to_decode() -> jsg::Error {
    jsg::Error::new_type_error("Failed to decode input.")
}

#[inline]
fn is_ascii(bytes: &[u8]) -> bool {
    // SAFETY: `bytes` is valid for its length.
    unsafe { ffi::simdutf_validate_ascii(bytes.as_ptr(), bytes.len()) }
}

#[inline]
fn is_valid_utf16le(units: &[u16]) -> bool {
    // SAFETY: `units` is valid for its length.
    unsafe { ffi::simdutf_validate_utf16le(units.as_ptr(), units.len()) }
}

/// Decodable input bytes extracted from a JS `BufferSource` or `undefined`.
///
/// Unshared `ArrayBuffer`s and views over them are borrowed directly without copying. Any
/// `SharedArrayBuffer` (or view over one) is copied into an owned `Vec<u8>` in C++ so Rust never
/// creates an immutable `&[u8]` over shared memory that another agent could mutate concurrently.
enum InputBytes {
    Borrowed(*const [u8]),
    Owned(Vec<u8>),
}

impl InputBytes {
    fn from_value(input: v8::Local<'_, v8::Value>) -> jsg::Result<Self> {
        if let Ok(view) = v8::Local::<v8::ArrayBufferView>::try_from(input) {
            if let Some(raw) = view.as_unshared_raw_slice() {
                Ok(Self::Borrowed(raw))
            } else {
                Ok(Self::Owned(view.to_vec()))
            }
        } else if input.is_undefined() {
            Ok(Self::Borrowed(std::ptr::slice_from_raw_parts(
                NonNull::dangling().as_ptr(),
                0,
            )))
        } else if let Ok(buf) = v8::Local::<v8::ArrayBuffer>::try_from(input) {
            if buf.is_shared() {
                Ok(Self::Owned(buf.to_vec()))
            } else {
                Ok(Self::Borrowed(buf.as_raw_slice()))
            }
        } else if let Ok(sab) = v8::Local::<v8::SharedArrayBuffer>::try_from(input) {
            Ok(Self::Owned(sab.to_vec()))
        } else {
            Err(jsg::Error::new_type_error(
                "Failed to execute 'decode' on 'TextDecoder': parameter 1 is not of type \
                 'BufferSource or ArrayBuffer or ArrayBufferView'.",
            ))
        }
    }

    /// # Safety
    /// The originating V8 handle must remain live in the current `HandleScope`, and no JavaScript
    /// (which could detach, resize, or mutate the buffer) may execute while the slice is live.
    #[inline]
    unsafe fn as_slice(&self) -> &[u8] {
        match self {
            // SAFETY: caller guarantees handle liveness and no JS execution; `from_value` only
            // stores pointers into unshared buffers, so no other agent can concurrently write.
            Self::Borrowed(raw) => unsafe { &**raw },
            Self::Owned(vec) => vec,
        }
    }
}

fn new_one_byte_string<'s>(
    lock: &mut jsg::Lock<'s>,
    bytes: &[u8],
) -> jsg::Result<v8::Local<'s, v8::String>> {
    if bytes.is_empty() {
        return Ok(v8::String::empty(lock));
    }
    v8::String::new_from_one_byte(lock, bytes).ok_or_else(jsg::Error::invalid_string_length)
}

fn new_two_byte_string<'s>(
    lock: &mut jsg::Lock<'s>,
    units: &[u16],
) -> jsg::Result<v8::Local<'s, v8::String>> {
    if units.is_empty() {
        return Ok(v8::String::empty(lock));
    }
    v8::String::new_from_two_byte(lock, units).ok_or_else(jsg::Error::invalid_string_length)
}

#[inline]
fn is_lead_surrogate(unit: u16) -> bool {
    (0xD800..=0xDBFF).contains(&unit)
}

/// The check C++ `IcuDecoder` applies to the last code unit of a non-flush UTF-16LE chunk
/// before taking its fast path. ICU's `U_IS_SURROGATE_LEAD(c)` is `(c & 0x400) == 0` and assumes
/// `c` is already a surrogate, so it is also true for any non-surrogate unit with bit 10 clear
/// (all of ASCII, for example). C++ then decodes the chunk with ICU's converter, which replaces
/// lone surrogates with U+FFFD (or fails in fatal mode) even without
/// `text_decoder_replace_surrogates`.
#[inline]
fn icu_is_surrogate_lead(unit: u16) -> bool {
    (unit & 0x400) == 0
}

const _: () = assert!(
    cfg!(target_endian = "little"),
    "UTF-16LE fast path assumes little-endian"
);

#[inline]
fn resolve_label_bytes(bytes: &[u8]) -> Option<(u32, &'static encoding_rs::Encoding)> {
    let enc = encoding_rs::Encoding::for_label_no_replacement(bytes)?;
    let idx = encoding_index(enc)?;
    Some((idx as u32, enc))
}

#[inline]
fn is_whatwg_ascii_whitespace(unit: u16) -> bool {
    matches!(unit, 0x09 | 0x0A | 0x0C | 0x0D | 0x20)
}

/// Resolves a label stored in a two-byte V8 string (e.g., an ASCII substring sliced from a
/// non-Latin-1 parent string) by content rather than internal V8 representation.
fn resolve_label_two_byte(mut units: &[u16]) -> Option<(u32, &'static encoding_rs::Encoding)> {
    // The longest WHATWG encoding label is 19 bytes; anything longer after trimming cannot match.
    const MAX_LABEL_LEN: usize = 64;
    while let Some((&first, rest)) = units.split_first() {
        if is_whatwg_ascii_whitespace(first) {
            units = rest;
        } else {
            break;
        }
    }
    while let Some((&last, rest)) = units.split_last() {
        if is_whatwg_ascii_whitespace(last) {
            units = rest;
        } else {
            break;
        }
    }
    if units.len() > MAX_LABEL_LEN {
        return None;
    }
    let mut ascii = [0u8; MAX_LABEL_LEN];
    for (dst, &unit) in ascii.iter_mut().zip(units) {
        if unit >= 0x80 {
            return None;
        }
        *dst = unit as u8;
    }
    resolve_label_bytes(&ascii[..units.len()])
}

enum Utf16Buf<'a> {
    Borrowed(&'a [u16]),
    Owned(&'a mut [u16]),
}

/// Validates `buf` as UTF-16LE and returns a V8 string. Passes through directly when
/// `replace_surrogates` is false or all surrogates are paired; otherwise throws in fatal mode or
/// replaces lone surrogates with U+FFFD (in-place when `Owned`, or into scratch when `Borrowed`).
fn finish_utf16le_units<'s>(
    lock: &mut jsg::Lock<'s>,
    buf: Utf16Buf<'_>,
    flags: DecoderFlags,
) -> Result<v8::Local<'s, v8::String>, DecodeError> {
    let units: &[u16] = match &buf {
        Utf16Buf::Borrowed(s) => s,
        Utf16Buf::Owned(s) => s,
    };
    if !flags.replace_surrogates() || is_valid_utf16le(units) {
        return new_two_byte_string(lock, units).map_err(|err| DecodeError::StringTooLong {
            err,
            written: units.len(),
        });
    }
    if flags.fatal() {
        return Err(DecodeError::Malformed(failed_to_decode()));
    }
    match buf {
        Utf16Buf::Owned(owned) => {
            crate::text_encoder::to_well_formed_utf16_in_place(owned);
            new_two_byte_string(lock, owned).map_err(|err| DecodeError::StringTooLong {
                err,
                written: owned.len(),
            })
        }
        Utf16Buf::Borrowed(borrowed) => {
            if borrowed.len() > MAX_V8_STRING_LEN {
                return Err(DecodeError::StringTooLong {
                    err: jsg::Error::invalid_string_length(),
                    written: borrowed.len(),
                });
            }
            crate::text_encoder::try_with_scratch::<u16, _>(borrowed.len(), |fixed| {
                crate::text_encoder::to_well_formed_utf16(borrowed, fixed);
                new_two_byte_string(lock, fixed).map_err(|err| DecodeError::StringTooLong {
                    err,
                    written: fixed.len(),
                })
            })
            .map_err(|_| DecodeError::ScratchAllocFailed(jsg::Error::invalid_string_length()))?
        }
    }
}

#[derive(Clone, Copy)]
struct Utf16LeFastOpts {
    flush: bool,
    bom_seen: bool,
    flags: DecoderFlags,
}

/// Fast path for UTF-16LE when there is no pending state, the byte length is even, and either
/// `flush` is true or the final code unit is not a lead surrogate. Returns `Ok(None)` if the
/// chunk must go through `encoding_rs`.
fn try_decode_utf16le_fast<'s>(
    lock: &mut jsg::Lock<'s>,
    bytes: &[u8],
    opts: Utf16LeFastOpts,
) -> Result<Option<v8::Local<'s, v8::String>>, DecodeError> {
    if bytes.is_empty() || !bytes.len().is_multiple_of(2) {
        return Ok(None);
    }
    let last = u16::from_le_bytes([bytes[bytes.len() - 2], bytes[bytes.len() - 1]]);
    // A trailing lead surrogate must carry into the next chunk, so it goes through `encoding_rs`.
    if !opts.flush && is_lead_surrogate(last) {
        return Ok(None);
    }
    // The other chunks C++ sends to ICU (see `icu_is_surrogate_lead`) stay on this path but replace
    // lone surrogates as ICU does.
    let flags = if !opts.flush && icu_is_surrogate_lead(last) {
        opts.flags.with_replace_surrogates()
    } else {
        opts.flags
    };

    let omit_bom = !flags.ignore_bom()
        && !opts.bom_seen
        && u16::from_le_bytes([bytes[0], bytes[1]]) == UTF16_BOM;

    let slice_bytes = if omit_bom { &bytes[2..] } else { bytes };
    if slice_bytes.is_empty() {
        return Ok(Some(v8::String::empty(lock)));
    }

    // SAFETY: `u16` has no invalid bit patterns; `align_to` checks alignment and yields empty
    // prefix/suffix only when `slice_bytes` is 2-byte aligned and even-length on little-endian.
    let (prefix, aligned_units, suffix) = unsafe { slice_bytes.align_to::<u16>() };
    if prefix.is_empty() && suffix.is_empty() {
        return Ok(Some(finish_utf16le_units(
            lock,
            Utf16Buf::Borrowed(aligned_units),
            flags,
        )?));
    }

    let unit_len = slice_bytes.len() / 2;

    // Odd byte offset: reject oversized inputs before allocating scratch, still detecting fatal
    // lone surrogates without allocating.
    if unit_len > MAX_V8_STRING_LEN {
        if flags.fatal() && flags.replace_surrogates() && has_lone_surrogate_le(slice_bytes) {
            return Err(DecodeError::Malformed(failed_to_decode()));
        }
        return Err(DecodeError::StringTooLong {
            err: jsg::Error::invalid_string_length(),
            written: unit_len,
        });
    }

    // Odd byte offset: copy into an aligned scratch buffer first to avoid alignment UB.
    crate::text_encoder::try_with_scratch::<u16, _>(unit_len, |aligned| {
        let (chunks, _) = slice_bytes.as_chunks::<2>();
        for (dst, &pair) in aligned.iter_mut().zip(chunks) {
            *dst = u16::from_le_bytes(pair);
        }
        Ok(Some(finish_utf16le_units(
            lock,
            Utf16Buf::Owned(aligned),
            flags,
        )?))
    })
    .map_err(|_| DecodeError::ScratchAllocFailed(jsg::Error::invalid_string_length()))?
}

fn has_lone_surrogate_le(bytes: &[u8]) -> bool {
    let (chunks, _) = bytes.as_chunks::<2>();
    let mut i = 0;
    while i < chunks.len() {
        let unit = u16::from_le_bytes(chunks[i]);
        if is_lead_surrogate(unit) {
            let Some(&next) = chunks.get(i + 1) else {
                return true;
            };
            if !(0xDC00..=0xDFFF).contains(&u16::from_le_bytes(next)) {
                return true;
            }
            i += 2;
        } else if (0xDC00..=0xDFFF).contains(&unit) {
            return true;
        } else {
            i += 1;
        }
    }
    false
}

fn decode_one_shot<'s>(
    lock: &mut jsg::Lock<'s>,
    encoding: &'static encoding_rs::Encoding,
    flags: u32,
    bytes: &[u8],
) -> jsg::Result<v8::Local<'s, v8::String>> {
    if bytes.is_empty() {
        return Ok(v8::String::empty(lock));
    }

    let flags = DecoderFlags(flags);

    if flags.legacy_cjk()
        && let Some((icu_name, icu_slot)) = icu_cjk_spec(encoding)
    {
        return decode_one_shot_icu(lock, icu_name, icu_slot, flags.fatal(), bytes);
    }

    let mut input = bytes;
    let mut bom_already_handled = flags.ignore_bom();

    if encoding == encoding_rs::UTF_8 {
        if is_ascii(input) {
            return new_one_byte_string(lock, input);
        }
        if !flags.ignore_bom()
            && let Some(rest) = input.strip_prefix(&UTF8_BOM)
        {
            input = rest;
            bom_already_handled = true;
            if input.is_empty() {
                return Ok(v8::String::empty(lock));
            }
            if is_ascii(input) {
                return new_one_byte_string(lock, input);
            }
        }
    } else if encoding == encoding_rs::UTF_16LE
        && let Some(result) = try_decode_utf16le_fast(
            lock,
            input,
            Utf16LeFastOpts {
                flush: true,
                bom_seen: false,
                flags,
            },
        )
        .map_err(DecodeError::into_jsg)?
    {
        return Ok(result);
    }

    let is_unicode = is_unicode_encoding(encoding);
    let mut decoder = encoding.new_decoder_without_bom_handling();

    decode_with_decoder(
        lock,
        &mut decoder,
        input,
        DecodeParams {
            flush: true,
            fatal: flags.fatal(),
            strip_bom: is_unicode && !bom_already_handled,
            max_units: MAX_V8_STRING_LEN,
        },
        None,
    )
    .map(|(s, _)| s)
    .map_err(DecodeError::into_jsg)
}

fn decode_streaming<'s>(
    lock: &mut jsg::Lock<'s>,
    state: &mut StreamDecoder,
    bytes: &[u8],
    flush: bool,
) -> jsg::Result<v8::Local<'s, v8::String>> {
    state.mid_stream = !flush;
    let result = decode_streaming_chunk(lock, state, bytes, flush);
    // Flush always leaves the reused `StreamDecoder` clean for the next stream, even on error.
    if flush {
        state.reset();
    }
    result
}

fn decode_streaming_legacy_cjk<'s>(
    lock: &mut jsg::Lock<'s>,
    state: &mut StreamDecoder,
    icu_name: &str,
    bytes: &[u8],
    flush: bool,
) -> jsg::Result<v8::Local<'s, v8::String>> {
    if state.inner.is_none() {
        state.inner = Some(DecoderInner::Icu(open_icu_converter(
            icu_name,
            state.flags.fatal(),
        )?));
    }
    let Some(DecoderInner::Icu(converter)) = &mut state.inner else {
        unreachable!("legacy CJK stream always uses ICU");
    };
    let Some(pin) = converter.as_mut() else {
        return Err(failed_to_decode());
    };
    decode_with_icu(lock, pin, bytes, flush)
}

fn decode_streaming_chunk<'s>(
    lock: &mut jsg::Lock<'s>,
    state: &mut StreamDecoder,
    bytes: &[u8],
    flush: bool,
) -> jsg::Result<v8::Local<'s, v8::String>> {
    if bytes.is_empty() && state.carry.is_empty() && state.inner.is_none() {
        return Ok(v8::String::empty(lock));
    }

    if state.flags.legacy_cjk()
        && let Some((icu_name, _)) = icu_cjk_spec(state.encoding)
    {
        return decode_streaming_legacy_cjk(lock, state, icu_name, bytes, flush);
    }

    let is_utf8 = state.encoding == encoding_rs::UTF_8;
    let is_utf16_le = state.encoding == encoding_rs::UTF_16LE;
    let is_utf16 = is_utf16_le || state.encoding == encoding_rs::UTF_16BE;

    // Fast paths apply when there is no carried input and no pending multi-byte state.
    if is_utf8 && !bytes.is_empty() && state.is_utf8_neutral() && is_ascii(bytes) {
        // The chunk is valid non-empty ASCII, so BOM detection is complete even if V8 rejects
        // the string length (matching C++ and the slow path).
        state.bom_seen = true;
        return new_one_byte_string(lock, bytes);
    }

    if is_utf16_le && state.carry.is_empty() && state.inner.is_none() {
        match try_decode_utf16le_fast(
            lock,
            bytes,
            Utf16LeFastOpts {
                flush,
                bom_seen: state.bom_seen,
                flags: state.flags,
            },
        ) {
            Ok(Some(result)) => {
                state.bom_seen = true;
                return Ok(result);
            }
            Err(DecodeError::StringTooLong { err, .. }) => {
                // The chunk decoded cleanly, so BOM detection is complete even though V8
                // rejected the string length.
                state.bom_seen = true;
                return Err(err);
            }
            Err(err) => return Err(err.into_jsg()),
            Ok(None) => {}
        }
    }

    let prev_carry = std::mem::take(&mut state.carry);
    let carried;
    let input = if prev_carry.is_empty() {
        bytes
    } else {
        carried = [prev_carry.as_slice(), bytes].concat();
        &carried[..]
    };

    if !flush && input.is_empty() {
        // Avoid encoding_rs empty-chunk streaming bug:
        // https://github.com/hsivonen/encoding_rs/issues/126#issuecomment-3677642122
        return Ok(v8::String::empty(lock));
    }

    // Always instantiate without encoding_rs's internal BOM state machine and strip an initial
    // U+FEFF from the first decoded output instead, matching C++ IcuDecoder so BOM detection
    // stays exact across partial characters and fatal streaming errors.
    let DecoderInner::EncodingRs(decoder) = state.inner.get_or_insert_with(|| {
        DecoderInner::EncodingRs(state.encoding.new_decoder_without_bom_handling())
    }) else {
        unreachable!("non-legacy-CJK stream always uses encoding_rs");
    };

    let is_unicode = is_utf8 || is_utf16;
    let strip_bom = is_unicode && !state.flags.ignore_bom() && !state.bom_seen;
    // Legacy CJK decoders preserve unread bytes across a fatal streaming throw (matching C++
    // LegacyDecoder, fatalStreamGb18030Gbk, and WPT's EUC-JP JIS0212 test). UTF-8, UTF-16, and
    // single-byte decoders match C++ IcuDecoder and WPT's textdecoder-mistakes.any.js by
    // discarding unread bytes on a fatal throw.
    let carry_out = (!flush && is_cjk(state.encoding)).then_some(&mut state.carry);
    let result = decode_with_decoder(
        lock,
        decoder,
        input,
        DecodeParams {
            flush,
            fatal: state.flags.fatal(),
            strip_bom,
            max_units: MAX_V8_STRING_LEN,
        },
        carry_out,
    );
    if !flush {
        match &result {
            Ok((_, written)) | Err(DecodeError::StringTooLong { written, .. }) => {
                if *written > 0 && is_unicode && !state.flags.ignore_bom() {
                    state.bom_seen = true;
                }
                if is_utf16_le {
                    state.update_utf16le_after_chunk(input);
                }
            }
            Err(DecodeError::ScratchAllocFailed(_)) => {
                state.carry = prev_carry;
            }
            Err(DecodeError::Malformed(_)) => {
                if is_utf16 {
                    // A non-flush UTF-16 error happens on a complete 2-byte code unit, so no odd
                    // byte is pending, but encoding_rs may retain the triggering code unit as
                    // `pending_bmp` or a new `lead_surrogate`. Drop `inner` (preserving
                    // `bom_seen`) so discarded chunks cannot leak stale code units into later
                    // calls; unlike ICU, this does not retain a half-read byte on UTF-16BE errors.
                    state.inner = None;
                    state.utf16le_tracking = Utf16LeTracking::Aligned;
                }
            }
        }
    }
    result.map(|(s, _)| s).map_err(DecodeError::into_jsg)
}

// Per-thread cache of reset ICU converters for one-shot legacy CJK decoding (6 CJK converters x 2
// fatal modes). Every one-shot decode flushes and resets the converter before returning (even on
// error), so idle `TextDecoder` instances stay pure JS objects (snapshot-compatible) without
// paying `ucnv_open` / `ucnv_close` on every call.
thread_local! {
    static ONE_SHOT_ICU_CACHE: RefCell<[Option<cxx::UniquePtr<ffi::IcuConverter>>; 12]> =
        const { RefCell::new([const { None }; 12]) };
}

fn open_icu_converter(name: &str, fatal: bool) -> jsg::Result<cxx::UniquePtr<ffi::IcuConverter>> {
    let converter = ffi::icu_converter_open(name, fatal);
    if converter.is_null() {
        return Err(jsg::Error::new_range_error(
            "Invalid or unsupported encoding",
        ));
    }
    Ok(converter)
}

fn decode_one_shot_icu<'s>(
    lock: &mut jsg::Lock<'s>,
    icu_name: &str,
    icu_slot: usize,
    fatal: bool,
    bytes: &[u8],
) -> jsg::Result<v8::Local<'s, v8::String>> {
    let slot = icu_slot * 2 + usize::from(fatal);
    ONE_SHOT_ICU_CACHE.with(|cache| {
        if let Ok(mut slots) = cache.try_borrow_mut() {
            let entry = &mut slots[slot];
            if entry.is_none() {
                *entry = Some(open_icu_converter(icu_name, fatal)?);
            }
            if let Some(pin) = entry.as_mut().and_then(cxx::UniquePtr::as_mut) {
                return decode_with_icu(lock, pin, bytes, true);
            }
        }
        let mut converter = open_icu_converter(icu_name, fatal)?;
        let Some(pin) = converter.as_mut() else {
            return Err(failed_to_decode());
        };
        decode_with_icu(lock, pin, bytes, true)
    })
}

const MAX_V8_STRING_LEN: usize = v8::String::MAX_LENGTH.cast_unsigned() as usize;
const ICU_STACK_UNITS: usize = 4096;
const ICU_STEP_OK: u8 = 0;
const ICU_STEP_OVERFLOW: u8 = 1;

#[derive(Clone, Copy)]
struct IcuLimits {
    stack_limit: usize,
    initial_heap_cap: usize,
    max_units: usize,
}

fn decode_with_icu<'s>(
    lock: &mut jsg::Lock<'s>,
    converter: Pin<&mut ffi::IcuConverter>,
    input: &[u8],
    flush: bool,
) -> jsg::Result<v8::Local<'s, v8::String>> {
    decode_with_icu_with_caps(
        lock,
        converter,
        input,
        flush,
        IcuLimits {
            stack_limit: ICU_STACK_UNITS,
            initial_heap_cap: input.len().saturating_add(8),
            max_units: MAX_V8_STRING_LEN,
        },
    )
}

/// Grows `out` fallibly when ICU reports `U_BUFFER_OVERFLOW_ERROR`: reserves at least enough for
/// the remaining bytes plus a small pad, or 50% geometric growth, capped at `max_units`.
fn grow_icu_buffer(
    out: &mut Vec<u16>,
    remaining_bytes: usize,
    max_units: usize,
) -> jsg::Result<()> {
    let room = max_units.saturating_sub(out.len());
    if room == 0 {
        return Err(jsg::Error::invalid_string_length());
    }
    let estimate = remaining_bytes.saturating_add(64);
    let geometric = out.len() / 2;
    let additional = estimate.max(geometric).min(room);
    out.try_reserve_exact(additional)
        .map_err(|_| jsg::Error::invalid_string_length())
}

fn decode_with_icu_with_caps<'s>(
    lock: &mut jsg::Lock<'s>,
    mut converter: Pin<&mut ffi::IcuConverter>,
    input: &[u8],
    flush: bool,
    limits: IcuLimits,
) -> jsg::Result<v8::Local<'s, v8::String>> {
    let result = decode_with_icu_inner(lock, converter.as_mut(), input, flush, limits);
    // On flush, reset the converter if we bailed out early (e.g. OOM or max_units exceeded) so a
    // cached converter is never left mid-stream.
    if flush && result.is_err() {
        ffi::icu_converter_reset(converter);
    }
    result
}

fn decode_with_icu_inner<'s>(
    lock: &mut jsg::Lock<'s>,
    mut converter: Pin<&mut ffi::IcuConverter>,
    input: &[u8],
    flush: bool,
    limits: IcuLimits,
) -> jsg::Result<v8::Local<'s, v8::String>> {
    let mut remaining = input;
    let mut out = Vec::<u16>::new();

    // Small inputs stay on the stack in a single FFI call without heap allocation.
    let stack_cap = limits
        .stack_limit
        .min(ICU_STACK_UNITS)
        .min(limits.max_units);
    if stack_cap > 0 && remaining.len() <= stack_cap {
        let mut stack = [MaybeUninit::<u16>::uninit(); ICU_STACK_UNITS];
        let mut read = 0;
        let mut written = 0;
        // SAFETY: `stack` has at least `stack_cap` writable slots.
        let status = unsafe {
            ffi::icu_converter_decode_step(
                converter.as_mut(),
                remaining,
                stack.as_mut_ptr().cast::<u16>(),
                stack_cap,
                flush,
                &mut read,
                &mut written,
            )
        };
        // SAFETY: `icu_converter_decode_step` initialized `stack[..written]`.
        let produced = unsafe { std::slice::from_raw_parts(stack.as_ptr().cast::<u16>(), written) };
        match status {
            ICU_STEP_OK => return new_two_byte_string(lock, produced),
            ICU_STEP_OVERFLOW => {
                remaining = &remaining[read..];
                if written >= limits.max_units {
                    return Err(jsg::Error::invalid_string_length());
                }
                let reserve = written
                    .saturating_add(remaining.len().saturating_add(64))
                    .min(limits.max_units);
                out.try_reserve_exact(reserve)
                    .map_err(|_| jsg::Error::invalid_string_length())?;
                out.extend_from_slice(produced);
            }
            _ => return Err(failed_to_decode()),
        }
    } else {
        // Legacy CJK encodings produce at most ~1 UTF-16 code unit per input byte in normal text,
        // so start with a tight fallible reservation and grow on U_BUFFER_OVERFLOW_ERROR.
        let initial = limits.initial_heap_cap.clamp(1, limits.max_units);
        out.try_reserve_exact(initial)
            .map_err(|_| jsg::Error::invalid_string_length())?;
    }

    loop {
        let room = limits.max_units - out.len();
        let spare = out.spare_capacity_mut();
        let spare_len = spare.len().min(room);
        let mut read = 0;
        let mut written = 0;
        // SAFETY: `spare` is writable for `spare_len` UTF-16 code units.
        let status = unsafe {
            ffi::icu_converter_decode_step(
                converter.as_mut(),
                remaining,
                spare.as_mut_ptr().cast::<u16>(),
                spare_len,
                flush,
                &mut read,
                &mut written,
            )
        };
        // SAFETY: `icu_converter_decode_step` initialized `written <= spare_len` elements.
        unsafe {
            out.set_len(out.len() + written);
        }
        remaining = &remaining[read..];
        match status {
            ICU_STEP_OK => return new_two_byte_string(lock, &out),
            ICU_STEP_OVERFLOW => grow_icu_buffer(&mut out, remaining.len(), limits.max_units)?,
            _ => return Err(failed_to_decode()),
        }
    }
}

#[derive(Debug)]
enum DecodeError {
    /// Input bytes were malformed in fatal mode.
    Malformed(jsg::Error),
    /// Scratch allocation failed before the decoder consumed any bytes.
    ScratchAllocFailed(jsg::Error),
    /// Decoding succeeded and consumed the chunk, but V8 rejected the resulting string length.
    StringTooLong { err: jsg::Error, written: usize },
}

impl DecodeError {
    fn into_jsg(self) -> jsg::Error {
        match self {
            Self::Malformed(err)
            | Self::ScratchAllocFailed(err)
            | Self::StringTooLong { err, .. } => err,
        }
    }
}

#[derive(Clone, Copy)]
struct DecodeParams {
    flush: bool,
    fatal: bool,
    strip_bom: bool,
    max_units: usize,
}

/// Decodes `input` through `decoder` and returns a V8 string along with the number of UTF-16 code
/// units decoded (before optional BOM stripping). Uses fallible scratch bounded by
/// `params.max_units` so small chunks stay on the stack, streaming decoders do not retain large
/// off-heap buffers between chunks, and oversized inputs fail with `RangeError` rather than
/// aborting on OOM.
fn decode_with_decoder<'s>(
    lock: &mut jsg::Lock<'s>,
    decoder: &mut encoding_rs::Decoder,
    input: &[u8],
    params: DecodeParams,
    mut carry_out: Option<&mut Vec<u8>>,
) -> Result<(v8::Local<'s, v8::String>, usize), DecodeError> {
    // Allow one extra unit when a leading BOM may be stripped, plus one unit of astral headroom:
    // encoding_rs's UTF-8/UTF-16/Big5/GB18030 decoders check `pos + 1 < buf.len()` before writing
    // non-ASCII/UTF-16 units, so without +1 headroom an exact `max_units` output hits OutputFull
    // with one slot still unused.
    let max_out = params
        .max_units
        .saturating_add(usize::from(params.strip_bom))
        .saturating_add(1);
    let max_len = decoder
        .max_utf16_buffer_length(input.len())
        .unwrap_or(max_out);
    let buf_len = max_len.min(max_out);

    crate::text_encoder::try_with_scratch::<u16, _>(buf_len, |buf| {
        let (mut total_written, mut offset, overflowed) = if params.fatal {
            let (result, read, written) =
                decoder.decode_to_utf16_without_replacement(input, buf, params.flush);
            let overflowed = match result {
                encoding_rs::DecoderResult::InputEmpty => false,
                encoding_rs::DecoderResult::OutputFull => true,
                encoding_rs::DecoderResult::Malformed(_, _) => {
                    if let Some(carry) = carry_out.as_deref_mut() {
                        carry.extend_from_slice(&input[read..]);
                    }
                    return Err(DecodeError::Malformed(failed_to_decode()));
                }
            };
            (written, read, overflowed)
        } else {
            let (result, read, written, _had_errors) =
                decoder.decode_to_utf16(input, buf, params.flush);
            let overflowed = match result {
                encoding_rs::CoderResult::InputEmpty => false,
                encoding_rs::CoderResult::OutputFull => true,
            };
            (written, read, overflowed)
        };

        if overflowed {
            // Drain any remaining bytes into a fixed stack sink so `decoder` finishes consuming
            // the chunk (and fatal mode still catches malformed bytes later in the chunk). Only
            // treat this as overflow if draining actually produced output: trailing partial bytes
            // (e.g. a non-flush UTF-8 lead byte) can trigger OutputFull and emit 0 units.
            let mut drained_written = 0usize;
            let mut sink = [0u16; ICU_STACK_UNITS];
            loop {
                let remaining = &input[offset..];
                if params.fatal {
                    let (result, read, written) = decoder.decode_to_utf16_without_replacement(
                        remaining,
                        &mut sink,
                        params.flush,
                    );
                    drained_written = drained_written.saturating_add(written);
                    offset += read;
                    match result {
                        encoding_rs::DecoderResult::InputEmpty => break,
                        encoding_rs::DecoderResult::OutputFull => {}
                        encoding_rs::DecoderResult::Malformed(_, _) => {
                            if let Some(carry) = carry_out.as_deref_mut() {
                                carry.extend_from_slice(&input[offset..]);
                            }
                            return Err(DecodeError::Malformed(failed_to_decode()));
                        }
                    }
                } else {
                    let (result, read, written, _had_errors) =
                        decoder.decode_to_utf16(remaining, &mut sink, params.flush);
                    drained_written = drained_written.saturating_add(written);
                    offset += read;
                    match result {
                        encoding_rs::CoderResult::InputEmpty => break,
                        encoding_rs::CoderResult::OutputFull => {}
                    }
                }
            }
            if drained_written > 0 {
                total_written = total_written.saturating_add(drained_written);
                return Err(DecodeError::StringTooLong {
                    err: jsg::Error::invalid_string_length(),
                    written: total_written,
                });
            }
        }

        let slice = if params.strip_bom && total_written > 0 && buf[0] == UTF16_BOM {
            &buf[1..total_written]
        } else {
            &buf[..total_written]
        };
        if slice.len() > params.max_units {
            return Err(DecodeError::StringTooLong {
                err: jsg::Error::invalid_string_length(),
                written: total_written,
            });
        }
        let string =
            new_two_byte_string(lock, slice).map_err(|err| DecodeError::StringTooLong {
                err,
                written: total_written,
            })?;
        Ok((string, total_written))
    })
    .map_err(|_| DecodeError::ScratchAllocFailed(jsg::Error::invalid_string_length()))?
}

/// Returns the `TextDecoderUtil` constructor, whose static methods C++ hands to the TypeScript
/// `TextDecoder`, or an empty handle with an exception pending.
///
/// # Safety
///
/// `isolate` must be locked by the current thread, with a context entered and a `HandleScope`
/// open, and have a Rust `Realm`.
pub unsafe fn text_decoder_util(isolate: *mut ffi::Isolate) -> ffi::MaybeLocal {
    // SAFETY: forwarded from the caller.
    unsafe {
        v8::run_ffi_callback(isolate, |lock| {
            jsg::resource::function_template_of::<TextDecoderUtil>(lock)
        })
    }
}

#[cfg(test)]
#[path = "text_decoder-test.rs"]
mod tests;
