// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! S3's dialect of the bucket client (`client.rs`).
//!
//! Requests are signed with `SigV4`, versions are `ETag`s, and preconditions
//! are `If-None-Match` and `If-Match`. S3, R2 and `MinIO` all accept the
//! client's path-style URLs; `aws_virtual_hosted_style_request=true` names
//! the bucket in the host instead, for stores that accept only that style.
//!
//! The keys that sign requests are, in this order of precedence: those of
//! the file `aws_credentials_file` names, reread when it changes; those the
//! options or the environment give; or, when neither does, temporary keys
//! from the container credentials endpoint that EKS Pod Identity or ECS
//! names in the environment (`aws_auth.rs`), replaced before they expire.

use std::cell::RefCell;
use std::path::PathBuf;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use crate::Error;
use crate::Result;
use crate::aws_auth;
use crate::aws_auth::Keys;
use crate::bucket::Guard;
use crate::bucket::Version;
use crate::client::Client;
use crate::client::Dialect;
use crate::client::Request;
use crate::client::code;
use crate::hex;
use crate::hmac_sha256;
use crate::http::Http;
use crate::http::HttpResponse;
use crate::sha256;

/// An S3 bucket's client.
pub type S3 = Client<SigV4>;

/// Signs requests with `SigV4`.
pub struct SigV4 {
    region: String,
    keys: KeySource,
}

/// Where the keys that sign requests come from.
enum KeySource {
    /// The options or the environment, or with `file` that file, reread
    /// when its modification time changes.
    Fixed {
        credentials: RefCell<Credentials>,
        file: Option<PathBuf>,
    },
    /// A container credentials endpoint.
    Container(aws_auth::Credentials),
}

/// Keys, and the modification time of the file they were read from.
#[derive(Clone, Default)]
struct Credentials {
    keys: Keys,
    modified: Option<SystemTime>,
}

impl Credentials {
    /// `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY` and `AWS_SESSION_TOKEN`
    /// lines, as an env file writes them.
    fn parse(text: &str, modified: Option<SystemTime>) -> Option<Self> {
        let mut keys = Keys::default();
        for line in text.lines() {
            let line = line.trim().trim_start_matches("export ");
            let Some((name, value)) = line.split_once('=') else {
                continue;
            };
            let value = value.trim().trim_matches(['\'', '"']).to_owned();
            match name.trim() {
                "AWS_ACCESS_KEY_ID" => keys.key_id = value,
                "AWS_SECRET_ACCESS_KEY" => keys.secret = value,
                "AWS_SESSION_TOKEN" => keys.token = Some(value),
                _ => {}
            }
        }
        (!keys.key_id.is_empty() && !keys.secret.is_empty()).then_some(Self { keys, modified })
    }
}

/// The error codes with which S3 refuses the keys a request was signed
/// with, rather than the request: keys that expired or were replaced. S3
/// answers the first three with a 400, the last with a 403. The answer to a
/// HEAD has no body, so no code: a HEAD refused this way fails, and the next
/// call that is refused with a code drops the keys.
const REFUSED_KEYS: [&str; 4] = [
    "ExpiredToken",
    "InvalidToken",
    "TokenRefreshRequired",
    "InvalidAccessKeyId",
];

impl S3 {
    /// `url` is `s3://<bucket>/<prefix>`; answers the client and the prefix.
    /// Options are `aws_endpoint`, `aws_region`, `aws_access_key_id`,
    /// `aws_secret_access_key` and `aws_token`, or in place of the last three
    /// `aws_credentials_file`, so that rotating short-lived credentials
    /// needs no restart; and `aws_virtual_hosted_style_request`, `true` or
    /// `false` (the default), for virtual-hosted-style URLs. Each defaults to
    /// its AWS environment variable (`AWS_ENDPOINT_URL`, `AWS_SESSION_TOKEN`,
    /// else upper-cased). Without keys or a file, the keys come from a
    /// container credentials endpoint (`aws_auth.rs`).
    pub fn new(url: &str, options: &[(String, String)]) -> Result<(Self, String)> {
        Self::with_env(url, options, &|name| std::env::var(name).ok())
    }

