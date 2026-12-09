// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::sync::Arc;
use std::sync::Mutex;
use std::time::Duration;
use std::time::UNIX_EPOCH;

use super::*;
use crate::Bucket;
use crate::fake_http::Answer;
use crate::fake_http::Server;
use crate::fake_http::reply;

/// An account key, the bytes `key` in base64.
const ACCOUNT_KEY: &str = "a2V5";

fn env(vars: &[(&str, &str)]) -> impl Fn(&str) -> Option<String> + use<> {
    let vars: Vec<(String, String)> = vars
        .iter()
        .map(|(name, value)| ((*name).to_owned(), (*value).to_owned()))
        .collect();
    move |name| vars.iter().find(|(n, _)| n == name).map(|(_, v)| v.clone())
}

fn options(options: &[(&str, &str)]) -> Vec<(String, String)> {
    options
        .iter()
        .map(|(name, value)| ((*name).to_owned(), (*value).to_owned()))
        .collect()
}

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
}

fn signer(account: &str, root: &str) -> SharedKey {
    SharedKey {
        account: account.into(),
        key: b"key".to_vec(),
        root: root.into(),
    }
}

#[test]
fn urls() {
    let parse = |url| parse_url(url).ok();
    assert_eq!(parse("az://c/p/q"), Some(("c".into(), "p/q".into())));
    assert_eq!(parse("az://c"), Some(("c".into(), String::new())));
    assert_eq!(parse("az:///p"), None);
    assert_eq!(parse("az://"), None);
    assert_eq!(parse("s3://c/p"), None);
}

#[test]
fn where_requests_go_and_what_signs_them() {
    let account = ("AZURE_STORAGE_ACCOUNT_NAME", "acct");
    let key = ("AZURE_STORAGE_ACCOUNT_KEY", ACCOUNT_KEY);
    let open = |options: &[(String, String)], vars: &[(&str, &str)]| {
        Azure::with_env("az://c/p", options, &env(vars))
    };
    let describe = |azure: &Azure| {
        let SharedKey { account, key, root } = azure.client.dialect();
        (
            azure.client.endpoint().to_owned(),
            account.clone(),
            key.clone(),
            root.clone(),
        )
    };
    let acct = |endpoint: &str, root: &str| {
        (
            endpoint.to_owned(),
            "acct".to_owned(),
            b"key".to_vec(),
            root.to_owned(),
        )
    };

    // From the environment: the account's own endpoint. AWS settings play
    // no part.
    let (azure, prefix) = open(&[], &[account, key, ("AWS_ENDPOINT_URL", "http://s3")]).unwrap();
    assert_eq!(prefix, "p");
    assert_eq!(
        describe(&azure),
        acct("https://acct.blob.core.windows.net", "")
    );

    // An option goes before its variable, and an empty one is unset.
    let set = options(&[
        (ACCOUNT, "acct"),
        (KEY, ACCOUNT_KEY),
        (ENDPOINT, "http://127.0.0.1:10000/acct/"),
    ]);
    let other = [
        ("AZURE_STORAGE_ACCOUNT_NAME", "other"),
        ("AZURE_STORAGE_ACCOUNT_KEY", "b3RoZXI="),
        ("AZURE_STORAGE_ENDPOINT", "https://other.example"),
    ];
    let (azure, _) = open(&set, &other).unwrap();
    assert_eq!(
        describe(&azure),
        acct("http://127.0.0.1:10000/acct", "/acct")
    );
    let empty = options(&[(ACCOUNT, ""), (ENDPOINT, "")]);
    let (azure, _) = open(&empty, &[account, key]).unwrap();
    assert_eq!(
        describe(&azure),
        acct("https://acct.blob.core.windows.net", "")
    );
    let endpoint = ("AZURE_STORAGE_ENDPOINT", "https://blob.example");
    let (azure, _) = open(&[], &[account, key, endpoint]).unwrap();
    assert_eq!(describe(&azure), acct("https://blob.example", ""));

    let refused = |options: &[(&str, &str)], vars: &[(&str, &str)]| {
        let Err(Error::Config(message)) = open(&self::options(options), vars) else {
            panic!("{options:?} with {vars:?} was accepted");
        };
        message
    };
    assert_eq!(
        refused(&[], &[key]),
        "set azure_storage_account_name or AZURE_STORAGE_ACCOUNT_NAME"
    );
    assert_eq!(
        refused(&[], &[account]),
        "set azure_storage_account_key or AZURE_STORAGE_ACCOUNT_KEY"
    );
    // Not a storage account's name, a key or an endpoint.
    for name in ["Acct", "ac.ct", "ac/ct"] {
        assert!(refused(&[(ACCOUNT, name)], &[key]).starts_with(ACCOUNT));
    }
    assert!(refused(&[(KEY, "not base64")], &[account]).starts_with(KEY));
    for endpoint in ["blob.example", "https://", "https://blob.example/?sv=1"] {
        assert!(refused(&[(ENDPOINT, endpoint)], &[account, key]).starts_with(ENDPOINT));
    }
    // Another store's option.
    for option in ["aws_endpoint", "aws_region", "aws_access_key_id"] {
        assert!(refused(&[(option, "x")], &[account, key]).contains(option));
    }
}

