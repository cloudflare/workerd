use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::CStr;
use core::fmt::Display;
use core::fmt::{self};
use core::mem::ManuallyDrop;
use core::ptr::NonNull;

use crate::alloc::string::ToString;

// Representation for kj::Exception* and functions to manipulated it,
pub mod repr {
    use core::ffi::c_char;

    /// Opaque representation of kj::Exception.
    #[repr(C)]
    pub struct KjException {
        data: (),
    }

    /// Represents kj::Exception::Type
    #[repr(C)]
    #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
    pub enum KjExceptionType {
        /// Something went wrong. This is the usual error type.
        Failed = 0,
        /// The call failed because of a temporary lack of resources.
        Overloaded = 1,
        /// The call required communication over a connection that has been lost.
        Disconnected = 2,
        /// The requested method is not implemented.
        Unimplemented = 3,
    }

    /// Represents a detail entry for kj::Exception
    #[repr(C)]
    #[derive(Debug, Clone)]
    pub struct KjExceptionDetail {
        /// Detail type ID (64-bit integer)
        pub type_id: u64,
        /// Length of the detail data
        pub data_len: usize,
        /// Pointer to the detail data
        pub data_ptr: *const u8,
    }
    const_assert_eq!(core::mem::size_of::<KjExceptionDetail>(), 24);

    unsafe extern "C" {
        #[link_name = "cxxbridge1$kjException$new"]
        pub fn kj_exception_new(
            exception_type: i32,
            ptr: *const u8,
            len: usize,
            file: *const u8,
            file_len: usize,
            line: i32,
            details: *const KjExceptionDetail,
            details_count: usize,
        ) -> *mut KjException;

        #[link_name = "cxxbridge1$kjException$getDescription"]
        pub fn kj_exception_get_description(err: *mut KjException) -> *const c_char;

        #[link_name = "cxxbridge1$kjException$getDescriptionBytes"]
        pub fn kj_exception_get_description_bytes(
            err: *const KjException,
            len: *mut usize,
        ) -> *const u8;

        #[link_name = "cxxbridge1$kjException$getType"]
        pub fn kj_exception_get_type(err: *mut KjException) -> i32;

        #[link_name = "cxxbridge1$kjException$getDetailsCount"]
        pub fn kj_exception_get_details_count(err: *mut KjException) -> usize;

        #[link_name = "cxxbridge1$kjException$getDetails"]
        pub fn kj_exception_get_details(
            err: *mut KjException,
            output: *mut KjExceptionDetail,
            max_count: usize,
        );

        #[link_name = "cxxbridge1$kjException$getDetail"]
        pub fn kj_exception_get_detail(
            err: *const KjException,
            type_id: u64,
            ptr: *mut *const u8,
            len: *mut usize,
        ) -> bool;

        #[link_name = "cxxbridge1$kjException$setDetail"]
        pub fn kj_exception_set_detail(
            err: *mut KjException,
            type_id: u64,
            ptr: *const u8,
            len: usize,
        );

        #[link_name = "cxxbridge1$kjException$setDescription"]
        pub fn kj_exception_set_description(err: *mut KjException, ptr: *const u8, len: usize);

        #[link_name = "cxxbridge1$kjException$clone"]
        pub fn kj_exception_clone(err: *const KjException) -> *mut KjException;

        #[link_name = "cxxbridge1$kjException$dropInPlace"]
        pub fn kj_exception_drop_in_place(err: *mut KjException);

        #[link_name = "cxxbridge1$kjException$getFile"]
        pub fn kj_exception_get_file(err: *mut KjException) -> *const c_char;

        #[link_name = "cxxbridge1$kjException$getLine"]
        pub fn kj_exception_get_line(err: *mut KjException) -> i32;
    }
}

/// Represents kj::CanceledException thrown from an `extern "C++"` function.
pub struct CanceledException {}

impl CanceledException {
    /// Panics with CanceledException, used for cancellation flow.
    pub fn panic() -> ! {
        std::panic::panic_any(Self {})
    }
}

impl Display for CanceledException {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str("kj::CanceledException")
    }
}

/// Fully owned wrapper around kj::Exception* allocated with new.
///
/// Represents kj::Exception thrown from an `extern "C++"` function, and is also a bridge type of
/// its own: a bridge function can take or return a `KjException` by value, and C++ sees a
/// `kj::Exception` by value. Ownership of the exception passes with the call: the receiving side
/// takes over the `kj::Exception*` before the callee runs, so the exception is destroyed exactly
/// once whether the callee consumes it, drops it or throws. Build one from a [`KjError`] with
/// [`KjException::from`].
#[derive(Debug)]
pub struct KjException {
    pub(crate) err: NonNull<repr::KjException>,
}

