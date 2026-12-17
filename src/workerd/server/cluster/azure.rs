// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Azure Blob Storage's dialect of the bucket client (`client.rs`): its
//! REST API, on block blobs in a container.
//!
//! Versions are `ETag`s, and preconditions are `If-None-Match: *` and
//! `If-Match`. A write whose `If-None-Match: *` fails answers 409
//! (`BlobAlreadyExists`), where R2 and S3 answer 412, and one whose
//! `If-Match` fails 412 (`ConditionNotMet`), as they do. A write answers 201
//! and a delete 202. A listing names each blob's `ETag` without quotes,
//! which a version here has.
//!
//! Requests are authorized, in this order of precedence, by the storage
//! account's key, with which each request is signed (Shared Key), or by a
//! Microsoft Entra ID token from AKS Workload Identity (`azure_auth.rs`).
//! Requests go to `https://<account>.blob.core.windows.net`, or to the
//! endpoint `azure_endpoint` names, whose path, if any, comes before the
//! container's: an emulator such as Azurite takes its account in the path,
//! `http://127.0.0.1:10000/devstoreaccount1`. Azurite must be 3.37.0 or
//! later: it takes `API_VERSION` from 3.35.0 and `startFrom` from 3.37.0.
//! A token goes over plain HTTP only to a loopback address.
//!
//! What a store without them needs from the client: content headers that a
//! write stores go as `x-ms-blob-<name>`. A metadata name must be a C#
//! identifier (`metadata_header`), so R2's record, `workerd-r2`, is kept
//! as `workerdr2`, which no user may name, and read back as `workerd-r2`
//! (`metadata_name`). A suffix range, which Azure serves as the whole blob,
//! is read after a HEAD (`Dialect::SUFFIX_RANGES`). A multipart upload is
//! uncommitted blocks of the object's blob, with a record under
//! `<prefix>/uploads/` (`azure_uploads.rs`), and the object's etag is then
//! S3's for a multipart object, kept in the metadata `workerdetag`, which
//! a listing names too. A listing that starts after a key starts from the
//! least name after it (`startFrom`, which takes the name it names too).
//! Azure lists names in the order of their UTF-16 code units, S3 in that of
//! their UTF-8 bytes (`Page::utf16_order`).

use std::time::SystemTime;

use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use percent_encoding::percent_decode_str;

use crate::Error;
use crate::Result;
use crate::azure_auth;
use crate::azure_auth::Credentials;
use crate::azure_uploads;
use crate::azure_uploads::ETAG_METADATA;
use crate::azure_uploads::etag_header;
use crate::bucket::Entry;
use crate::bucket::Guard;
use crate::bucket::Page;
use crate::bucket::Version;
use crate::client::Addressing;
use crate::client::Client;
use crate::client::Dialect;
use crate::client::Listing;
use crate::client::Request;
use crate::client::children;
use crate::client::code;
use crate::client::http_date_ms;
use crate::client::malformed_entry;
use crate::client::unescape;
use crate::client::unquote;
use crate::hmac_sha256;
use crate::http::Http;
use crate::http::HttpResponse;
use crate::http::MAX_BODY;
use crate::http::check_credential_url;
use crate::http::parse_endpoint;
use crate::options::Names;
use crate::options::Options;
use crate::options::bucket_url;

/// The user metadata that holds an R2 object's record (`r2.js`), which is
/// no C# identifier, and the name Azure keeps it under.
const R2_RECORD: &str = "workerd-r2";
const RECORD: &str = "workerdr2";

/// The version of the REST API every request asks for: one that lists from
/// a key (`startFrom`, 2023-05-03) and takes a bearer token (2017-11-09).
pub const API_VERSION: &str = "2025-11-05";

