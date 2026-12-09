// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Azure Blob Storage: a cluster's bucket in a container (`az://`).
//!
//! Blob Storage's API is not S3's, so this is a `Store` of its own rather
//! than a dialect of the bucket client's (`client.rs`): a write names its
//! blob's type and answers 201, a delete answers 202, and a listing (List
//! Blobs) has a query and an XML of its own. Its requests go through the
//! bucket client all the same, which retries those refused under load,
//! bounds how long each takes and measures this node's clock against the
//! store's.
//!
//! Versions are `ETag`s, and preconditions are `If-None-Match` and
//! `If-Match`, both of which Put Blob applies. Blob Storage makes an `ETag`
//! for each write, not from the bytes written: one never comes back, as a
//! Cloud Storage generation does not.
//!
//! Requests are signed with the storage account's key (Shared Key). They go
//! to `https://<account>.blob.core.windows.net`, or to the endpoint
//! `azure_storage_endpoint` names: an emulator's holds the account in its
//! path, `http://127.0.0.1:10000/devstoreaccount1`.
//!
//! The calls R2 makes of an object (`Store::head` and those after it) are
//! not made here: the store refuses them, and so a `bucket` service on an
//! `az://` cluster answers them with an error. A metadata name is sent as
//! given, and Blob Storage refuses one that is not a C# identifier, such as
//! one with a `-`.

use std::fmt::Write;
use std::path::Path;
use std::time::SystemTime;

use base64::Engine;
use base64::engine::general_purpose::STANDARD;

use crate::Error;
use crate::Result;
use crate::bucket::Entry;
use crate::bucket::Guard;
use crate::bucket::Payload;
use crate::bucket::Store;
use crate::bucket::Version;
use crate::client::Client;
use crate::client::Dialect;
use crate::client::Request;
use crate::client::call_for;
use crate::client::elements;
use crate::client::failure;
use crate::client::http_date_ms;
use crate::client::none;
use crate::client::unescape;
use crate::client::unquote;
use crate::client::version;
use crate::client::written;
use crate::hmac_sha256;
use crate::http::Http;
use crate::http::HttpResponse;

/// The version of Blob Storage's API the requests are made in.
const API_VERSION: &str = "2021-08-06";

/// The options an `az://` bucket takes.
const ACCOUNT: &str = "azure_storage_account_name";
const KEY: &str = "azure_storage_account_key";
const ENDPOINT: &str = "azure_storage_endpoint";

/// A Blob Storage container's client.
pub struct Azure {
    client: Client<SharedKey>,
}

/// Signs requests with a storage account's key.
pub struct SharedKey {
    account: String,
    /// The account's key, decoded.
    key: Vec<u8>,
    /// The path of the endpoint, empty unless it is an emulator's: part of
    /// the resource a signature names.
    root: String,
}

impl Azure {
    /// `url` is `az://<container>/<prefix>`; answers the client and the
    /// prefix. Options are `azure_storage_account_name`,
    /// `azure_storage_account_key` and `azure_storage_endpoint`. Each
    /// defaults to its environment variable, the option's name in upper
    /// case, and the endpoint, without either, to
    /// `https://<account>.blob.core.windows.net`.
    pub fn new(url: &str, options: &[(String, String)]) -> Result<(Self, String)> {
        Self::with_env(url, options, &|name| std::env::var(name).ok())
    }