// Safety: the bridge representation and ownership invariants satisfy this operation.
unsafe impl Sync for KjException {}
// Safety: the bridge representation and ownership invariants satisfy this operation.
unsafe impl Send for KjException {}

impl Display for KjException {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str(self.what())
    }
}

impl KjException {
    /// Allocate new kj::Exception instance.
    pub(crate) fn new(
        exception_type: repr::KjExceptionType,
        msg: &str,
        file: &str,
        line: u32,
        details: Option<&Vec<(u64, Vec<u8>)>>,
    ) -> Self {
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        let exception = unsafe {
            match details {
                Some(details_vec) if !details_vec.is_empty() => {
                    // Convert details to C-compatible format
                    let c_details: Vec<repr::KjExceptionDetail> = details_vec
                        .iter()
                        .map(|(type_id, data)| repr::KjExceptionDetail {
                            type_id: *type_id,
                            data_len: data.len(),
                            data_ptr: data.as_ptr(),
                        })
                        .collect();

                    repr::kj_exception_new(
                        exception_type as i32,
                        msg.as_ptr(),
                        msg.len(),
                        file.as_ptr(),
                        file.len(),
                        line.try_into().unwrap_or_default(),
                        c_details.as_ptr(),
                        c_details.len(),
                    )
                }
                _ => repr::kj_exception_new(
                    exception_type as i32,
                    msg.as_ptr(),
                    msg.len(),
                    file.as_ptr(),
                    file.len(),
                    line.try_into().unwrap_or_default(),
                    core::ptr::null(),
                    0,
                ),
            }
        };
        Self {
            err: NonNull::new(exception).expect("can't allocate new kj::Exception"),
        }
    }

    /// Returns the exception description, up to its first NUL byte, or a placeholder if that part
    /// isn't UTF-8. [`Self::description_bytes`] returns all of it.
    pub fn what(&self) -> &str {
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        let description = unsafe { repr::kj_exception_get_description(self.err.as_ptr()) };
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        unsafe {
            CStr::from_ptr(description)
                .to_str()
                .unwrap_or("bad kj::Exception description")
        }
    }

    /// Returns the bytes of the exception description, all of them, embedded NUL bytes and bytes
    /// that aren't UTF-8 included.
    pub fn description_bytes(&self) -> &[u8] {
        let mut len = 0;
        // Safety: `self.err` is a live `kj::Exception*` that `self` owns, and the shim only
        // writes `len`.
        let ptr =
            unsafe { repr::kj_exception_get_description_bytes(self.err.as_ptr(), &raw mut len) };
        if len == 0 {
            return &[];
        }
        // Safety: the bytes belong to the description, which lives as long as the exception does
        // and changes only through `set_description()`, which takes `&mut self` and so can't run
        // while the returned slice borrows `self`.
        unsafe { core::slice::from_raw_parts(ptr, len) }
    }