/// The most a listed blob takes in a page but its metadata. A name is at
/// most 1024 characters, each at most 4 bytes of UTF-8, which a listing may
/// percent-encode (`Encoded="true"`), 3 bytes for each. The properties and
/// the elements around them take less than 2 KiB.
const MAX_ENTRY: usize = 1024 * 4 * 3 + (2 << 10);

/// The most entries a page with metadata asks for: half of what fits in
/// `MAX_BODY` if each is as large as Azure lets it be. A blob's metadata is
/// at most 8 KiB as Azure counts it, and a listing spends at most 6 bytes
/// on a byte of it (`"` as `&quot;`, a name's twice over). A page of R2's
/// most, 1000 entries, could be nearly 4 times the limit.
const MAX_PAGE: usize = MAX_BODY / 2 / ((8 << 10) * 6 + MAX_ENTRY);

/// The most entries a page without metadata asks for, as many as S3
/// answers at most, rather than Azure's 5000. However long their names,
/// they take at most 14 MiB, less than `MAX_BODY`; the cluster's own keys,
/// which these listings are of, are short and take a small part of it.
const MAX_PLAIN_PAGE: usize = 1000;
const _: () = assert!(MAX_PLAIN_PAGE * MAX_ENTRY < MAX_BODY);

/// The options an `az://` bucket takes, each with the environment variable
/// the az CLI reads.
const OPTIONS: &Names<'static> = &[
    ("azure_storage_account", &["AZURE_STORAGE_ACCOUNT"]),
    ("azure_storage_key", &["AZURE_STORAGE_KEY"]),
    ("azure_endpoint", &["AZURE_STORAGE_SERVICE_ENDPOINT"]),
];

/// An Azure Blob Storage container's client.
pub type AzureBlob = Client<Azure>;

/// Authorizes requests with the account's key or a bearer token.
pub struct Azure {
    auth: Auth,
    /// Where the records of multipart uploads are: `<prefix>/uploads/`,
    /// beside the cluster's layout.
    pub(crate) uploads: String,
}

/// What authorizes requests.
enum Auth {
    /// The storage account's key, decoded, that signs each request.
    SharedKey { account: String, key: Vec<u8> },
    /// Tokens from Workload Identity.
    Token(Credentials),
}

impl AzureBlob {
    /// `url` is `az://<container>/<prefix>`; answers the client and the
    /// prefix. Options are `azure_storage_account`, `azure_storage_key` and
    /// `azure_endpoint`, each defaulting to its environment variable, the
    /// one the az CLI reads: `AZURE_STORAGE_ACCOUNT`, `AZURE_STORAGE_KEY`,
    /// `AZURE_STORAGE_SERVICE_ENDPOINT`.
    /// Without a key, tokens come from Workload Identity (`azure_auth.rs`).
    pub fn new(url: &str, options: &[(String, String)]) -> Result<(Self, String)> {
        Self::with_env(url, options, &|name| std::env::var(name).ok())
    }

    /// As `new`, with `env` for the environment.
    pub(crate) fn with_env(
        url: &str,
        options: &[(String, String)],
        env: &dyn Fn(&str) -> Option<String>,
    ) -> Result<(Self, String)> {
        let (container, prefix) = bucket_url(url, "az", "container")?;
        let options = Options::new("az", OPTIONS, options, env)?;
        let option = |name: &str| options.get(name);
        let account = || {
            let account = options.required("azure_storage_account")?;
            check_account(&account)?;
            Ok::<_, Error>(account)
        };
        let endpoint = match option("azure_endpoint") {
            Some(endpoint) => endpoint,
            None => format!("https://{}.blob.core.windows.net", account()?),
        };
        // A query, such as a SAS, would sign nothing here, but could reach
        // an error message.
        let uri = parse_endpoint(&endpoint)
            .map_err(|why| Error::Config(format!("azure_endpoint {why}")))?;
        let http = Http::new().map_err(|e| Error::Config(e.to_string()))?;
        let auth = if let Some(key) = option("azure_storage_key") {
            let key = STANDARD.decode(key.trim()).map_err(|_| {
                Error::Config("azure_storage_key is not a base64 account key".into())
            })?;
            let account = account()?;
            Auth::SharedKey { account, key }
        } else if let Some(source) = azure_auth::Source::from_env(env)? {
            check_credential_url("azure_endpoint", &endpoint, &[], "").map_err(Error::Config)?;
            Auth::Token(Credentials::new(source, http.clone()))
        } else {
            return Err(Error::Config(format!(
                "no credentials for {url}. {}",
                azure_auth::HINT
            )));
        };
        let prefix_dir = match prefix.trim_matches('/') {
            "" => String::new(),
            prefix => format!("{prefix}/"),
        };
        let azure = Azure {
            auth,
            uploads: format!("{prefix_dir}uploads/"),
        };
        Ok((
            Self::with_dialect(azure, http, &uri, Addressing::Path(container)),
            prefix,
        ))
    }
}

