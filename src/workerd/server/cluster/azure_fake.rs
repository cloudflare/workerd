// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! An Azure Blob Storage container in memory, behind the fake HTTP server
//! (`fake_http`), for the tests of the Azure client (`azure.rs`) and of its
//! multipart uploads (`azure_uploads.rs`): the calls on block blobs that
//! the client makes, answered as Azure answers them.
//!
//! It checks each request's Shared Key signature, or its token, and its
//! API version. Blobs keep their body, content headers and metadata, and
//! writes and reads take `If-None-Match: *` and `If-Match`. A read takes a
//! range, but a suffix range, which Azure serves as the whole blob. A
//! listing lists names in UTF-16 order, as Azure does, from a `marker` or
//! a `startFrom`, with a `delimiter`, with each blob's metadata. Blocks
//! stay uncommitted until a Put Block List commits them, and any other
//! commit of their blob, or its deletion, drops them, even while the blob
//! has no other content. A name with a character below U+0020, or U+007F,
//! is refused, as Azure refuses it.

use std::collections::BTreeMap;
use std::fmt::Write as _;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::MutexGuard;
use std::time::Duration;

use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use percent_encoding::NON_ALPHANUMERIC;
use percent_encoding::percent_decode_str;
use percent_encoding::utf8_percent_encode;

use crate::Bucket;
use crate::azure::API_VERSION;
use crate::azure::AzureBlob;
use crate::azure::signature;
use crate::client::elements;
use crate::fake_http::Answer;
use crate::fake_http::Request;
use crate::fake_http::Server;
use crate::fake_http::reply;
use crate::testing::Tokens;
use crate::testing::env;
use crate::testing::options;
use crate::testing::token_file;
use crate::testing::workload_identity;

/// Azurite's account and its well-known key, which its documentation
/// publishes.
pub const ACCOUNT: &str = "devstoreaccount1";
pub const KEY: &str =
    "Eby8vdM02xNOcqFlqUwJPLlmEtlCDXJ1OUzFT50uSRZ6IFsuFq2UVErCz4I6tq/K1SZFPTOtr/KBHBeksoGMGw==";

/// Where the container's Entra ID issues tokens, for the tenant of
/// `workload_identity`.
pub const TOKEN: &str = "/tenant/oauth2/v2.0/token";

/// What authorizes the client's requests.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Auth {
    SharedKey,
    Token,
}

/// A committed blob.
#[derive(Clone, Debug, Default)]
pub struct Blob {
    pub body: Vec<u8>,
    pub etag: String,
    /// The MD5 in base64: Put Blob's, which Azure computes, or the one a
    /// Put Block List was given, unchecked.
    pub md5: Option<String>,
    /// Its content headers, as a read answers them (`content-type`), and its
    /// metadata, `x-ms-meta-<name>`.
    pub headers: Vec<(String, String)>,
}

/// What a test does to a request before the container answers it: changes
/// the container, as another writer would meanwhile, or answers it.
pub type Hook = Box<dyn FnMut(&Request, &mut Container) -> Option<Answer> + Send>;

pub struct Container {
    pub blobs: BTreeMap<String, Blob>,
    /// The uncommitted blocks of each blob, by ID.
    pub uncommitted: BTreeMap<String, Vec<(String, Vec<u8>)>>,
    /// The tokens it takes, when tokens authorize requests.
    pub tokens: Tokens,
    pub hook: Option<Hook>,
    /// The most entries a page of a listing holds.
    pub page: usize,
    writes: u64,
}

impl Default for Container {
    fn default() -> Self {
        Self {
            blobs: BTreeMap::new(),
            uncommitted: BTreeMap::new(),
            tokens: Tokens::default(),
            hook: None,
            page: 5000,
            writes: 0,
        }
    }
}

/// The container `c` of `ACCOUNT`, served Azurite-style: its blobs at
/// `/devstoreaccount1/c/<name>`.
pub struct Fake {
    pub server: Server,
    state: Arc<Mutex<Container>>,
    /// The token file of Workload Identity, when tokens authorize requests.
    token_file: Option<PathBuf>,
}