    /// Returns the exception type.
    pub fn r#type(&self) -> repr::KjExceptionType {
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        let type_value = unsafe { repr::kj_exception_get_type(self.err.as_ptr()) };
        match type_value {
            1 => repr::KjExceptionType::Overloaded,
            2 => repr::KjExceptionType::Disconnected,
            3 => repr::KjExceptionType::Unimplemented,
            _ => repr::KjExceptionType::Failed,
        }
    }

    /// Returns the exception details.
    pub fn details(&self) -> Option<Vec<(u64, Vec<u8>)>> {
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        let count = unsafe { repr::kj_exception_get_details_count(self.err.as_ptr()) };
        if count == 0 {
            return None;
        }

        let mut c_details: Vec<repr::KjExceptionDetail> = Vec::with_capacity(count);
        c_details.resize(
            count,
            repr::KjExceptionDetail {
                type_id: 0,
                data_len: 0,
                data_ptr: core::ptr::null(),
            },
        );

        // Safety: the bridge representation and ownership invariants satisfy this operation.
        unsafe {
            repr::kj_exception_get_details(self.err.as_ptr(), c_details.as_mut_ptr(), count);
        }

        let mut result = Vec::with_capacity(count);
        for detail in c_details {
            // An empty kj::Array has a null data pointer, which from_raw_parts rejects even when
            // the length is zero.
            let data = if detail.data_len == 0 {
                Vec::new()
            } else {
                // Safety: the bridge representation and ownership invariants satisfy this
                // operation.
                unsafe { core::slice::from_raw_parts(detail.data_ptr, detail.data_len).to_vec() }
            };
            result.push((detail.type_id, data));
        }

        Some(result)
    }

    /// Returns the value of the detail `type_id`, if the exception has one, without copying it.
    pub fn detail(&self, type_id: u64) -> Option<&[u8]> {
        let mut ptr = core::ptr::null();
        let mut len = 0;
        // Safety: `self.err` is a live `kj::Exception*` that `self` owns, and the shim only
        // writes `ptr` and `len`.
        let found = unsafe {
            repr::kj_exception_get_detail(self.err.as_ptr(), type_id, &raw mut ptr, &raw mut len)
        };
        if !found {
            return None;
        }
        // An empty kj::Array has a null data pointer, which from_raw_parts rejects even when the
        // length is zero.
        if len == 0 {
            return Some(&[]);
        }
        // Safety: the bytes belong to the detail, which lives as long as the exception does and
        // changes only through `set_detail()`, which takes `&mut self` and so can't run while the
        // returned slice borrows `self`.
        Some(unsafe { core::slice::from_raw_parts(ptr, len) })
    }

    /// Sets the detail `type_id` to `value`, replacing any detail with that id, with
    /// `kj::Exception::setDetail()`. Everything else the exception holds is kept: its context,
    /// remote trace and stack trace included.
    pub fn set_detail(&mut self, type_id: u64, value: &[u8]) {
        // Safety: `self.err` is a live `kj::Exception*` that `self` owns, and the shim copies
        // `value` before returning.
        unsafe {
            repr::kj_exception_set_detail(self.err.as_ptr(), type_id, value.as_ptr(), value.len());
        }
    }

    /// Replaces the description with `description`, with `kj::Exception::setDescription()`, as
    /// C++ does to annotate an exception it passes on. Everything else the exception holds is
    /// kept: its type, location, details, context, remote trace and stack trace. The description
    /// may hold any bytes, as a `kj::Exception`'s may.
    pub fn set_description(&mut self, description: impl AsRef<[u8]>) {
        let description = description.as_ref();
        // Safety: `self.err` is a live `kj::Exception*` that `self` owns, and the shim copies
        // `description` before returning. No borrow of the old description can be alive, as
        // `what()` and `description_bytes()` borrow `self`.
        unsafe {
            repr::kj_exception_set_description(
                self.err.as_ptr(),
                description.as_ptr(),
                description.len(),
            );
        }
    }

    /// Consumes the exception, returning the raw pointer.
    /// # Safety
    /// The caller must ensure that the returned pointer is eventually dropped.
    pub unsafe fn into_raw(self) -> NonNull<repr::KjException> {
        ManuallyDrop::new(self).err
    }

    /// File name where the exception was thrown.
    pub fn file(&self) -> &CStr {
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        unsafe { CStr::from_ptr(repr::kj_exception_get_file(self.err.as_ptr())) }
    }

    /// Line number where the exception was thrown.
    pub fn line(&self) -> i32 {
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        unsafe { repr::kj_exception_get_line(self.err.as_ptr()) }
    }
}

/// Copies the `kj::Exception` with `kj::Exception::clone()`, which keeps everything it holds:
/// context, remote trace and stack trace included.
impl Clone for KjException {
    fn clone(&self) -> Self {
        // Safety: `self.err` is a live `kj::Exception*` that `self` owns.
        let exception = unsafe { repr::kj_exception_clone(self.err.as_ptr()) };
        Self {
            err: NonNull::new(exception).expect("can't allocate new kj::Exception"),
        }
    }
}

impl Drop for KjException {
    fn drop(&mut self) {
        // Safety: the bridge representation and ownership invariants satisfy this operation.
        unsafe { repr::kj_exception_drop_in_place(self.err.as_ptr()) }
    }
}

/// Trait for converting a Rust error object into a `kj::Exception`.
pub trait IntoKjException {
    /// Convert this error into a `kj::Exception` pointer.
    /// File and line should be used if the error doesn't capture them.
    /// The returned output must be new-allocated.
    fn into_kj_exception(self, file: &str, line: u32) -> KjException;
}