/// Refuses a storage account name that is not 3 to 24 lower-case letters
/// and digits, which could name another host in the endpoint.
fn check_account(account: &str) -> Result<()> {
    let valid = (3..=24).contains(&account.len())
        && account
            .bytes()
            .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit());
    if valid {
        Ok(())
    } else {
        Err(Error::Config(format!(
            "{account:?} is not a storage account name: 3 to 24 lower-case letters and digits"
        )))
    }
}

impl Dialect for Azure {
    type Multipart = azure_uploads::Uploads;
    const METADATA: &'static str = "x-ms-meta-";
    const VERSION: &'static str = "ETag";
    const WRITE: &'static [(&'static str, &'static str)] = &[("x-ms-blob-type", "BlockBlob")];
    /// Put Blob takes `Content-Disposition` only as
    /// `x-ms-blob-content-disposition`, and the others this way too.
    const CONTENT: &'static str = "x-ms-blob-";
    const SUFFIX_RANGES: bool = false;

    /// A metadata name is a C# identifier, which here is ASCII: a letter or
    /// `_`, then letters, digits and `_`. R2's record goes as `RECORD`;
    /// neither that nor `ETAG_METADATA` is a user's.
    fn metadata_header(name: &str) -> std::result::Result<String, String> {
        if name.eq_ignore_ascii_case(R2_RECORD) {
            return Ok(format!("{}{RECORD}", Self::METADATA));
        }
        let mut bytes = name.bytes();
        let first = bytes
            .next()
            .is_some_and(|b| b.is_ascii_alphabetic() || b == b'_');
        if !first || !bytes.all(|b| b.is_ascii_alphanumeric() || b == b'_') {
            return Err(format!("{name:?} is not a C# identifier"));
        }
        if [RECORD, ETAG_METADATA]
            .iter()
            .any(|reserved| name.eq_ignore_ascii_case(reserved))
        {
            return Err(format!("{name:?} is reserved"));
        }
        Ok(format!("{}{name}", Self::METADATA))
    }

    fn metadata_name(header: &str) -> Option<String> {
        let name = header.strip_prefix(Self::METADATA)?;
        if name.eq_ignore_ascii_case(ETAG_METADATA) {
            return None;
        }
        Some(
            if name.eq_ignore_ascii_case(RECORD) {
                R2_RECORD
            } else {
                name
            }
            .to_owned(),
        )
    }

    fn version(response: &HttpResponse) -> &str {
        &response.etag
    }

    /// `etag_of` the answer: Put Blob answers the MD5 and stores it, and a
    /// ranged read answers it as `x-ms-blob-content-md5`.
    fn etag(response: &HttpResponse) -> String {
        let header = |name: &str| response.headers.get(name).and_then(|v| v.to_str().ok());
        let md5 = header("x-ms-blob-content-md5").or_else(|| header("content-md5"));
        etag_of(header(&etag_header()), md5, &response.etag)
    }

