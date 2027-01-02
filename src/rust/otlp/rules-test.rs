use super::*;
use crate::proto::any_value::Value;

fn with(pairs: &[(&str, Value)]) -> Attributes {
    let mut attributes = Attributes::default();
    for (key, value) in pairs {
        attributes.push(*key, value.clone());
    }
    attributes
}

fn string(value: &str) -> Value {
    Value::String(value.to_owned())
}

#[test]
fn kind_follows_the_trigger_for_the_root_and_the_name_for_children() {
    let timer = with(&[("faas.trigger", string("timer"))]);
    let http = with(&[("faas.trigger", string("http"))]);
    assert_eq!(span_kind("scheduled", &timer, true), SpanKind::Consumer);
    assert_eq!(span_kind("GET", &http, true), SpanKind::Server);
    assert_eq!(
        span_kind("GET", &Attributes::default(), true),
        SpanKind::Server
    );
    // The trigger only matters on the root.
    assert_eq!(span_kind("fetch", &timer, false), SpanKind::Client);
    assert_eq!(span_kind("queue_send", &http, false), SpanKind::Producer);
    assert_eq!(
        span_kind("durable_object_storage_setAlarm", &http, false),
        SpanKind::Producer
    );
}

#[test]
fn error_type_is_derived_from_outcome_and_status_code() {
    let status = |code| with(&[("http.response.status_code", Value::Int(code))]);
    assert_eq!(
        derived_error_type(&status(404), false).as_deref(),
        Some("404")
    );
    assert_eq!(derived_error_type(&status(399), false), None);
    // A 4xx from the worker itself is the worker's answer, not its failure.
    assert_eq!(derived_error_type(&status(404), true), None);
    assert_eq!(
        derived_error_type(&status(503), true).as_deref(),
        Some("503")
    );

    let outcome = |outcome| {
        with(&[
            ("cloudflare.outcome", string(outcome)),
            ("http.response.status_code", Value::Int(500)),
        ])
    };
    assert_eq!(
        derived_error_type(&outcome("exceededCpu"), true).as_deref(),
        Some("exceededCpu")
    );
    assert_eq!(
        derived_error_type(&outcome("ok"), true).as_deref(),
        Some("500")
    );
    // The outcome belongs to the root.
    assert_eq!(
        derived_error_type(&with(&[("cloudflare.outcome", string("exception"))]), false),
        None
    );
}

#[test]
fn redaction_cuts_the_query_from_url_full_and_drops_url_query() {
    let mut attributes = with(&[
        (
            "url.full",
            string("https://user:pass@example.com:8443/p?secret=1#f"),
        ),
        ("url.path", string("/p")),
        ("url.query", string("secret=1")),
    ]);
    redact_url_query(&mut attributes);
    // The credentials and the fragment go with the query. Nothing else changes.
    assert_eq!(
        attributes,
        with(&[
            ("url.full", string("https://example.com:8443/p")),
            ("url.path", string("/p")),
        ])
    );
}

#[test]
fn redaction_cuts_the_query_of_a_url_that_is_not_absolute() {
    for (url, redacted) in [
        ("/relative/path?secret=1#f", "/relative/path"),
        ("not a url?secret=1?2", "not a url"),
        ("?secret=1", ""),
    ] {
        let mut attributes = with(&[("url.full", string(url))]);
        redact_url_query(&mut attributes);
        assert_eq!(attributes, with(&[("url.full", string(redacted))]), "{url}");
    }
}

#[test]
fn redaction_leaves_a_url_full_without_a_query_alone() {
    for url in [
        "https://user:pass@example.com/p#f",
        "https://example.com/p?",
        "http://[::1]",
        // Not absolute URLs, so not parsed.
        "/relative/path",
        "not a url",
    ] {
        let mut attributes = with(&[("url.full", string(url)), ("url.query", string("q=1"))]);
        redact_url_query(&mut attributes);
        // url.query is dropped whatever url.full is.
        assert_eq!(attributes, with(&[("url.full", string(url))]), "{url}");
    }

    let mut attributes = with(&[("url.full", Value::Int(1)), ("url.query", string("q=1"))]);
    redact_url_query(&mut attributes);
    assert_eq!(attributes, with(&[("url.full", Value::Int(1))]));

    let mut attributes = with(&[("url.query", string("q=1")), ("other", string("kept"))]);
    redact_url_query(&mut attributes);
    assert_eq!(attributes, with(&[("other", string("kept"))]));
}
