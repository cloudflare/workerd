// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The OpenTelemetry environment variables (`TracingOptions` in workerd.capnp).
//!
//! The command line (cli/config.rs) reads them and writes what they set into the config, so
//! that the server is driven by its config alone.

use percent_encoding::percent_decode_str;
use url::Url;

/// `OTEL_EXPORTER_OTLP_ENDPOINT` and its companions.
pub struct Collector {
    pub url: Url,
    pub headers: Vec<(String, String)>,
    /// `OTEL_EXPORTER_OTLP_PROTOCOL=http/json`.
    pub json: bool,
    pub sample_ratio: f64,
}

impl Collector {
    /// `None` when `OTEL_EXPORTER_OTLP_ENDPOINT` is unset; `Err` says which variable is wrong.
    /// `get` reads an environment variable.
    pub fn read(get: impl Fn(&str) -> Option<String>) -> Result<Option<Self>, String> {
        let var = |name: &str| get(name).filter(|v| !v.is_empty());
        let Some(text) = var(ENDPOINT) else {
            return Ok(None);
        };
        let bad =
            || format!("{ENDPOINT}={text}: expected an http(s) URL with no query or fragment");
        let url = Url::parse(&text).map_err(|_| bad())?;
        if !matches!(url.scheme(), "http" | "https")
            || url.host_str().is_none()
            || url.query().is_some()
            || url.fragment().is_some()
        {
            return Err(bad());
        }
        let headers =
            var("OTEL_EXPORTER_OTLP_HEADERS").map_or(Ok(Vec::new()), |list| headers(&list))?;
        let json = match var("OTEL_EXPORTER_OTLP_PROTOCOL").as_deref() {
            None | Some("http/protobuf") => false,
            Some("http/json") => true,
            Some(p) => {
                return Err(format!(
                    "OTEL_EXPORTER_OTLP_PROTOCOL={p}: expected http/protobuf or http/json"
                ));
            }
        };
        let sample_ratio = sample_ratio(&var)?;
        Ok(Some(Self {
            url,
            headers,
            json,
            sample_ratio,
        }))
    }
}

/// Sends traces and logs to the bundled telemetry Worker; read by the command line.
pub const WORKERD_OTEL: &str = "WORKERD_OTEL";
/// Names a collector.
pub const ENDPOINT: &str = "OTEL_EXPORTER_OTLP_ENDPOINT";

/// `OTEL_TRACES_SAMPLER_ARG`, a ratio from 0 to 1, or 1 when unset.
pub fn sample_ratio(var: &dyn Fn(&str) -> Option<String>) -> Result<f64, String> {
    const NAME: &str = "OTEL_TRACES_SAMPLER_ARG";
    var(NAME).map_or(Ok(1.0), |v| {
        v.parse()
            .ok()
            .filter(|r| (0.0..=1.0).contains(r))
            .ok_or_else(|| format!("{NAME}={v}: expected a ratio from 0 to 1"))
    })
}

/// `OTEL_EXPORTER_OTLP_HEADERS`: comma-separated `name=value`, values percent-encoded.
fn headers(list: &str) -> Result<Vec<(String, String)>, String> {
    list.split(',')
        .filter(|h| !h.trim().is_empty())
        .map(|h| {
            let (name, value) = h
                .split_once('=')
                .ok_or_else(|| format!("OTEL_EXPORTER_OTLP_HEADERS: {h}: expected name=value"))?;
            let value = percent_decode_str(value.trim()).decode_utf8_lossy();
            Ok((name.trim().to_owned(), value.into_owned()))
        })
        .collect()
}

#[cfg(test)]
#[path = "telemetry-test.rs"]
mod tests;