    /// An empty `If-Match` would be no condition, and `*` one that any
    /// version meets.
    fn precondition(guard: &Guard) -> std::result::Result<(String, String), String> {
        match guard {
            Guard::Absent => Ok(("if-none-match".into(), "*".into())),
            Guard::Match(Version(etag)) if etag.is_empty() || etag == "*" => {
                Err(format!("{etag:?} is not an Azure Blob Storage ETag"))
            }
            Guard::Match(Version(etag)) => Ok(("if-match".into(), etag.clone())),
        }
    }

    /// Only the codes of a failed precondition: a write may answer 409 or
    /// 412 for other reasons, such as a lease (`LeaseIdMissing`), an
    /// immutability policy or a container being deleted.
    fn guard_failed(guard: &Guard, response: &HttpResponse) -> bool {
        matches!(
            (guard, response.status, code(response).as_str()),
            (Guard::Absent, 409, "BlobAlreadyExists") | (_, 412, "ConditionNotMet")
        )
    }

    /// Answers the token, for `refused`.
    async fn authorize(&self, request: &mut Request<'_>) -> Result<Option<String>> {
        match &self.auth {
            Auth::SharedKey { account, key } => {
                stamp(request);
                sign(request, account, key)?;
                Ok(None)
            }
            Auth::Token(credentials) => {
                let token = credentials.token().await?;
                // Dated once the token is in hand: getting the first one may
                // take seconds.
                stamp(request);
                let header = format!("Bearer {token}");
                request.headers.push(("authorization".into(), header));
                Ok(Some(token))
            }
        }
    }

    fn refused(&self, token: &str) -> bool {
        match &self.auth {
            Auth::Token(credentials) => credentials.forget(token),
            Auth::SharedKey { .. } => false,
        }
    }

    fn list_query(listing: &Listing<'_>) -> Vec<(&'static str, String)> {
        let mut query = vec![
            ("restype", "container".to_owned()),
            ("comp", "list".to_owned()),
            ("prefix", listing.prefix.to_owned()),
        ];
        // The metadata holds a multipart object's etag, and makes a page
        // larger. A page shorter than asked for goes on from its marker.
        let most = if listing.etags {
            query.push(("include", "metadata".to_owned()));
            MAX_PAGE
        } else {
            MAX_PLAIN_PAGE
        };
        let max = listing.max.map_or(most, |max| max.min(most));
        query.push(("maxresults", max.to_string()));
        query.extend(listing.delimiter.map(|d| ("delimiter", d.to_owned())));
        // Azure ignores `startFrom` beside a `marker`, as S3 does
        // `start-after` beside a continuation token.
        match (listing.token, listing.start_after) {
            (Some(token), _) => query.push(("marker", token.to_owned())),
            (None, Some(key)) => query.push(("startFrom", start_from(key))),
            (None, None) => {}
        }
        query
    }

    /// A List Blobs answer. A page may be empty and still go on. Each
    /// element is read where Azure's schema puts it, as a blob's `Metadata`
    /// may hold elements of any name, such as `Blob` or `NextMarker`.
    fn list_page(listing: &Listing<'_>, body: &[u8]) -> Result<Page> {
        let xml = String::from_utf8_lossy(body);
        let mut page = Page {
            utf16_order: true,
            ..Page::default()
        };
        let results = child(&xml, "EnumerationResults").map_or("", |(_, text)| text);
        let blobs = child(results, "Blobs").map_or("", |(_, text)| text);
        for (element, _, text) in children(blobs) {
            match element {
                "Blob" => page.entries.extend(entry(listing.prefix, text)?),
                "BlobPrefix" => page.prefixes.extend(child(text, "Name").map(name)),
                _ => {}
            }
        }
        let next = child(results, "NextMarker").map(|(_, next)| unescape(next));
        page.token = next.filter(|next| !next.is_empty());
        Ok(page)
    }
}