#[test]
fn a_signature_signs_the_documented_string() {
    // The request and the string of the example in Azure's documentation
    // of Shared Key authorization.
    let request = Request {
        method: "GET",
        host: "myaccount.blob.core.windows.net",
        path: "/mycontainer",
        query: "comp=metadata&restype=container&timeout=20",
        length: 0,
        headers: vec![
            ("x-ms-version".into(), "2015-02-21".into()),
            ("x-ms-date".into(), "Fri, 26 Jun 2015 23:39:12 GMT".into()),
        ],
    };
    assert_eq!(
        string_to_sign(&request, &signer("myaccount", "")),
        "GET\n\n\n\n\n\n\n\n\n\n\n\nx-ms-date:Fri, 26 Jun 2015 23:39:12 GMT\n\
         x-ms-version:2015-02-21\n/myaccount/mycontainer\ncomp:metadata\nrestype:container\n\
         timeout:20"
    );
}

#[test]
fn a_write_is_signed_with_its_length_guard_and_metadata() {
    let mut request = Request {
        method: "PUT",
        host: "acct.blob.core.windows.net",
        path: "/c/k",
        query: "",
        length: 5,
        headers: vec![
            ("x-ms-blob-type".into(), "BlockBlob".into()),
            ("X-Ms-Meta-M".into(), "  a  b ".into()),
            ("if-none-match".into(), "*".into()),
        ],
    };
    let signer = signer("acct", "");
    sign(
        &mut request,
        &signer,
        UNIX_EPOCH + Duration::from_secs(1_794_832_496),
    );
    assert_eq!(
        string_to_sign(&request, &signer),
        "PUT\n\n\n5\n\n\n\n\n\n*\n\n\nx-ms-blob-type:BlockBlob\n\
         x-ms-date:Mon, 16 Nov 2026 12:34:56 GMT\nx-ms-meta-m:a  b\nx-ms-version:2021-08-06\n\
         /acct/c/k"
    );
    // The HMAC-SHA256 of that string under the key, as Python's hmac
    // makes it.
    let authorization = request.headers.last().unwrap();
    assert_eq!(authorization.0, "authorization");
    assert_eq!(
        authorization.1,
        "SharedKey acct:aQy/0BIlUTPzQ/kNQj88n0pTwTPVMn4Wc3cWPwoFWFo="
    );
}

#[test]
fn a_signature_names_an_emulators_account_twice_and_a_decoded_query() {
    let request = Request {
        method: "GET",
        host: "127.0.0.1:10000/devstoreaccount1",
        path: "/c",
        query: "comp=list&marker=a%2Fb%20c&prefix=pre%2F&restype=container",
        length: 0,
        headers: vec![("range".into(), "bytes=0-9".into())],
    };
    assert_eq!(
        string_to_sign(&request, &signer("devstoreaccount1", "/devstoreaccount1")),
        "GET\n\n\n\n\n\n\n\n\n\n\nbytes=0-9\n/devstoreaccount1/devstoreaccount1/c\ncomp:list\n\
         marker:a/b c\nprefix:pre/\nrestype:container"
    );
}

#[test]
fn percent_decoding() {
    assert_eq!(decode("pre%2Fa%20b%26"), "pre/a b&");
    assert_eq!(decode("%E6%97%A5"), "\u{65e5}");
    // Not an encoded byte: as it is.
    for text in ["100%", "%4", "%zz", "%+f", "a+b"] {
        assert_eq!(decode(text), text);
    }
}