impl Fake {
    pub async fn new(auth: Auth) -> Self {
        let state = Arc::new(Mutex::new(Container::default()));
        let shared = state.clone();
        let server = Server::serving(move |request, _| {
            if request.path == TOKEN {
                let token = shared.lock().unwrap().tokens.issue();
                let body = serde_json::json!({
                    "token_type": "Bearer", "expires_in": 3600, "access_token": token,
                });
                return reply(200, &body.to_string());
            }
            let mut c = shared.lock().unwrap();
            match auth {
                Auth::SharedKey if !signed_as_received(request) => {
                    return error(403, "AuthenticationFailed");
                }
                Auth::Token if !c.tokens.takes(request) => {
                    return error(401, "InvalidAuthenticationInfo");
                }
                _ => {}
            }
            if request.header("x-ms-version") != Some(API_VERSION) {
                return error(400, "InvalidHeaderValue");
            }
            let mut hook = c.hook.take();
            let hooked = hook.as_mut().and_then(|hook| hook(request, &mut c));
            if c.hook.is_none() {
                c.hook = hook;
            }
            match hooked {
                Some(answer) => answer,
                None => c.handle(request),
            }
        })
        .await;
        let file = (auth == Auth::Token)
            .then(|| token_file(&format!("azure-fake-{}", server.host), "sa-token"));
        Self {
            server,
            state,
            token_file: file,
        }
    }

    pub fn state(&self) -> MutexGuard<'_, Container> {
        self.state.lock().unwrap()
    }

    /// A client of the container, for `az://c/pre`.
    pub fn client(&self) -> AzureBlob {
        let host = &self.server.host;
        let endpoint = format!("http://{host}/{ACCOUNT}");
        let mut pairs = vec![("azure_endpoint", endpoint.as_str())];
        let vars = if let Some(file) = &self.token_file {
            workload_identity(&format!("http://{host}/"), file.to_str().unwrap())
        } else {
            pairs.extend([
                ("azure_storage_account", ACCOUNT),
                ("azure_storage_key", KEY),
            ]);
            Vec::new()
        };
        let (azure, _) = AzureBlob::with_env("az://c/pre", &options(&pairs), &env(&vars)).unwrap();
        azure.backoff(Duration::from_millis(5))
    }

    /// A client of the container, as a bucket of the keys under `under`.
    pub fn bucket(&self, under: &str) -> Bucket {
        Bucket::new(self.client(), under)
    }
}

impl Container {
    /// Answers `request` as Azure would.
    pub fn handle(&mut self, request: &Request) -> Answer {
        let query = parse_query(&request.query);
        let comp = query.get("comp").map(String::as_str);
        let name = request.path.strip_prefix(&format!("/{ACCOUNT}/c/"));
        let name = percent_decode_str(name.unwrap_or("")).decode_utf8_lossy();
        if name.contains(|c: char| c < ' ' || c == '\u{7f}') {
            return error(400, "InvalidUri");
        }
        match (request.method.as_str(), comp, name.is_empty()) {
            ("GET", Some("list"), true) => self.list(&query),
            ("PUT", None, false) => self.put_blob(request, &name),
            ("PUT", Some("block"), false) => self.put_block(request, &name, &query),
            ("PUT", Some("blocklist"), false) => self.put_block_list(request, &name),
            ("GET", Some("blocklist"), false) => self.block_list(&name, &query),
            ("GET" | "HEAD", None, false) => self.get(request, &name),
            ("DELETE", None, false) => {
                let committed = self.blobs.remove(&*name).is_some();
                if committed | self.uncommitted.remove(&*name).is_some() {
                    answer(202, &[], "")
                } else {
                    error(404, "BlobNotFound")
                }
            }
            _ => error(400, "UnsupportedQueryParameter"),
        }
    }

    /// Writes `body` at `name`, dropping its uncommitted blocks: answers
    /// its `ETag`.
    pub fn commit(&mut self, name: &str, body: &[u8], md5: Option<String>) -> String {
        self.commit_with(name, body, md5, Vec::new())
    }

    fn commit_with(
        &mut self,
        name: &str,
        body: &[u8],
        md5: Option<String>,
        headers: Vec<(String, String)>,
    ) -> String {
        self.writes += 1;
        let etag = format!("\"0x8DF{:012X}\"", self.writes);
        let blob = Blob {
            body: body.to_vec(),
            etag: etag.clone(),
            md5,
            headers,
        };
        self.blobs.insert(name.to_owned(), blob);
        self.uncommitted.remove(name);
        etag
    }