    /// As `new`, with `env` for the environment.
    pub(crate) fn with_env(
        url: &str,
        options: &[(String, String)],
        env: &dyn Fn(&str) -> Option<String>,
    ) -> Result<(Self, String)> {
        let (container, prefix) = parse_url(url)?;
        let known = |name: &str| [ACCOUNT, KEY, ENDPOINT].contains(&name);
        if let Some((name, _)) = options.iter().find(|(name, _)| !known(name)) {
            return Err(Error::Config(format!(
                "an az:// bucket takes no {name}: its bucketOptions are {ACCOUNT}, {KEY} and \
                 {ENDPOINT}"
            )));
        }
        // An option missing from the config falls back to its environment
        // variable, and an empty one is missing.
        let set = |value: &String| !value.is_empty();
        let option = |name: &str| {
            options
                .iter()
                .find(|(key, _)| key == name)
                .map(|(_, value)| value.clone())
                .filter(set)
                .or_else(|| env(&name.to_uppercase()).filter(set))
        };
        let required = |name: &str| {
            option(name)
                .ok_or_else(|| Error::Config(format!("set {name} or {}", name.to_uppercase())))
        };
        let account = required(ACCOUNT)?;
        // The account is part of a host name and of every signature.
        let named = |b: u8| b.is_ascii_lowercase() || b.is_ascii_digit();
        if !account.bytes().all(named) {
            return Err(Error::Config(format!(
                "{ACCOUNT}: expected a storage account's name, lower-case letters and digits"
            )));
        }
        let key = STANDARD
            .decode(required(KEY)?.trim())
            .map_err(|_| Error::Config(format!("{KEY}: expected a base64 account key")))?;
        let endpoint =
            option(ENDPOINT).unwrap_or_else(|| format!("https://{account}.blob.core.windows.net"));
        let root = endpoint_path(&endpoint)?;
        let http = Http::new().map_err(|e| Error::Config(e.to_string()))?;
        let signer = SharedKey { account, key, root };
        let client = Client::with_dialect(signer, http, &endpoint, &container);
        Ok((Self { client }, prefix))
    }
}

/// `az://<container>/<prefix>` as the container and the prefix.
fn parse_url(url: &str) -> Result<(String, String)> {
    let rest = url
        .strip_prefix("az://")
        .ok_or_else(|| Error::Config(format!("{url}: expected az://<container>/<prefix>")))?;
    let (container, prefix) = rest.split_once('/').unwrap_or((rest, ""));
    if container.is_empty() {
        return Err(Error::Config(format!(
            "{url}: expected a container name in az://<container>/<prefix>"
        )));
    }
    Ok((container.to_owned(), prefix.to_owned()))
}

/// The path of the endpoint `http[s]://<host>[:<port>][/<path>]`, without a
/// `/` at its end.
fn endpoint_path(endpoint: &str) -> Result<String> {
    let invalid = || {
        Error::Config(format!(
            "{ENDPOINT}: expected http[s]://<host>[:<port>][/<path>]"
        ))
    };
    let rest = endpoint
        .strip_prefix("https://")
        .or_else(|| endpoint.strip_prefix("http://"))
        .ok_or_else(invalid)?;
    let (host, path) = rest.split_once('/').unwrap_or((rest, ""));
    if host.is_empty() || rest.contains(['?', '#']) {
        return Err(invalid());
    }
    Ok(match path.trim_end_matches('/') {
        "" => String::new(),
        path => format!("/{path}"),
    })
}

impl Dialect for SharedKey {
    const METADATA: &'static str = "x-ms-meta-";
    const VERSION: &'static str = "ETag";
    /// A container's own path is `/<container>`.
    const BUCKET_SLASH: bool = false;

    fn version(response: &HttpResponse) -> &str {
        &response.etag
    }

    fn precondition(guard: &Guard) -> std::result::Result<(String, String), String> {
        match guard {
            Guard::Absent => Ok(("if-none-match".into(), "*".into())),
            Guard::Match(Version(etag)) if etag.is_empty() => {
                Err("an empty version is not an ETag".into())
            }
            Guard::Match(Version(etag)) => Ok(("if-match".into(), etag.clone())),
        }
    }

    /// The key does not change, so no request is sent again with another.
    fn authorize(&self, request: &mut Request<'_>) -> impl Future<Output = Result<Option<String>>> {
        sign(request, self, SystemTime::now());
        std::future::ready(Ok(None))
    }
}

/// Signs `request` at `now`: adds its `x-ms-date`, `x-ms-version` and
/// `authorization` headers.
fn sign(request: &mut Request<'_>, signer: &SharedKey, now: SystemTime) {
    let date = httpdate::fmt_http_date(now);
    request.headers.push(("x-ms-date".into(), date));
    request
        .headers
        .push(("x-ms-version".into(), API_VERSION.into()));
    let to_sign = string_to_sign(request, signer);
    let signature = STANDARD.encode(hmac_sha256(&signer.key, to_sign.as_bytes()));
    request.headers.push((
        "authorization".into(),
        format!("SharedKey {}:{signature}", signer.account),
    ));
}