#[test]
fn preconditions_name_etags() {
    assert_eq!(
        SharedKey::precondition(&Guard::Absent).unwrap(),
        ("if-none-match".to_owned(), "*".to_owned())
    );
    let etag = "\"0x8DB1234567890AB\"";
    assert_eq!(
        SharedKey::precondition(&Guard::Match(Version(etag.into()))).unwrap(),
        ("if-match".to_owned(), etag.to_owned())
    );
    // No version: a precondition a store may take for none.
    assert!(SharedKey::precondition(&Guard::Match(Version(String::new()))).is_err());
}

#[test]
fn listing_pages() {
    let page = |xml: &str| {
        let (mut entries, mut prefixes) = (Vec::new(), Vec::new());
        let next = listing_page("p/", xml.as_bytes(), &mut entries, &mut prefixes);
        next.map(|next| (entries, prefixes, next))
    };
    let (entries, prefixes, next) = page(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\
         <EnumerationResults ServiceEndpoint=\"https://acct.blob.core.windows.net/\" \
         ContainerName=\"c\"><Prefix>p/</Prefix><Delimiter>/</Delimiter><Blobs>\
         <Blob><Name>p/a&amp;b</Name><Properties>\
         <Creation-Time>Mon, 12 Oct 2026 23:10:54 GMT</Creation-Time>\
         <Last-Modified>Mon, 12 Oct 2026 23:10:55 GMT</Last-Modified>\
         <Etag>0x8DB1234567890AB</Etag><Content-Length>3</Content-Length>\
         <Content-Type>application/octet-stream</Content-Type><Content-MD5 />\
         <BlobType>BlockBlob</BlobType></Properties><OrMetadata /></Blob>\
         <Blob><Name Encoded=\"true\">p/b%EF%BF%BE%25</Name><Properties>\
         <Etag>0x2</Etag><Content-Length>0</Content-Length></Properties></Blob>\
         <BlobPrefix><Name>p/c/</Name></BlobPrefix></Blobs>\
         <NextMarker>m&amp;1</NextMarker></EnumerationResults>",
    )
    .unwrap();
    assert_eq!(
        entries,
        [
            Entry {
                key: "p/a&b".into(),
                size: 3,
                etag: "0x8DB1234567890AB".into(),
                // As a read's `ETag` header has it.
                version: Version("\"0x8DB1234567890AB\"".into()),
                modified_ms: 1_791_846_655_000,
            },
            Entry {
                key: "p/b\u{fffe}%".into(),
                size: 0,
                etag: "0x2".into(),
                version: Version("\"0x2\"".into()),
                modified_ms: 0,
            },
        ]
    );
    assert_eq!(prefixes, ["p/c/"]);
    assert_eq!(next.as_deref(), Some("m&1"));

    // The last page: no marker, or an empty one.
    for marker in [
        "<NextMarker />",
        "<NextMarker/>",
        "<NextMarker></NextMarker>",
        "",
    ] {
        let xml = format!("<EnumerationResults><Blobs />{marker}</EnumerationResults>");
        let (entries, prefixes, next) = page(&xml).unwrap();
        assert!(entries.is_empty() && prefixes.is_empty());
        assert_eq!(next, None, "{xml}");
    }

    // Not a whole listing, or a blob whose name is not understood: neither
    // is taken for a listing without the blob.
    for (xml, error) in [
        ("", "not a listing"),
        ("<html>busy</html>", "not a listing"),
        (
            "<EnumerationResults><Blobs><Blob><Name>p/a</Name></Blob>",
            "not a listing",
        ),
        (
            "<EnumerationResults><Blobs><Blob><Properties></Properties></Blob></Blobs>\
             </EnumerationResults>",
            "a blob without a name",
        ),
        (
            "<EnumerationResults><Blobs><Blob><Name Encoding=\"x\">p/a</Name></Blob></Blobs>\
             </EnumerationResults>",
            "a blob without a name",
        ),
        (
            "<EnumerationResults><Blobs><BlobPrefix></BlobPrefix></Blobs></EnumerationResults>",
            "a prefix without a name",
        ),
    ] {
        let Err(Error::Http(message)) = page(xml) else {
            panic!("{xml} was accepted");
        };
        assert_eq!(message, format!("LIST p/: {error}"));
    }
}