impl<T: core::error::Error> IntoKjException for T {
    fn into_kj_exception(self, file: &str, line: u32) -> KjException {
        let msg = self.to_string();
        KjException::new(repr::KjExceptionType::Failed, &msg, file, line, None)
    }
}

/// A `KjException` is already the `kj::Exception` it stands for, so a bridge function that fails
/// with one, or a bridge future that resolves to one, hands C++ that exception as it is, with its
/// stack trace and everything else C++ recorded in it. `KjException` is therefore not a
/// [`std::error::Error`], which would make it convert as any other error does, as a new `FAILED`
/// exception with only its description.
impl IntoKjException for KjException {
    fn into_kj_exception(self, _file: &str, _line: u32) -> KjException {
        self
    }
}

/// Error type to be converted into kj::Exception preserving all details.
#[derive(Debug, PartialEq, Eq, Clone, Hash)]
pub struct KjError {
    description: String,
    exception_type: repr::KjExceptionType,
    file: Option<String>,
    line: Option<u32>,
    details: Option<Vec<(u64, Vec<u8>)>>,
}

impl KjError {
    /// Creates a new `KjError` with the given exception type and description.
    pub fn new(exception_type: repr::KjExceptionType, description: String) -> Self {
        Self {
            description,
            exception_type,
            file: None,
            line: None,
            details: None,
        }
    }

    /// Adds exception details to this error.
    #[must_use]
    pub fn with_details(mut self, details: Vec<(u64, Vec<u8>)>) -> Self {
        self.details = Some(details);
        self
    }

    /// Adds source location information to this error.
    #[must_use]
    pub fn with_location(mut self, file: String, line: u32) -> Self {
        self.file = Some(file);
        self.line = Some(line);
        self
    }

    /// Returns a description of the error.
    pub fn description(&self) -> &str {
        &self.description
    }

    /// Returns the exception type.
    pub fn exception_type(&self) -> repr::KjExceptionType {
        self.exception_type
    }

    /// Returns the source file if available.
    pub fn file(&self) -> Option<&str> {
        self.file.as_deref()
    }

    /// Returns the line number if available.
    pub fn line(&self) -> Option<u32> {
        self.line
    }

    /// Returns the exception details if available.
    pub fn details(&self) -> Option<&Vec<(u64, Vec<u8>)>> {
        self.details.as_ref()
    }
}

impl IntoKjException for KjError {
    fn into_kj_exception(self, file: &str, line: u32) -> KjException {
        let msg = self.description.clone();
        let exception_type = self.exception_type;
        let file = self.file.as_deref().unwrap_or(file);
        let line = self.line.unwrap_or(line);
        let details = self.details.as_ref();

        KjException::new(exception_type, &msg, file, line, details)
    }
}

impl From<KjError> for KjException {
    /// Creates the `kj::Exception` for `error`, with its type, description, location and
    /// details. An error without a location gets the location of the caller of `from`.
    #[track_caller]
    fn from(error: KjError) -> Self {
        let location = core::panic::Location::caller();
        error.into_kj_exception(location.file(), location.line())
    }
}

/// Hands a `KjException` to C++, which takes over the `kj::Exception*`. Called by generated code.
pub fn kj_exception_into_raw(exception: KjException) -> *mut repr::KjException {
    ManuallyDrop::new(exception).err.as_ptr()
}

/// Takes over a `kj::Exception*` that C++ allocated with `new` and handed to Rust. Called by
/// generated code.
///
/// # Safety
///
/// `exception` must be a non-null `kj::Exception*` allocated with `new` that nothing else owns.
pub unsafe fn kj_exception_from_raw(exception: *mut repr::KjException) -> KjException {
    debug_assert!(
        !exception.is_null(),
        "C++ handed Rust a null kj::Exception*"
    );
    KjException {
        // Safety: the caller guarantees that the pointer is non-null.
        err: unsafe { NonNull::new_unchecked(exception) },
    }
}

impl From<KjException> for KjError {
    fn from(value: KjException) -> Self {
        let mut error = Self::new(value.r#type(), value.to_string());

        if let Ok(file) = value.file().to_str() {
            error = error.with_location(
                String::from(file),
                value.line().try_into().unwrap_or_default(),
            );
        }

        if let Some(details) = value.details() {
            error = error.with_details(details);
        }

        error
    }
}

#[cfg(test)]
#[path = "exception-test.rs"]
mod tests;