    /// The refusal of a write to `name` whose conditions or metadata the
    /// blob fails.
    fn refused_write(&self, request: &Request, name: &str) -> Option<Answer> {
        let current = self.blobs.get(name).map(|blob| blob.etag.as_str());
        if request.header("if-none-match") == Some("*") && current.is_some() {
            return Some(error(409, "BlobAlreadyExists"));
        }
        if request
            .header("if-match")
            .is_some_and(|etag| Some(etag) != current)
        {
            return Some(error(412, "ConditionNotMet"));
        }
        let mut size = 0;
        for (header, value) in &request.headers {
            let Some(name) = header.as_str().strip_prefix("x-ms-meta-") else {
                continue;
            };
            let mut bytes = name.bytes();
            let first = bytes
                .next()
                .is_some_and(|b| b.is_ascii_alphabetic() || b == b'_');
            if !first || !bytes.all(|b| b.is_ascii_alphanumeric() || b == b'_') {
                return Some(error(400, "InvalidMetadata"));
            }
            // As Azure counts it: 3 bytes more for each name.
            size += name.len() + value.len() + 3;
        }
        (size > 8 << 10).then(|| error(400, "MetadataTooLarge"))
    }

    fn put_blob(&mut self, request: &Request, name: &str) -> Answer {
        if let Some(refused) = self.refused_write(request, name) {
            return refused;
        }
        if request.header("x-ms-blob-type") != Some("BlockBlob") {
            return error(400, "MissingRequiredHeader");
        }
        let md5 = STANDARD.encode(crate::md5(&request.body));
        let etag = self.commit_with(name, &request.body, Some(md5.clone()), stored(request));
        created(&etag, Some(&md5))
    }

    fn put_block(&mut self, request: &Request, name: &str, query: &Query) -> Answer {
        let Some(id) = query.get("blockid") else {
            return error(400, "MissingRequiredQueryParameter");
        };
        let md5 = crate::md5(&request.body);
        if let Some(given) = request.header("content-md5") {
            match STANDARD.decode(given) {
                Ok(given) if given.len() == 16 && given != md5 => {
                    return error(400, "Md5Mismatch");
                }
                Ok(given) if given.len() == 16 => {}
                _ => return error(400, "InvalidHeaderValue"),
            }
        }
        let blocks = self.uncommitted.get(name).map_or(&[][..], Vec::as_slice);
        if blocks.iter().any(|(other, _)| other.len() != id.len()) {
            return error(400, "InvalidBlobOrBlock");
        }
        let blocks = self.uncommitted.entry(name.to_owned()).or_default();
        blocks.retain(|(other, _)| other != id);
        blocks.push((id.clone(), request.body.to_vec()));
        created("", Some(&STANDARD.encode(md5)))
    }

    /// Put Block List of `Uncommitted` blocks, the only kind the client
    /// names.
    fn put_block_list(&mut self, request: &Request, name: &str) -> Answer {
        if let Some(refused) = self.refused_write(request, name) {
            return refused;
        }
        let xml = String::from_utf8_lossy(&request.body).into_owned();
        let blocks = self.uncommitted.get(name).map_or(&[][..], Vec::as_slice);
        let mut body = Vec::new();
        for id in elements(&xml, "Uncommitted") {
            let Some((_, bytes)) = blocks.iter().find(|(other, _)| other == id) else {
                return error(400, "InvalidBlockList");
            };
            body.extend_from_slice(bytes);
        }
        let md5 = request.header("x-ms-blob-content-md5").map(str::to_owned);
        let mut headers = stored(request);
        headers.retain(|(name, _)| name != "content-md5");
        let etag = self.commit_with(name, &body, md5, headers);
        created(&etag, None)
    }

    /// Get Block List of the uncommitted blocks, sorted by their decoded
    /// IDs, as Azure sorts them.
    fn block_list(&self, name: &str, query: &Query) -> Answer {
        if query.get("blocklisttype").map(String::as_str) != Some("uncommitted") {
            return error(400, "InvalidQueryParameterValue");
        }
        let blocks = self.uncommitted.get(name);
        if blocks.is_none() && !self.blobs.contains_key(name) {
            return error(404, "BlobNotFound");
        }
        let mut blocks = blocks.cloned().unwrap_or_default();
        blocks.sort_by_key(|(id, _)| STANDARD.decode(id).unwrap_or_default());
        let mut xml =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?><BlockList><UncommittedBlocks>".to_owned();
        for (id, bytes) in blocks {
            let size = bytes.len();
            let _ = write!(xml, "<Block><Name>{id}</Name><Size>{size}</Size></Block>");
        }
        xml += "</UncommittedBlocks></BlockList>";
        answer(200, &[], &xml)
    }