/// What a Shared Key signature of `request` signs: the method, eleven
/// standard headers, every `x-ms-*` header, and the resource with its query.
fn string_to_sign(request: &Request<'_>, signer: &SharedKey) -> String {
    let header = |name: &str| {
        let found = request
            .headers
            .iter()
            .find(|(n, _)| n.eq_ignore_ascii_case(name));
        found.map_or("", |(_, value)| value.as_str())
    };
    // The length of an empty body is signed as nothing, not as 0.
    let length = match request.length {
        0 => String::new(),
        length => length.to_string(),
    };
    let standard = [
        header("content-encoding"),
        header("content-language"),
        &length,
        header("content-md5"),
        header("content-type"),
        // The date, which `x-ms-date` carries instead.
        "",
        header("if-modified-since"),
        header("if-match"),
        header("if-none-match"),
        header("if-unmodified-since"),
        header("range"),
    ];
    let mut out = request.method.to_owned();
    for value in standard {
        let _ = write!(out, "\n{value}");
    }
    // A canonical header's name is in lower case and its value trimmed, as
    // it reaches the store.
    let mut ms: Vec<_> = request
        .headers
        .iter()
        .map(|(name, value)| (name.to_ascii_lowercase(), value.trim()))
        .filter(|(name, _)| name.starts_with("x-ms-"))
        .collect();
    ms.sort_unstable();
    for (name, value) in ms {
        let _ = write!(out, "\n{name}:{value}");
    }
    // The resource is the account, then the path as the request has it. An
    // emulator's endpoint has the account in its path, so that the resource
    // names it twice.
    let _ = write!(out, "\n/{}{}{}", signer.account, signer.root, request.path);
    // No request names a query parameter twice.
    let mut query: Vec<_> = request
        .query
        .split('&')
        .filter(|pair| !pair.is_empty())
        .map(|pair| pair.split_once('=').unwrap_or((pair, "")))
        .map(|(name, value)| (decode(name).to_lowercase(), decode(value)))
        .collect();
    query.sort();
    for (name, value) in query {
        let _ = write!(out, "\n{name}:{value}");
    }
    out
}

/// `text` with its percent-encoded bytes decoded.
fn decode(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        let hex = bytes.get(i + 1..i + 3).filter(|_| bytes[i] == b'%');
        let byte = hex
            .filter(|hex| hex.iter().all(u8::is_ascii_hexdigit))
            .and_then(|hex| std::str::from_utf8(hex).ok())
            .and_then(|hex| u8::from_str_radix(hex, 16).ok());
        out.push(byte.unwrap_or(bytes[i]));
        i += if byte.is_some() { 3 } else { 1 };
    }
    String::from_utf8_lossy(&out).into_owned()
}

#[async_trait::async_trait(?Send)]
impl Store for Azure {
    async fn get(&self, key: &str, to: Option<&Path>) -> Result<Option<(Vec<u8>, Version)>> {
        let empty = none();
        let get = call_for("GET", false, &empty, to);
        let response = self.client.send(&get, key, &[], Vec::new()).await?;
        match response.status {
            200 => {
                let version = version::<SharedKey>("GET", key, &response)?;
                Ok(Some((response.body, version)))
            }
            404 => Ok(None),
            _ => Err(failure("GET", key, &response)),
        }
    }

    /// Put Blob, which replaces the blob whole.
    async fn put(
        &self,
        key: &str,
        body: Payload,
        guard: Option<Guard>,
        metadata: &[(&str, String)],
    ) -> Result<Option<Version>> {
        let mut headers = vec![("x-ms-blob-type".to_owned(), "BlockBlob".to_owned())];
        headers.extend(
            metadata
                .iter()
                .map(|(name, value)| (format!("{}{name}", SharedKey::METADATA), value.clone())),
        );
        if let Some(guard) = &guard {
            let header = SharedKey::precondition(guard)
                .map_err(|e| Error::Http(format!("PUT {key}: {e}")))?;
            headers.push(header);
        }
        let put = call_for("PUT", guard.is_some(), &body, None);
        let sent = self.client.exchange(&put, key, &[], headers).await?;
        // A failed `If-None-Match` answers 409, a failed `If-Match` 412.
        if !written(key, &sent, guard.is_some(), 201)? {
            return Ok(None);
        }
        Ok(Some(version::<SharedKey>("PUT", key, &sent.response)?))
    }

    async fn list(&self, prefix: &str) -> Result<Vec<Entry>> {
        Ok(self.listing(prefix, false).await?.0)
    }

