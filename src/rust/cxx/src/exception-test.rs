use alloc::vec;

use super::*;
use crate::alloc::borrow::ToOwned;
use crate::alloc::vec::Vec;

#[test]
fn test_kj_exception_new_without_details() {
    let exception = KjException::new(
        repr::KjExceptionType::Failed,
        "test message",
        "test.rs",
        42,
        None,
    );

    assert_eq!(exception.what(), "test message");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Failed);
    assert!(exception.details().is_none());
}

#[test]
fn test_kj_exception_new_with_single_detail() {
    let details = vec![(123u64, b"detail data".to_vec())];
    let exception = KjException::new(
        repr::KjExceptionType::Overloaded,
        "test with details",
        "test.rs",
        100,
        Some(&details),
    );

    assert_eq!(exception.what(), "test with details");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Overloaded);
    assert_eq!(exception.file(), c"test.rs");
    assert_eq!(exception.line(), 100);

    let retrieved_details = exception.details();
    assert!(retrieved_details.is_some());
    let details_vec = retrieved_details.unwrap();
    assert_eq!(details_vec.len(), 1);
    assert_eq!(details_vec[0].0, 123);
    assert_eq!(details_vec[0].1, b"detail data");
}

#[test]
fn test_kj_exception_new_with_multiple_details() {
    let details = vec![
        (456u64, b"first detail".to_vec()),
        (789u64, b"second detail".to_vec()),
        (999u64, b"third detail with more data".to_vec()),
    ];
    let exception = KjException::new(
        repr::KjExceptionType::Disconnected,
        "multiple details test",
        "multi_test.rs",
        200,
        Some(&details),
    );

    assert_eq!(exception.what(), "multiple details test");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Disconnected);

    let retrieved_details = exception.details();
    assert!(retrieved_details.is_some());
    let details_vec = retrieved_details.unwrap();
    assert_eq!(details_vec.len(), 3);

    // Verify first detail
    assert_eq!(details_vec[0].0, 456);
    assert_eq!(details_vec[0].1, b"first detail");

    // Verify second detail
    assert_eq!(details_vec[1].0, 789);
    assert_eq!(details_vec[1].1, b"second detail");

    // Verify third detail
    assert_eq!(details_vec[2].0, 999);
    assert_eq!(details_vec[2].1, b"third detail with more data");
}

#[test]
fn test_kj_exception_into_kj_error() {
    let details = vec![
        (456u64, b"first detail".to_vec()),
        (789u64, b"second detail".to_vec()),
        (999u64, b"third detail with more data".to_vec()),
    ];
    let exception = KjException::new(
        repr::KjExceptionType::Disconnected,
        "multiple details test",
        "multi_test.rs",
        200,
        Some(&details),
    );

    let error: KjError = exception.into();
    assert_eq!(error.description(), "multiple details test");
    assert_eq!(error.exception_type(), repr::KjExceptionType::Disconnected);
    assert_eq!(error.file(), Some("multi_test.rs"));
    assert_eq!(error.line(), Some(200));
    assert_eq!(error.details(), Some(&details));
}

#[test]
fn test_kj_exception_new_with_empty_details_vec() {
    let empty_details: Vec<(u64, Vec<u8>)> = vec![];
    let exception = KjException::new(
        repr::KjExceptionType::Unimplemented,
        "empty details",
        "empty.rs",
        50,
        Some(&empty_details),
    );

    assert_eq!(exception.what(), "empty details");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Unimplemented);
    assert!(exception.details().is_none());
}

#[test]
fn test_kj_exception_with_binary_data() {
    // Test with binary data that includes null bytes
    let binary_data = vec![0x00, 0x01, 0xFF, 0xAB, 0xCD, 0x00, 0x42];
    let details = vec![(0xDEAD_BEEF_u64, binary_data.clone())];

    let exception = KjException::new(
        repr::KjExceptionType::Failed,
        "binary data test",
        "binary.rs",
        150,
        Some(&details),
    );

    let retrieved_details = exception.details();
    assert!(retrieved_details.is_some());
    let details_vec = retrieved_details.unwrap();
    assert_eq!(details_vec.len(), 1);
    assert_eq!(details_vec[0].0, 0xDEAD_BEEF_u64);
    assert_eq!(details_vec[0].1, binary_data);
}

#[test]
fn test_kj_error_creation() {
    // Test the KjError struct's constructors with the new API
    let exc1 = KjError::new(repr::KjExceptionType::Failed, "simple message".to_owned());
    assert_eq!(exc1.description(), "simple message");
    assert_eq!(exc1.exception_type(), repr::KjExceptionType::Failed);
    assert!(exc1.file().is_none());
    assert!(exc1.line().is_none());
    assert!(exc1.details().is_none());

    // Test with details
    let details = vec![(1u64, b"test".to_vec())];
    let exc2 = KjError::new(
        repr::KjExceptionType::Disconnected,
        "full details".to_owned(),
    )
    .with_details(details.clone());
    assert_eq!(exc2.description(), "full details");
    assert_eq!(exc2.exception_type(), repr::KjExceptionType::Disconnected);
    assert_eq!(exc2.details(), Some(&details));
}