/// Whether `etag` is a multipart object's, `<32 hex digits>-<parts>`.
pub(crate) fn is_multipart_etag(etag: &str) -> bool {
    etag.split_once('-').is_some_and(|(md5, parts)| {
        md5.len() == 32
            && md5.bytes().all(|b| b.is_ascii_hexdigit())
            && !parts.is_empty()
            && parts.bytes().all(|b| b.is_ascii_digit())
    })
}

/// The least blob name after `key`, for `startFrom`, which takes the name
/// it names too. Azure refuses a name with a character below U+0020 (400
/// `InvalidUri`), so that is `key` up to its first such character, then
/// U+0001, which `startFrom` takes; it fails one with U+0000 (500). U+007F
/// is refused too, but cutting there would start before names with
/// characters from U+0020 to U+007E in its place.
fn start_from(key: &str) -> String {
    let before = key.split(|c: char| c < ' ').next().unwrap_or_default();
    format!("{before}\u{1}")
}

/// The hex of the MD5 that `base64` holds, if it holds one.
pub(crate) fn md5_hex(base64: &str) -> Option<String> {
    let md5 = STANDARD.decode(base64.trim()).ok()?;
    (md5.len() == 16).then(|| crate::hex(&md5))
}

/// A multipart object's etag, `ETAG_METADATA`, which its completion wrote
/// (`azure_uploads.rs`). Else the blob's MD5, base64, as S3's `ETag` of an
/// object written in one request is. Else its `ETag`, unquoted. Another
/// tool may write an `ETAG_METADATA` that is no multipart object's etag.
fn etag_of(multipart: Option<&str>, md5: Option<&str>, etag: &str) -> String {
    multipart
        .filter(|etag| is_multipart_etag(etag))
        .map(str::to_owned)
        .or_else(|| md5.and_then(md5_hex))
        .unwrap_or_else(|| unquote(etag))
}

/// A listed blob, from its `Name`, `Properties` and `Metadata`, if it has
/// a name; an error without a valid size or time.
fn entry(prefix: &str, blob: &str) -> Result<Option<Entry>> {
    let Some(key) = child(blob, "Name").map(name) else {
        return Ok(None);
    };
    let properties = child(blob, "Properties").map_or("", |(_, text)| text);
    let property = |name| child(properties, name).map(|(_, text)| unescape(text));
    // Names differ only in case on Azure.
    let metadata = child(blob, "Metadata").map_or("", |(_, text)| text);
    let multipart = children(metadata)
        .find(|(name, ..)| name.eq_ignore_ascii_case(ETAG_METADATA))
        .map(|(_, _, text)| unescape(text));
    let etag = unquote(&property("Etag").unwrap_or_default());
    let size = property("Content-Length").and_then(|size| size.parse().ok());
    let modified_ms = property("Last-Modified")
        .and_then(|t| http_date_ms(&t))
        .and_then(|ms| u64::try_from(ms).ok());
    let (Some(size), Some(modified_ms)) = (size, modified_ms) else {
        return Err(malformed_entry(
            prefix,
            &key,
            "Content-Length",
            "Last-Modified",
        ));
    };
    Ok(Some(Entry {
        key,
        size,
        // An answer to a HEAD or a write quotes it.
        version: Version(if etag.is_empty() {
            String::new()
        } else {
            format!("\"{etag}\"")
        }),
        etag: etag_of(
            multipart.as_deref(),
            property("Content-MD5").as_deref(),
            &etag,
        ),
        modified_ms,
    }))
}

/// The attributes and the text of the element `name` among `xml`'s
/// `children`.
fn child<'a>(xml: &'a str, name: &str) -> Option<(&'a str, &'a str)> {
    let found = children(xml).find(|(element, ..)| *element == name);
    found.map(|(_, attributes, text)| (attributes, text))
}