/// Blob Storage, as far as the store's calls go: the container `c` of the
/// account `acct`, at `root` of the endpoint. It refuses a request whose
/// signature is not the one its method, headers, path and query make, and a
/// page of a listing holds `PAGE` names.
#[derive(Default)]
struct Blobs {
    /// Each blob's body, and the number of the write that made it, which
    /// its `ETag` names.
    blobs: BTreeMap<String, (String, u64)>,
    writes: u64,
}

const PAGE: usize = 2;

fn etag(write: u64) -> String {
    format!("\"0x{write:X}\"")
}

fn error(status: u16, code: &str) -> Answer {
    let body = format!(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?><Error><Code>{code}</Code>\
         <Message>The request failed.</Message></Error>"
    );
    reply(status, &body)
}

fn answer(status: u16, headers: Vec<(&'static str, String)>, body: String) -> Answer {
    Answer::Reply {
        status,
        headers,
        body,
    }
}

/// The `authorization` header Blob Storage expects of `request`, from what
/// reached it.
fn authorization(request: &crate::fake_http::Request) -> String {
    let header = |name: &str| request.header(name).unwrap_or("").to_owned();
    let length = Some(header("content-length")).filter(|length| length != "0");
    let mut lines = vec![
        request.method.clone(),
        header("content-encoding"),
        header("content-language"),
        length.unwrap_or_default(),
        header("content-md5"),
        header("content-type"),
        String::new(),
        header("if-modified-since"),
        header("if-match"),
        header("if-none-match"),
        header("if-unmodified-since"),
        header("range"),
    ];
    let mut ms: Vec<_> = request
        .headers
        .iter()
        .filter(|(name, _)| name.as_str().starts_with("x-ms-"))
        .map(|(name, value)| (name.as_str(), value.to_str().unwrap().trim()))
        .collect();
    ms.sort_unstable();
    lines.extend(ms.iter().map(|(name, value)| format!("{name}:{value}")));
    lines.push(format!("/acct{}", request.path));
    let mut query: Vec<_> = request
        .query
        .split('&')
        .filter_map(|pair| pair.split_once('='))
        .map(|(name, value)| format!("{}:{}", decode(name), decode(value)))
        .collect();
    query.sort();
    lines.extend(query);
    let signature = STANDARD.encode(hmac_sha256(b"key", lines.join("\n").as_bytes()));
    format!("SharedKey acct:{signature}")
}

impl Blobs {
    fn answer(&mut self, root: &str, request: &crate::fake_http::Request) -> Answer {
        if request.header("authorization") != Some(&authorization(request)) {
            return error(403, "AuthenticationFailed");
        }
        if request.header("x-ms-version") != Some(API_VERSION) {
            return error(400, "InvalidHeaderValue");
        }
        let Some(rest) = request.path.strip_prefix(&format!("{root}/c")) else {
            return error(404, "ContainerNotFound");
        };
        let query: BTreeMap<_, _> = request
            .query
            .split('&')
            .filter_map(|pair| pair.split_once('='))
            .map(|(name, value)| (decode(name), decode(value)))
            .collect();
        let Some(key) = rest.strip_prefix('/').map(decode) else {
            // The container itself, whose path has no `/` after it.
            let list = query.get("restype").map(String::as_str) == Some("container")
                && query.get("comp").map(String::as_str) == Some("list");
            return match (request.method.as_str(), rest) {
                ("GET", "") if list => self.list(&query),
                _ => error(400, "InvalidUri"),
            };
        };
        let current = self.blobs.get(&key).map(|(_, write)| etag(*write));
        match request.method.as_str() {
            "PUT" => {
                if request.header("x-ms-blob-type") != Some("BlockBlob") {
                    return error(400, "MissingRequiredHeader");
                }
                if request.header("if-none-match") == Some("*") && current.is_some() {
                    return error(409, "BlobAlreadyExists");
                }
                if let Some(expected) = request.header("if-match")
                    && current.as_deref() != Some(expected)
                {
                    return error(412, "ConditionNotMet");
                }
                self.writes += 1;
                let body = String::from_utf8_lossy(&request.body).into_owned();
                self.blobs.insert(key, (body, self.writes));
                answer(201, vec![("etag", etag(self.writes))], String::new())
            }
            "GET" => match self.blobs.get(&key) {
                Some((body, write)) => answer(200, vec![("etag", etag(*write))], body.clone()),
                None => error(404, "BlobNotFound"),
            },
            "DELETE" => match self.blobs.remove(&key) {
                Some(_) => reply(202, ""),
                None => error(404, "BlobNotFound"),
            },
            _ => error(405, "UnsupportedHttpVerb"),
        }
    }

    /// A page of the names under the query's prefix from its marker on,
    /// those with its delimiter after the prefix rolled up.
    fn list(&self, query: &BTreeMap<String, String>) -> Answer {
        let text = |name: &str| query.get(name).map_or("", String::as_str);
        let (prefix, delimiter, marker) = (text("prefix"), text("delimiter"), text("marker"));
        let escape = |text: &str| text.replace('&', "&amp;").replace('<', "&lt;");
        let mut names = BTreeSet::new();
        for (key, (body, write)) in &self.blobs {
            let Some(rest) = key.strip_prefix(prefix) else {
                continue;
            };
            let end = Some(delimiter).filter(|delimiter| !delimiter.is_empty());
            let rolled = end.and_then(|delimiter| rest.split_once(delimiter));
            names.insert(if let Some((first, _)) = rolled {
                let name = format!("{prefix}{first}{delimiter}");
                let xml = format!("<BlobPrefix><Name>{}</Name></BlobPrefix>", escape(&name));
                (name, xml)
            } else {
                let xml = format!(
                    "<Blob><Name>{}</Name><Properties>\
                     <Last-Modified>Mon, 12 Oct 2026 23:10:55 GMT</Last-Modified>\
                     <Etag>{}</Etag><Content-Length>{}</Content-Length>\
                     <BlobType>BlockBlob</BlobType></Properties></Blob>",
                    escape(key),
                    etag(*write).trim_matches('"'),
                    body.len(),
                );
                (key.clone(), xml)
            });
        }
        let mut names = names
            .into_iter()
            .skip_while(|(name, _)| name.as_str() < marker);
        let page: String = names.by_ref().take(PAGE).map(|(_, xml)| xml).collect();
        let next = names.next().map_or_else(
            || "<NextMarker />".to_owned(),
            |(name, _)| format!("<NextMarker>{}</NextMarker>", escape(&name)),
        );
        let body = format!(
            "<?xml version=\"1.0\" encoding=\"utf-8\"?><EnumerationResults \
             ServiceEndpoint=\"http://acct.example/\" ContainerName=\"c\"><Blobs>{page}</Blobs>\
             {next}</EnumerationResults>"
        );
        reply(200, &body)
    }
}

/// A client of the fake's container, under the prefix `pre`, with the fake
/// at `root` of its endpoint.
async fn client(root: &'static str) -> (Bucket, Server) {
    let blobs = Mutex::new(Blobs::default());
    let server =
        Server::serving(move |request, _| blobs.lock().unwrap().answer(root, request)).await;
    let endpoint = format!("http://{}{root}", server.host);
    let options = options(&[(ACCOUNT, "acct"), (KEY, ACCOUNT_KEY), (ENDPOINT, &endpoint)]);
    let (azure, prefix) = Azure::with_env("az://c/pre", &options, &env(&[])).unwrap();
    (Bucket::new(azure, &prefix), server)
}

/// The method, the path, and the query of each request.
fn sent(server: &Server) -> Vec<(String, String, String)> {
    let requests = server.take();
    let line = |r: &crate::fake_http::Request| (r.method.clone(), r.path.clone(), r.query.clone());
    requests.iter().map(line).collect()
}

fn line(method: &str, path: &str, query: &str) -> (String, String, String) {
    (method.to_owned(), path.to_owned(), query.to_owned())
}

#[test]
fn writes_are_conditional_on_etags() {
    runtime().block_on(async {
        let (bucket, server) = client("").await;
        assert!(bucket.get("k").await.unwrap().is_none());

        // Created only while absent.
        let first = bucket.put_if("k", b"one".to_vec(), Guard::Absent).await;
        let first = first.unwrap().unwrap();
        assert_eq!(first, Version("\"0x1\"".into()));
        let again = bucket.put_if("k", b"two".to_vec(), Guard::Absent).await;
        assert!(matches!(again, Ok(None)), "{again:?}");

        // Replaced only while it is the version read.
        let (body, read) = bucket.get("k").await.unwrap().unwrap();
        assert_eq!((body.as_slice(), &read), (&b"one"[..], &first));
        let second = bucket
            .put_if("k", b"three".to_vec(), Guard::Match(read))
            .await;
        let second = second.unwrap().unwrap();
        assert_ne!(second, first);
        let stale = bucket
            .put_if("k", b"four".to_vec(), Guard::Match(first))
            .await;
        assert!(matches!(stale, Ok(None)), "{stale:?}");
        assert_eq!(bucket.get("k").await.unwrap().unwrap().0, b"three");

        // An unconditional write replaces it whatever it is, and a delete
        // of a blob that is gone succeeds.
        bucket.put("k", b"five".to_vec(), &[]).await.unwrap();
        assert_eq!(bucket.get("k").await.unwrap().unwrap().0, b"five");
        bucket.delete("k").await.unwrap();
        bucket.delete("k").await.unwrap();
        assert!(bucket.get("k").await.unwrap().is_none());

        let requests = server.received();
        assert!(requests.iter().all(|r| r.path == "/c/pre/k"));
        let puts = requests.iter().filter(|r| r.method == "PUT");
        let guards: Vec<_> = puts
            .map(|r| (r.header("if-none-match"), r.header("if-match")))
            .collect();
        assert_eq!(
            guards,
            [
                (Some("*"), None),
                (Some("*"), None),
                (None, Some("\"0x1\"")),
                (None, Some("\"0x1\"")),
                (None, None),
            ]
        );
    });
}

#[test]
fn the_store_passes_the_check_of_conditional_writes() {
    runtime().block_on(async {
        let (bucket, _server) = client("").await;
        let pause = Duration::from_millis(1);
        crate::cluster::check_conditional_writes(&bucket, "probe", pause)
            .await
            .unwrap();
        assert!(bucket.list("").await.unwrap().is_empty());
    });
}

#[test]
fn listings_go_page_by_page() {
    runtime().block_on(async {
        let (bucket, server) = client("").await;
        for key in ["a/1", "a/2", "a/3&", "b/1", "c"] {
            bucket.put(key, key.as_bytes().to_vec(), &[]).await.unwrap();
        }
        server.take();

        let listed = bucket.list("a/").await.unwrap();
        let keys: Vec<_> = listed.iter().map(|e| e.key.as_str()).collect();
        assert_eq!(keys, ["a/1", "a/2", "a/3&"]);
        assert_eq!(listed[2].size, 4);
        // The version a write of the blob would have to match.
        assert_eq!(
            listed[0].version,
            bucket.get("a/1").await.unwrap().unwrap().1
        );
        let list = "comp=list&prefix=pre%2Fa%2F&restype=container";
        assert_eq!(
            sent(&server),
            [
                line("GET", "/c", list),
                line(
                    "GET",
                    "/c",
                    "comp=list&marker=pre%2Fa%2F3%26&prefix=pre%2Fa%2F&restype=container"
                ),
                line("GET", "/c/pre/a/1", ""),
            ]
        );

        assert_eq!(bucket.prefixes("").await.unwrap(), ["a/", "b/"]);
        assert_eq!(
            sent(&server),
            [
                line(
                    "GET",
                    "/c",
                    "comp=list&delimiter=%2F&prefix=pre%2F&restype=container"
                ),
                line(
                    "GET",
                    "/c",
                    "comp=list&delimiter=%2F&marker=pre%2Fc&prefix=pre%2F&restype=container"
                ),
            ]
        );
        assert!(bucket.list("none/").await.unwrap().is_empty());
    });
}

#[test]
fn an_emulators_endpoint_has_the_account_in_its_path() {
    runtime().block_on(async {
        let (bucket, server) = client("/acct").await;
        bucket.put("k", b"one".to_vec(), &[]).await.unwrap();
        assert_eq!(bucket.list("").await.unwrap().len(), 1);
        bucket.delete("k").await.unwrap();
        assert_eq!(
            sent(&server),
            [
                line("PUT", "/acct/c/pre/k", ""),
                line(
                    "GET",
                    "/acct/c",
                    "comp=list&prefix=pre%2F&restype=container"
                ),
                line("DELETE", "/acct/c/pre/k", ""),
            ]
        );
    });
}

#[test]
fn a_write_names_a_block_blob_and_its_metadata() {
    runtime().block_on(async {
        let (bucket, server) = client("").await;
        let metadata = [("node", "n1".to_owned())];
        bucket.put("k", b"one".to_vec(), &metadata).await.unwrap();
        let requests = server.take();
        let header = |name| requests[0].header(name);
        assert_eq!(header("x-ms-blob-type"), Some("BlockBlob"));
        assert_eq!(header("x-ms-meta-node"), Some("n1"));
        assert_eq!(header("x-ms-version"), Some(API_VERSION));
        assert!(header("x-ms-date").is_some_and(|date| date.ends_with(" GMT")));
    });
}

/// Another store's answer to a call is not Blob Storage's: a write that
/// answers 200 or a delete that answers 204 came from something else.
#[test]
fn answers_blob_storage_does_not_give_are_refused() {
    runtime().block_on(async {
        let status = Arc::new(Mutex::new(200));
        let answers = status.clone();
        let server = Server::serving(move |_, _| {
            let headers = vec![("etag", "\"e\"".to_owned())];
            answer(*answers.lock().unwrap(), headers, "<html></html>".into())
        })
        .await;
        let endpoint = format!("http://{}", server.host);
        let options = options(&[(ACCOUNT, "acct"), (KEY, ACCOUNT_KEY), (ENDPOINT, &endpoint)]);
        let (azure, prefix) = Azure::with_env("az://c/pre", &options, &env(&[])).unwrap();
        let bucket = Bucket::new(azure, &prefix);
        let message = |result: Result<()>| result.unwrap_err().to_string();

        let put = bucket.put("k", Vec::new(), &[]).await;
        assert_eq!(message(put), "bucket: PUT pre/k: 200 ");
        let listed = bucket.list("").await.map(drop);
        assert_eq!(message(listed), "bucket: LIST pre/: not a listing");
        *status.lock().unwrap() = 204;
        let deleted = bucket.delete("k").await;
        assert_eq!(message(deleted), "bucket: DELETE pre/k: 204 ");
        // A refused guard is one only of a write that had a guard.
        *status.lock().unwrap() = 409;
        let put = bucket.put("k", Vec::new(), &[]).await;
        assert_eq!(message(put), "bucket: PUT pre/k: 409 ");
    });
}

#[test]
fn a_read_without_an_etag_is_refused() {
    runtime().block_on(async {
        let server = Server::serving(|_, _| reply(200, "body")).await;
        let endpoint = format!("http://{}", server.host);
        let options = options(&[(ACCOUNT, "acct"), (KEY, ACCOUNT_KEY), (ENDPOINT, &endpoint)]);
        let (azure, prefix) = Azure::with_env("az://c/pre", &options, &env(&[])).unwrap();
        let bucket = Bucket::new(azure, &prefix);
        let Err(Error::Http(message)) = bucket.get("k").await else {
            panic!("a read without a version was accepted");
        };
        assert_eq!(message, "GET pre/k: 200 without a version (ETag)");
    });
}

#[test]
fn a_bucket_services_calls_are_refused_unsent() {
    runtime().block_on(async {
        let (bucket, server) = client("").await;
        let message = |result: Result<()>| result.unwrap_err().to_string();
        let none = crate::bucket::Headers::default();
        assert_eq!(
            message(bucket.head("k").await.map(drop)),
            "bucket: HEAD pre/k: not supported by this store"
        );
        assert!(bucket.read("k", None).await.is_err());
        assert!(bucket.page("", None, None, 1, None).await.is_err());
        let write = bucket.write("k", Payload::Bytes("x".into()), None, &none, &[]);
        assert!(write.await.is_err());
        assert!(bucket.begin("k", &none, &[]).await.is_err());
        assert!(bucket.part("k", "u", 1, "x".into()).await.is_err());
        assert!(bucket.complete("k", "u", &[]).await.is_err());
        assert!(bucket.abort("k", "u").await.is_err());
        assert!(bucket.parts("k", "u").await.is_err());
        assert_eq!(server.requests(), 0);
    });
}