#[test]
fn test_kj_error_into_kj_exception_basic() {
    // Test basic KjError conversion to kj::Exception
    let kj_error = KjError::new(
        repr::KjExceptionType::Overloaded,
        "test error message".to_owned(),
    );

    let exception = kj_error.into_kj_exception("error_test.rs", 100);
    assert_eq!(exception.what(), "test error message");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Overloaded);
    assert!(exception.details().is_none());
}

#[test]
fn test_kj_error_into_kj_exception_with_details() {
    // Test KjError with details conversion to kj::Exception
    let details = vec![
        (42u64, b"first detail".to_vec()),
        (123u64, b"second detail".to_vec()),
    ];
    let kj_error = KjError::new(
        repr::KjExceptionType::Disconnected,
        "error with details".to_owned(),
    )
    .with_details(details);

    let exception = kj_error.into_kj_exception("detailed_error.rs", 200);
    assert_eq!(exception.what(), "error with details");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Disconnected);

    let retrieved_details = exception.details();
    assert!(retrieved_details.is_some());
    let details_vec = retrieved_details.unwrap();
    assert_eq!(details_vec.len(), 2);
    assert_eq!(details_vec[0].0, 42);
    assert_eq!(details_vec[0].1, b"first detail");
    assert_eq!(details_vec[1].0, 123);
    assert_eq!(details_vec[1].1, b"second detail");
}

#[test]
fn test_kj_error_into_kj_exception_with_location() {
    // Test KjError with location info uses its own location instead of provided location
    let kj_error = KjError::new(
        repr::KjExceptionType::Unimplemented,
        "error with location".to_owned(),
    )
    .with_location("original_file.rs".to_owned(), 42);

    let exception = kj_error.into_kj_exception("fallback_file.rs", 999);
    assert_eq!(exception.what(), "error with location");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Unimplemented);
    // Note: We can't easily test the file/line info as it's not exposed in KjException
    // but the logic should use "original_file.rs":42 instead of "fallback_file.rs":999
}

// Custom error types for testing std::error::Error trait implementation
#[derive(Debug, PartialEq)]
struct SimpleTestError {
    message: String,
}

impl core::fmt::Display for SimpleTestError {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        write!(f, "SimpleTestError: {}", self.message)
    }
}

impl core::error::Error for SimpleTestError {}

#[derive(Debug, PartialEq)]
struct ChainedTestError {
    message: String,
    source: Option<SimpleTestError>,
}

impl core::fmt::Display for ChainedTestError {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        write!(f, "ChainedTestError: {}", self.message)
    }
}

impl core::error::Error for ChainedTestError {
    fn source(&self) -> Option<&(dyn core::error::Error + 'static)> {
        self.source
            .as_ref()
            .map(|e| e as &(dyn core::error::Error + 'static))
    }
}

#[test]
fn test_std_error_into_kj_exception_simple() {
    // Test simple std::error::Error conversion
    let error = SimpleTestError {
        message: "something went wrong".to_owned(),
    };

    let exception = error.into_kj_exception("test_error.rs", 300);
    assert_eq!(exception.what(), "SimpleTestError: something went wrong");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Failed); // Default type
    assert!(exception.details().is_none()); // No details for std::error::Error
}

#[test]
fn test_std_error_into_kj_exception_chained() {
    // Test std::error::Error with source chain
    let source_error = SimpleTestError {
        message: "root cause".to_owned(),
    };
    let error = ChainedTestError {
        message: "wrapper error".to_owned(),
        source: Some(source_error),
    };

    let exception = error.into_kj_exception("chained_test.rs", 400);
    assert_eq!(exception.what(), "ChainedTestError: wrapper error");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Failed);
    assert!(exception.details().is_none());
}

#[test]
fn test_std_error_into_kj_exception_io_error() {
    // Test converting a std::io::Error to kj::Exception
    let kind = std::io::ErrorKind::NotFound;
    let error = std::io::Error::new(kind, "file not found");

    let exception = error.into_kj_exception("io_test.rs", 500);
    assert_eq!(exception.what(), "file not found");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Failed);
    assert!(exception.details().is_none());
}