    fn get(&self, request: &Request, name: &str) -> Answer {
        let Some(blob) = self.blobs.get(name) else {
            return error(404, "BlobNotFound");
        };
        if request
            .header("if-match")
            .is_some_and(|etag| etag != blob.etag)
        {
            return error(412, "ConditionNotMet");
        }
        let mut headers = vec![
            ("etag".to_owned(), blob.etag.clone()),
            ("last-modified".to_owned(), MODIFIED.to_owned()),
            ("x-ms-blob-type".to_owned(), "BlockBlob".to_owned()),
        ];
        headers.extend(blob.headers.iter().cloned());
        let size = blob.body.len();
        // Azure serves a suffix range as the whole blob.
        let range = request.header("range").and_then(|range| {
            let (first, last) = range.strip_prefix("bytes=")?.split_once('-')?;
            Some((first.parse::<usize>().ok()?, last.parse::<usize>().ok()?))
        });
        let (status, body) = match range {
            Some((first, _)) if first >= size => return error(416, "InvalidRange"),
            Some((first, last)) => {
                let last = last.min(size - 1);
                let range = format!("bytes {first}-{last}/{size}");
                headers.push(("content-range".to_owned(), range));
                let md5 = blob.md5.iter().cloned();
                headers.extend(md5.map(|md5| ("x-ms-blob-content-md5".to_owned(), md5)));
                (206, &blob.body[first..=last])
            }
            None => {
                let md5 = blob.md5.iter().cloned();
                headers.extend(md5.map(|md5| ("content-md5".to_owned(), md5)));
                (200, &blob.body[..])
            }
        };
        let length = if request.method == "HEAD" {
            size
        } else {
            body.len()
        };
        headers.push(("content-length".to_owned(), length.to_string()));
        Answer::Reply {
            status,
            headers,
            body: match request.method.as_str() {
                "HEAD" => String::new(),
                _ => String::from_utf8_lossy(body).into_owned(),
            },
        }
    }

    /// List Blobs, with metadata if asked for: the names from `marker`,
    /// which is the base64 of the first name of the page, or else from
    /// `startFrom`.
    fn list(&self, query: &Query) -> Answer {
        let field = |name| query.get(name).map_or("", String::as_str);
        let with_metadata = field("include") == "metadata";
        if field("restype") != "container" || !(with_metadata || field("include").is_empty()) {
            return error(400, "InvalidQueryParameterValue");
        }
        let (prefix, delimiter) = (field("prefix"), field("delimiter"));
        let from = match query.get("marker") {
            Some(marker) => String::from_utf8(STANDARD.decode(marker).unwrap()).unwrap(),
            None => field("startFrom").to_owned(),
        };
        let max = field("maxresults").parse().unwrap_or(5000).min(self.page);
        let mut names: Vec<_> = self
            .blobs
            .keys()
            .filter(|name| name.starts_with(prefix) && utf16(name) >= utf16(&from))
            .collect();
        names.sort_by_key(|name| utf16(name));
        // Each entry's first name, and the prefix it is listed as, if any.
        let mut entries: Vec<(&String, Option<&str>)> = Vec::new();
        for name in names {
            let rest = &name[prefix.len()..];
            let collapsed = (!delimiter.is_empty())
                .then(|| rest.find(delimiter))
                .flatten()
                .map(|at| &name[..prefix.len() + at + delimiter.len()]);
            let last = entries.last().and_then(|(_, collapsed)| *collapsed);
            if collapsed.is_none() || collapsed != last {
                entries.push((name, collapsed));
            }
        }
        let mut xml = format!(
            "\u{feff}<?xml version=\"1.0\" encoding=\"utf-8\"?><EnumerationResults \
             ServiceEndpoint=\"http://fake/\" ContainerName=\"c\"><Prefix>{}</Prefix><Blobs>",
            escaped(prefix)
        );
        for (name, collapsed) in entries.iter().take(max) {
            if let Some(collapsed) = collapsed {
                let _ = write!(xml, "<BlobPrefix>{}</BlobPrefix>", name_element(collapsed));
                continue;
            }
            let blob = &self.blobs[*name];
            let header = |wanted| blob.headers.iter().find(|(n, _)| n == wanted);
            let content_type = header("content-type").map_or("", |(_, v)| v.as_str());
            let metadata: String = blob
                .headers
                .iter()
                .filter_map(|(header, value)| {
                    let name = header.strip_prefix("x-ms-meta-")?;
                    Some(format!("<{name}>{}</{name}>", escaped(value)))
                })
                .collect();
            let metadata = if with_metadata {
                format!("<Metadata>{metadata}</Metadata>")
            } else {
                String::new()
            };
            let _ = write!(
                xml,
                "<Blob>{}<Properties><Last-Modified>{MODIFIED}</Last-Modified><Etag>{}</Etag>\
                 <Content-Length>{}</Content-Length><Content-Type>{}</Content-Type>\
                 <Content-MD5>{}</Content-MD5><BlobType>BlockBlob</BlobType></Properties>\
                 {metadata}</Blob>",
                name_element(name),
                blob.etag.trim_matches('"'),
                blob.body.len(),
                escaped(content_type),
                blob.md5.as_deref().unwrap_or(""),
            );
        }
        let next = entries
            .get(max)
            .map_or(String::new(), |(name, _)| STANDARD.encode(name));
        let _ = write!(
            xml,
            "</Blobs><NextMarker>{next}</NextMarker></EnumerationResults>"
        );
        answer(200, &[], &xml)
    }
}

