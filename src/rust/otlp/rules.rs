// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! What a span's name and attributes imply for its OTLP form: its kind, an error status the
//! worker did not set itself, and its URL once the query is redacted.

use ada_url::Url;

use crate::attributes::Attributes;
use crate::proto::SpanKind;

/// The root span is `Server`, or `Consumer` when the invocation was triggered by a timer, a queue
/// or an email. Every other span describes an outgoing operation: `Producer` for the ones that
/// enqueue work, `Client` otherwise.
pub fn span_kind(name: &str, attributes: &Attributes, is_root: bool) -> SpanKind {
    if is_root {
        match attributes.string("faas.trigger") {
            Some("timer" | "pubsub" | "email") => SpanKind::Consumer,
            _ => SpanKind::Server,
        }
    } else if matches!(name, "queue_send" | "durable_object_storage_setAlarm") {
        SpanKind::Producer
    } else {
        SpanKind::Client
    }
}

/// The `error.type` of a span whose attributes alone make it an error: a root span whose
/// `cloudflare.outcome` is not `ok` or whose response status is 5xx, and any other span whose
/// response status is 4xx or 5xx.
pub fn derived_error_type(attributes: &Attributes, is_root: bool) -> Option<String> {
    let status_code = attributes.int("http.response.status_code").unwrap_or(0);
    if is_root {
        if let Some(outcome) = attributes
            .string("cloudflare.outcome")
            .filter(|o| *o != "ok")
        {
            return Some(outcome.to_owned());
        }
        (status_code >= 500).then(|| status_code.to_string())
    } else {
        (status_code >= 400).then(|| status_code.to_string())
    }
}

/// Cuts the query from `url.full`, and with it the fragment and any credentials, and drops
/// `url.query`. A `url.full` that is not an absolute URL, such as the relative URL of a legacy
/// Durable Object request, is cut at its first `?`. One that is absent or has no query stays as it
/// is.
pub fn redact_url_query(attributes: &mut Attributes) {
    attributes.remove("url.query");
    let Some(full) = attributes.string("url.full") else {
        return;
    };
    let Ok(url) = Url::parse(full, None) else {
        if let Some((before_query, _)) = full.split_once('?') {
            let redacted = before_query.to_owned();
            attributes.set("url.full", redacted);
        }
        return;
    };
    if url.search().trim_start_matches('?').is_empty() {
        return;
    }
    let scheme = url.protocol().trim_end_matches(':');
    let redacted = format!("{scheme}://{}{}", url.host(), url.pathname());
    attributes.set("url.full", redacted);
}

#[cfg(test)]
#[path = "rules-test.rs"]
mod tests;