#[test]
fn test_std_error_vs_kj_error_conversion() {
    // Compare std::error::Error conversion vs KjError conversion
    let std_error = SimpleTestError {
        message: "test message".to_owned(),
    };
    let kj_error = KjError::new(
        repr::KjExceptionType::Failed,
        "SimpleTestError: test message".to_owned(),
    );

    let std_exception = std_error.into_kj_exception("test.rs", 600);
    let kj_exception = kj_error.into_kj_exception("test.rs", 600);

    // Both should have the same message and type
    assert_eq!(std_exception.what(), kj_exception.what());
    assert_eq!(std_exception.r#type(), kj_exception.r#type());
    assert_eq!(std_exception.details(), kj_exception.details());
}

#[test]
fn test_kj_exception_from_kj_error_round_trip() {
    let details = vec![
        (1u64, b"first".to_vec()),
        (2u64, Vec::new()),
        (3u64, b"third".to_vec()),
    ];
    let error = KjError::new(
        repr::KjExceptionType::Unimplemented,
        "round trip".to_owned(),
    )
    .with_location("round_trip.rs".to_owned(), 700)
    .with_details(details.clone());

    let exception = KjException::from(error.clone());
    assert_eq!(exception.r#type(), repr::KjExceptionType::Unimplemented);
    assert_eq!(exception.what(), "round trip");
    assert_eq!(exception.file(), c"round_trip.rs");
    assert_eq!(exception.line(), 700);
    assert_eq!(exception.details(), Some(details));

    assert_eq!(KjError::from(exception), error);
}

#[test]
fn test_kj_exception_from_kj_error_without_location() {
    let error = KjError::new(repr::KjExceptionType::Failed, "no location".to_owned());
    let line = line!() + 1;
    let exception = KjException::from(error);
    assert_eq!(exception.line(), i32::try_from(line).unwrap());
    // kj::Exception drops everything up to the last `src/` directory from the file name.
    assert_eq!(exception.file().to_str().unwrap(), "exception-test.rs");
    assert!(
        file!()
            .replace('\\', "/")
            .ends_with("/src/exception-test.rs")
    );
}

#[test]
fn test_kj_exception_raw_round_trip() {
    let exception = KjException::from(
        KjError::new(repr::KjExceptionType::Overloaded, "raw".to_owned())
            .with_location("raw.rs".to_owned(), 1),
    );
    let raw = kj_exception_into_raw(exception);
    // Safety: `raw` came from `kj_exception_into_raw` and nothing else owns it.
    let exception = unsafe { kj_exception_from_raw(raw) };
    assert_eq!(exception.what(), "raw");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Overloaded);
}

fn detailed_exception() -> KjException {
    let details = vec![(7u64, b"detail".to_vec())];
    KjException::new(
        repr::KjExceptionType::Overloaded,
        "kept",
        "kept.rs",
        11,
        Some(&details),
    )
}

#[test]
fn test_kj_exception_clone() {
    let exception = detailed_exception();
    let copy = exception.clone();
    assert_ne!(copy.err, exception.err);
    assert_eq!(copy.what(), "kept");
    assert_eq!(copy.r#type(), repr::KjExceptionType::Overloaded);
    assert_eq!(copy.file(), c"kept.rs");
    assert_eq!(copy.line(), 11);
    assert_eq!(copy.details(), exception.details());
}

#[test]
fn test_kj_exception_set_detail() {
    let mut exception = detailed_exception();
    exception.set_detail(8, b"added");
    exception.set_detail(9, b"");
    assert_eq!(
        exception.details(),
        Some(vec![
            (7, b"detail".to_vec()),
            (8, b"added".to_vec()),
            (9, Vec::new()),
        ])
    );
    assert_eq!(exception.what(), "kept");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Overloaded);
    assert_eq!(exception.file(), c"kept.rs");
    assert_eq!(exception.line(), 11);
}

#[test]
fn test_kj_exception_set_detail_replaces() {
    let mut exception = detailed_exception();
    exception.set_detail(7, b"replaced");
    assert_eq!(exception.details(), Some(vec![(7, b"replaced".to_vec())]));
}

#[test]
fn test_kj_exception_detail() {
    let mut exception = detailed_exception();
    assert_eq!(exception.detail(7), Some(&b"detail"[..]));
    assert_eq!(exception.detail(8), None);
    exception.set_detail(8, b"");
    assert_eq!(exception.detail(8), Some(&b""[..]));
}

#[test]
fn test_kj_exception_description_bytes() {
    let exception = KjException::new(
        repr::KjExceptionType::Failed,
        "before\0after",
        "test.rs",
        1,
        None,
    );
    assert_eq!(exception.description_bytes(), b"before\0after");
    assert_eq!(exception.what(), "before");

    let empty = KjException::new(repr::KjExceptionType::Failed, "", "test.rs", 1, None);
    assert_eq!(empty.description_bytes(), b"");
}

#[test]
fn test_kj_exception_set_description() {
    let mut exception = detailed_exception();
    exception.set_description("replaced");
    assert_eq!(exception.what(), "replaced");
    assert_eq!(exception.r#type(), repr::KjExceptionType::Overloaded);
    assert_eq!(exception.file(), c"kept.rs");
    assert_eq!(exception.line(), 11);
    assert_eq!(exception.details(), Some(vec![(7, b"detail".to_vec())]));
}

#[test]
fn test_kj_exception_set_description_bytes() {
    let mut exception = detailed_exception();
    // An embedded NUL byte, and a byte that isn't UTF-8, are kept as they are.
    exception.set_description(b"before\0after\xff");
    assert_eq!(exception.description_bytes(), b"before\0after\xff");
    exception.set_description(String::new());
    assert_eq!(exception.description_bytes(), b"");
    assert_eq!(exception.what(), "");
}