    async fn prefixes(&self, prefix: &str) -> Result<Vec<String>> {
        Ok(self.listing(prefix, true).await?.1)
    }

    async fn delete(&self, key: &str) -> Result<()> {
        let empty = none();
        let delete = call_for("DELETE", false, &empty, None);
        let response = self.client.send(&delete, key, &[], Vec::new()).await?;
        match response.status {
            202 | 404 => Ok(()),
            _ => Err(failure("DELETE", key, &response)),
        }
    }

    fn clock_skew_ms(&self) -> Option<i64> {
        self.client.clock_skew_ms()
    }
}

impl Azure {
    /// The blobs under `prefix`, and with `delimit` the common prefixes up
    /// to the next `/`: List Blobs, page by page.
    async fn listing(&self, prefix: &str, delimit: bool) -> Result<(Vec<Entry>, Vec<String>)> {
        let (mut entries, mut prefixes) = (Vec::new(), Vec::new());
        let mut marker: Option<String> = None;
        loop {
            let mut query = vec![
                ("restype", "container".to_owned()),
                ("comp", "list".to_owned()),
                ("prefix", prefix.to_owned()),
            ];
            if delimit {
                query.push(("delimiter", "/".to_owned()));
            }
            if let Some(marker) = marker.take() {
                query.push(("marker", marker));
            }
            let empty = none();
            let list = call_for("GET", false, &empty, None);
            let response = self.client.send(&list, "", &query, Vec::new()).await?;
            if response.status != 200 {
                return Err(failure("LIST", prefix, &response));
            }
            marker = listing_page(prefix, &response.body, &mut entries, &mut prefixes)?;
            if marker.is_none() {
                // `Bucket::list` promises the keys in lexical order, which
                // Blob Storage's own order need not be for every name.
                entries.sort_by(|a, b| a.key.cmp(&b.key));
                prefixes.sort();
                return Ok((entries, prefixes));
            }
        }
    }
}

/// Adds a List Blobs answer's blobs to `entries` and its common prefixes to
/// `prefixes`; answers the marker of the next page when the listing of
/// `prefix` goes on. An answer that is not a listing is an error, as is a
/// blob without a name: a listing that left either out would look complete.
fn listing_page(
    prefix: &str,
    body: &[u8],
    entries: &mut Vec<Entry>,
    prefixes: &mut Vec<String>,
) -> Result<Option<String>> {
    let xml = String::from_utf8_lossy(body);
    let malformed = |what: &str| Error::Http(format!("LIST {prefix}: {what}"));
    if !xml.contains("<EnumerationResults") || !xml.contains("</EnumerationResults>") {
        return Err(malformed("not a listing"));
    }
    for blob in elements(&xml, "Blob") {
        let text = |name| elements(blob, name).next().map(unescape);
        let etag = unquote(&text("Etag").unwrap_or_default());
        let modified = text("Last-Modified").and_then(|date| http_date_ms(&date));
        entries.push(Entry {
            key: name(blob).ok_or_else(|| malformed("a blob without a name"))?,
            size: text("Content-Length")
                .and_then(|size| size.parse().ok())
                .unwrap_or(0),
            // A listing has an `ETag` without the quotes its header has,
            // and so a version has.
            version: Version(if etag.is_empty() {
                String::new()
            } else {
                format!("\"{etag}\"")
            }),
            etag,
            modified_ms: modified.and_then(|ms| u64::try_from(ms).ok()).unwrap_or(0),
        });
    }
    for common in elements(&xml, "BlobPrefix") {
        prefixes.push(name(common).ok_or_else(|| malformed("a prefix without a name"))?);
    }
    let marker = elements(&xml, "NextMarker").next().map(unescape);
    Ok(marker.filter(|marker| !marker.is_empty()))
}

/// The `Name` of a listed blob or prefix. Blob Storage percent-encodes a
/// name that XML cannot hold, and marks it: `<Name Encoded="true">`.
fn name(xml: &str) -> Option<String> {
    let (_, rest) = xml.split_once("<Name")?;
    let (attributes, rest) = rest.split_once('>')?;
    let (text, _) = rest.split_once("</Name>")?;
    match attributes.trim() {
        "" => Some(unescape(text)),
        "Encoded=\"true\"" => Some(decode(&unescape(text))),
        _ => None,
    }
}

#[cfg(test)]
#[path = "azure-test.rs"]
mod tests;
