use std::time::UNIX_EPOCH;

use super::*;

#[test]
fn test_unix_epoch() {
    let epoch = KjDate::unix_epoch();
    assert_eq!(epoch.nanoseconds(), 0);
}

#[test]
fn test_from() {
    let date = KjDate::from(1_000_000_000);
    assert_eq!(date.nanoseconds(), 1_000_000_000);
}

#[test]
fn test_ordering() {
    let earlier = KjDate::from(1000);
    let later = KjDate::from(2000);
    assert!(earlier < later);
}

#[test]
fn test_default() {
    let default_date = KjDate::default();
    assert_eq!(default_date, KjDate::unix_epoch());
}

#[test]
fn test_system_time_conversion() {
    let date = KjDate::from(1_000_000_000);
    let system_time: SystemTime = date.into();
    let converted_back = KjDate::from(system_time);
    assert_eq!(date, converted_back);
}

/// The nanoseconds a round trip through `SystemTime` keeps: on Windows a `SystemTime` counts
/// 100 ns intervals, rounding toward the epoch.
fn representable(ns: i64) -> i64 {
    if cfg!(windows) { ns / 100 * 100 } else { ns }
}

#[test]
fn test_system_time_conversion_around_the_epoch() {
    for ns in [0, 1, -1, 3_600_000_000_001, -3_599_999_999_999] {
        let time: SystemTime = KjDate::from(ns).into();
        assert_eq!(KjDate::from(time).nanoseconds(), representable(ns));
    }
    assert_eq!(
        SystemTime::from(KjDate::from(-1_500_000_000)),
        UNIX_EPOCH - Duration::from_millis(1_500)
    );
    assert_eq!(
        SystemTime::from(KjDate::from(2_000_000_001)),
        UNIX_EPOCH + Duration::new(2, 1)
    );
}

#[test]
fn test_system_time_conversion_at_the_ends_of_the_range() {
    // `i64::MIN` has no positive counterpart, so its distance from the epoch is taken unsigned.
    let one_more = Duration::from_nanos(1 << 63);
    assert_eq!(
        SystemTime::from(KjDate::from(i64::MIN)),
        UNIX_EPOCH - one_more
    );
    assert_eq!(
        SystemTime::from(KjDate::from(i64::MAX)),
        UNIX_EPOCH + Duration::from_nanos(i64::MAX.unsigned_abs())
    );
    // About 317 years: past the 292 years a `KjDate` holds either way, and within the range of
    // a Windows `SystemTime` (1601 to 30828).
    let far = Duration::from_secs(10_000_000_000);
    assert_eq!(KjDate::from(UNIX_EPOCH + far).nanoseconds(), i64::MAX);
    assert_eq!(KjDate::from(UNIX_EPOCH - far).nanoseconds(), -i64::MAX);
}