/// The `Name` of a listed blob or prefix, from its attributes and text. A
/// name that holds characters XML cannot carry comes percent-encoded, with
/// `Encoded="true"`.
fn name((attributes, text): (&str, &str)) -> String {
    let text = unescape(text);
    if attributes.contains("Encoded=\"true\"") {
        return decoded(&text);
    }
    text
}

/// Adds the API version and the date to `request`, as every request
/// carries them.
fn stamp(request: &mut Request<'_>) {
    let date = httpdate::fmt_http_date(SystemTime::now());
    request.headers.extend([
        ("x-ms-version".to_owned(), API_VERSION.to_owned()),
        ("x-ms-date".to_owned(), date),
    ]);
}

/// Signs `request` with the key of `account` (Shared Key): adds its
/// `authorization` header. Its `x-ms-*` headers are all signed, and so are
/// the standard headers Shared Key names, as the request carries them.
fn sign(request: &mut Request<'_>, account: &str, key: &[u8]) -> Result<()> {
    let signature = signature(request, account, key)?;
    request.headers.push((
        "authorization".into(),
        format!("SharedKey {account}:{signature}"),
    ));
    Ok(())
}

/// The Shared Key signature of `request` with the key of `account`.
pub(crate) fn signature(request: &Request<'_>, account: &str, key: &[u8]) -> Result<String> {
    let header = |name: &str| {
        let found = request
            .headers
            .iter()
            .find(|(n, _)| n.eq_ignore_ascii_case(name));
        found.map_or("", |(_, value)| value.as_str())
    };
    // An empty body's length is empty, as of version 2015-02-21.
    let length = match request.length {
        0 => String::new(),
        length => length.to_string(),
    };
    let mut to_sign = format!("{}\n", request.method);
    for name in [
        "content-encoding",
        "content-language",
        "content-length",
        "content-md5",
        "content-type",
        "date",
        "if-modified-since",
        "if-match",
        "if-none-match",
        "if-unmodified-since",
        "range",
    ] {
        to_sign += if name == "content-length" {
            &length
        } else {
            header(name)
        };
        to_sign.push('\n');
    }
    let mut ms: Vec<_> = request
        .headers
        .iter()
        .map(|(name, value)| (name.to_ascii_lowercase(), value.trim()))
        .filter(|(name, _)| name.starts_with("x-ms-"))
        .collect();
    ms.sort_by(|(a, _), (b, _)| collation(a).cmp(&collation(b)).then(a.cmp(b)));
    for (name, value) in ms {
        to_sign = to_sign + &name + ":" + value + "\n";
    }
    to_sign = to_sign + "/" + account + request.path;
    let mut query: Vec<_> = request
        .query
        .split('&')
        .filter(|pair| !pair.is_empty())
        .map(|pair| pair.split_once('=').unwrap_or((pair, "")))
        .map(|(name, value)| (decoded(name).to_lowercase(), decoded(value)))
        .collect();
    query.sort();
    for (name, value) in query {
        to_sign = to_sign + "\n" + &name + ":" + &value;
    }
    Ok(STANDARD.encode(hmac_sha256(key, to_sign.as_bytes())?))
}

/// The key Azure orders the canonical headers of Shared Key by, as its
/// SDKs reproduce it: hyphens play no part, and an underscore comes before
/// the digits, which come before the letters. These are the characters a
/// header name here holds; any other comes after them.
fn collation(name: &str) -> Vec<u16> {
    let weight = |b: u8| match b {
        b'_' => 1,
        b'0'..=b'9' => 2 + u16::from(b - b'0'),
        b'a'..=b'z' => 12 + u16::from(b - b'a'),
        _ => 64 + u16::from(b),
    };
    name.bytes().filter(|&b| b != b'-').map(weight).collect()
}

/// A URI-encoded query name or value, decoded.
fn decoded(text: &str) -> String {
    percent_decode_str(text).decode_utf8_lossy().into_owned()
}

#[cfg(test)]
#[path = "azure-test.rs"]
pub(crate) mod tests;