    /// As `new`, with `env` for the environment.
    pub(crate) fn with_env(
        url: &str,
        options: &[(String, String)],
        env: &dyn Fn(&str) -> Option<String>,
    ) -> Result<(Self, String)> {
        let rest = url
            .strip_prefix("s3://")
            .ok_or_else(|| Error::Config(format!("{url}: expected s3://<bucket>/<prefix>")))?;
        let (bucket, prefix) = rest.split_once('/').unwrap_or((rest, ""));
        // An option missing from the config falls back to the environment
        // variable the AWS tools read. An empty one is missing, as the AWS
        // tools take it.
        let option = |name: &str| {
            let var = match name {
                "aws_endpoint" => "AWS_ENDPOINT_URL".to_owned(),
                "aws_token" => "AWS_SESSION_TOKEN".to_owned(),
                _ => name.to_uppercase(),
            };
            options
                .iter()
                .find(|(key, _)| key == name)
                .map(|(_, value)| value.clone())
                .or_else(|| env(&var))
                .filter(|value| !value.is_empty())
        };
        let required = |name: &str| {
            option(name).ok_or_else(|| {
                let var = name.to_uppercase();
                Error::Config(format!("set {name} or {var}"))
            })
        };
        let region = option("aws_region").unwrap_or_else(|| "us-east-1".into());
        let endpoint =
            option("aws_endpoint").unwrap_or_else(|| format!("https://s3.{region}.amazonaws.com"));
        // The name Rust's `object_store` reads, with its values.
        let virtual_hosted = match option("aws_virtual_hosted_style_request") {
            None => false,
            Some(value) if value.eq_ignore_ascii_case("true") => true,
            Some(value) if value.eq_ignore_ascii_case("false") => false,
            Some(value) => {
                return Err(Error::Config(format!(
                    "aws_virtual_hosted_style_request={value}: expected true or false"
                )));
            }
        };
        if virtual_hosted && bucket.is_empty() {
            return Err(Error::Config(format!(
                "{url}: a virtual-hosted bucket needs a name"
            )));
        }
        let http = Http::new().map_err(|e| Error::Config(e.to_string()))?;
        let fixed = |credentials, file| KeySource::Fixed {
            credentials: RefCell::new(credentials),
            file,
        };
        let keys = if let Some(path) = option("aws_credentials_file").map(PathBuf::from) {
            let credentials = read_credentials(&path)
                .ok_or_else(|| Error::Config(format!("{}: no credentials", path.display())))?;
            fixed(credentials, Some(path))
        } else if let Some(key_id) = option("aws_access_key_id") {
            let keys = Keys {
                key_id,
                secret: required("aws_secret_access_key")?,
                token: option("aws_token"),
            };
            fixed(
                Credentials {
                    keys,
                    modified: None,
                },
                None,
            )
        } else if let Some(source) = aws_auth::Source::from_env(env)? {
            KeySource::Container(aws_auth::Credentials::new(source, http.clone()))
        } else {
            return Err(Error::Config(
                "set aws_access_key_id and aws_secret_access_key or aws_credentials_file, or \
                 their environment variables, or run on EKS with a Pod Identity association or \
                 on ECS with a task role"
                    .into(),
            ));
        };
        let signer = SigV4 { region, keys };
        let client = Self::with_dialect(signer, http, &endpoint, bucket);
        let client = if virtual_hosted {
            client.virtual_hosted()
        } else {
            client
        };
        Ok((client, prefix.to_owned()))
    }
}

impl Dialect for SigV4 {
    const METADATA: &'static str = "x-amz-meta-";
    const VERSION: &'static str = "ETag";

    fn version(response: &HttpResponse) -> &str {
        &response.etag
    }

    fn precondition(guard: &Guard) -> std::result::Result<(String, String), String> {
        Ok(match guard {
            Guard::Absent => ("if-none-match".into(), "*".into()),
            Guard::Match(Version(etag)) => ("if-match".into(), etag.clone()),
        })
    }

    /// Answers the access key of temporary keys, for `refused`.
    async fn authorize(&self, request: &mut Request<'_>) -> Result<Option<String>> {
        match &self.keys {
            KeySource::Fixed { credentials, file } => {
                refresh(credentials, file.as_deref());
                let keys = credentials.borrow().keys.clone();
                sign(request, &keys, &self.region, SystemTime::now());
                Ok(None)
            }
            KeySource::Container(container) => {
                // The first keys may take seconds: the signature's time is
                // when they are had.
                let keys = container.token().await?;
                sign(request, &keys, &self.region, SystemTime::now());
                Ok(Some(keys.key_id))
            }
        }
    }

    fn refuses_credential(response: &HttpResponse) -> bool {
        match response.status {
            401 => true,
            400 | 403 => REFUSED_KEYS.contains(&code(response).as_str()),
            _ => false,
        }
    }

    fn refused(&self, key_id: &str) -> bool {
        match &self.keys {
            KeySource::Container(container) => container.forget(key_id),
            KeySource::Fixed { .. } => false,
        }
    }
}