/// When every blob was last modified.
const MODIFIED: &str = "Mon, 07 Dec 2026 21:59:42 GMT";

type Query = BTreeMap<String, String>;

/// A query's names and values, decoded.
fn parse_query(query: &str) -> Query {
    let decoded = |text: &str| percent_decode_str(text).decode_utf8_lossy().into_owned();
    query
        .split('&')
        .filter(|pair| !pair.is_empty())
        .map(|pair| pair.split_once('=').unwrap_or((pair, "")))
        .map(|(name, value)| (decoded(name), decoded(value)))
        .collect()
}

/// A name's UTF-16 code units, in whose order Azure lists names.
fn utf16(name: &str) -> Vec<u16> {
    name.encode_utf16().collect()
}

fn escaped(text: &str) -> String {
    text.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
}

/// The `Name` of a listed blob or prefix: percent-encoded, with
/// `Encoded="true"`, if it holds a character XML cannot carry, which, of
/// those a name can hold, are U+FFFE and U+FFFF.
fn name_element(name: &str) -> String {
    if name.contains(['\u{fffe}', '\u{ffff}']) {
        let encoded = utf8_percent_encode(name, NON_ALPHANUMERIC);
        return format!("<Name Encoded=\"true\">{encoded}</Name>");
    }
    format!("<Name>{}</Name>", escaped(name))
}

/// The headers a write stores, as a read answers them: its metadata, and
/// its `x-ms-blob-<content header>`s as the content headers.
fn stored(request: &Request) -> Vec<(String, String)> {
    let mut stored = Vec::new();
    for (name, value) in &request.headers {
        let value = value.to_str().unwrap_or_default().to_owned();
        let name = name.as_str();
        if name.starts_with("x-ms-meta-") {
            stored.push((name.to_owned(), value));
        } else if let Some(content) = name.strip_prefix("x-ms-blob-")
            && content != "type"
        {
            stored.push((content.to_owned(), value));
        }
    }
    stored
}

/// Whether `request` carries the Shared Key signature with `KEY` of what it
/// is as it arrived: its path, query, length and headers.
pub fn signed_as_received(request: &Request) -> bool {
    let header = |name: &str| request.header(name).unwrap_or("");
    let headers = request.headers.iter().map(|(name, value)| {
        let value = String::from_utf8_lossy(value.as_bytes()).into_owned();
        (name.as_str().to_owned(), value)
    });
    let received = crate::client::Request {
        method: &request.method,
        host: header("host"),
        path: &request.path,
        query: &request.query,
        length: header("content-length").parse().unwrap_or(0),
        headers: headers.collect(),
    };
    let key = STANDARD.decode(KEY).unwrap();
    let expected = format!(
        "SharedKey {ACCOUNT}:{}",
        signature(&received, ACCOUNT, &key).unwrap()
    );
    header("authorization") == expected
}

fn created(etag: &str, md5: Option<&str>) -> Answer {
    let mut headers = vec![("last-modified", MODIFIED)];
    headers.extend((!etag.is_empty()).then_some(("etag", etag)));
    headers.extend(md5.map(|md5| ("content-md5", md5)));
    answer(201, &headers, "")
}

/// The answer `status` with `headers` and `body`.
pub fn answer(status: u16, headers: &[(&str, &str)], body: &str) -> Answer {
    Answer::Reply {
        status,
        headers: headers
            .iter()
            .map(|(name, value)| ((*name).to_owned(), (*value).to_owned()))
            .collect(),
        body: body.to_owned(),
    }
}

/// An error answer, with Azure's code in the body and in its header.
pub fn error(status: u16, code: &str) -> Answer {
    let body = format!(
        "\u{feff}<?xml version=\"1.0\" encoding=\"utf-8\"?><Error><Code>{code}</Code>\
         <Message>m</Message></Error>"
    );
    answer(status, &[("x-ms-error-code", code)], &body)
}