/// Signs `request` at `now`: adds its `host`, `x-amz-*` and `authorization`
/// headers. Every `x-amz-*` header is signed, as `SigV4` requires, the
/// metadata ones included.
fn sign(request: &mut Request<'_>, keys: &Keys, region: &str, now: SystemTime) {
    let Request {
        method,
        host,
        path,
        query,
        ..
    } = *request;
    let (date, time) = amz_date(now);
    // The payload is not hashed: TLS protects it, and hashing would mean a
    // second pass over every LTX file.
    let mut added = vec![
        ("host".to_owned(), host.to_owned()),
        (
            "x-amz-content-sha256".to_owned(),
            "UNSIGNED-PAYLOAD".to_owned(),
        ),
        ("x-amz-date".to_owned(), time.clone()),
    ];
    if let Some(token) = &keys.token {
        added.push(("x-amz-security-token".to_owned(), token.clone()));
    }
    let amz = request.headers.iter().filter_map(|(name, value)| {
        let name = name.to_ascii_lowercase();
        // A canonical value is trimmed, its runs of spaces one space.
        let value = value.split(' ').filter(|w| !w.is_empty());
        name.starts_with("x-amz-")
            .then(|| (name, value.collect::<Vec<_>>().join(" ")))
    });
    let mut signed: Vec<_> = amz.chain(added.iter().cloned()).collect();
    signed.sort();
    let names = signed
        .iter()
        .map(|(name, _)| name.as_str())
        .collect::<Vec<_>>()
        .join(";");
    let canonical = format!(
        "{method}\n{path}\n{query}\n{}\n{names}\nUNSIGNED-PAYLOAD",
        signed.iter().fold(String::new(), |out, (name, value)| out
            + name
            + ":"
            + value
            + "\n"),
    );
    let scope = format!("{date}/{region}/s3/aws4_request");
    let to_sign = format!(
        "AWS4-HMAC-SHA256\n{time}\n{scope}\n{}",
        hex(&sha256(canonical.as_bytes()))
    );
    let mut signing = format!("AWS4{}", keys.secret).into_bytes();
    for part in [date.as_str(), region, "s3", "aws4_request"] {
        signing = hmac_sha256(&signing, part.as_bytes());
    }
    let signature = hex(&hmac_sha256(&signing, to_sign.as_bytes()));
    request.headers.extend(added);
    request.headers.push((
        "authorization".into(),
        format!(
            "AWS4-HMAC-SHA256 Credential={}/{scope}, SignedHeaders={names}, Signature={signature}",
            keys.key_id
        ),
    ));
}

/// Rereads the credentials file `file`, if any, if it changed. A file caught
/// mid-write or emptied keeps the credentials in use.
fn refresh(credentials: &RefCell<Credentials>, file: Option<&std::path::Path>) {
    let Some(path) = file else {
        return;
    };
    let modified = std::fs::metadata(path).and_then(|m| m.modified()).ok();
    if modified.is_none() || modified == credentials.borrow().modified {
        return;
    }
    if let Some(read) = read_credentials(path) {
        *credentials.borrow_mut() = read;
    }
}

fn read_credentials(path: &std::path::Path) -> Option<Credentials> {
    let modified = std::fs::metadata(path).and_then(|m| m.modified()).ok();
    Credentials::parse(&std::fs::read_to_string(path).ok()?, modified)
}

/// Days since 1970-01-01 to a civil date (Howard Hinnant's algorithm).
fn civil(days: i64) -> (i64, u32, u32) {
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z.rem_euclid(146_097);
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = u32::try_from(doy - (153 * mp + 2) / 5 + 1).unwrap_or(1);
    let month = u32::try_from(if mp < 10 { mp + 3 } else { mp - 9 }).unwrap_or(1);
    (yoe + era * 400 + i64::from(month <= 2), month, day)
}

/// `(YYYYMMDD, YYYYMMDDTHHMMSSZ)`.
fn amz_date(now: SystemTime) -> (String, String) {
    let secs =
        i64::try_from(now.duration_since(UNIX_EPOCH).unwrap_or_default().as_secs()).unwrap_or(0);
    let (year, month, day) = civil(secs.div_euclid(86_400));
    let s = secs.rem_euclid(86_400);
    let date = format!("{year:04}{month:02}{day:02}");
    let time = format!("{date}T{:02}{:02}{:02}Z", s / 3600, s % 3600 / 60, s % 60);
    (date, time)
}

/// Unix milliseconds as Go's `time.RFC3339Nano` prints them: trailing zeros
/// of the fraction dropped, and no fraction at all when it is zero.
pub fn format_rfc3339_nano(unix_millis: i64) -> String {
    let millis = unix_millis.max(0);
    let secs = millis / 1000;
    let (year, month, day) = civil(secs / 86_400);
    let s = secs % 86_400;
    let mut out = format!(
        "{year:04}-{month:02}-{day:02}T{:02}:{:02}:{:02}",
        s / 3600,
        s % 3600 / 60,
        s % 60
    );
    let fraction = millis % 1000;
    if fraction != 0 {
        let digits = format!("{fraction:03}");
        out = out + "." + digits.trim_end_matches('0');
    }
    out + "Z"
}

#[cfg(test)]
#[path = "s3-test.rs"]
mod tests;
