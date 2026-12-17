// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;
use crate::azure_fake::ACCOUNT;
use crate::azure_fake::Auth as FakeAuth;
use crate::azure_fake::Blob;
use crate::azure_fake::Fake;
use crate::azure_fake::KEY;
use crate::azure_fake::TOKEN;
use crate::azure_fake::error;
use crate::bucket::Headers;
use crate::bucket::Payload;
use crate::bucket::Range;
use crate::testing::bearer;
use crate::testing::env;
use crate::testing::no_env;
use crate::testing::options;
use crate::testing::runtime;
use crate::testing::sent;
use crate::testing::workload_identity;

/// The config error `open` answers.
fn config_error(open: Result<(AzureBlob, String)>) -> String {
    match open {
        Err(Error::Config(message)) => message,
        Err(other) => panic!("not a config error: {other}"),
        Ok(_) => panic!("accepted"),
    }
}

#[test]
fn where_requests_go() {
    let open = |options: &[(&str, &str)], vars: &[(&str, &str)]| {
        AzureBlob::with_env("az://c/p", &self::options(options), &env(vars)).unwrap()
    };
    let key = ("AZURE_STORAGE_KEY", KEY);
    // The account's endpoint, the account from the options or the
    // environment.
    let (azure, prefix) = open(&[("azure_storage_account", "acct")], &[key]);
    assert_eq!(prefix, "p");
    assert_eq!(azure.endpoint(), "https://acct.blob.core.windows.net");
    let (azure, _) = open(&[], &[key, ("AZURE_STORAGE_ACCOUNT", "envacct")]);
    assert_eq!(azure.endpoint(), "https://envacct.blob.core.windows.net");
    // Another endpoint, such as Azurite's, whose path names the account.
    let azurite = "http://127.0.0.1:10000/devstoreaccount1/";
    let (azure, _) = open(
        &[
            ("azure_endpoint", azurite),
            ("azure_storage_account", ACCOUNT),
        ],
        &[key],
    );
    assert_eq!(azure.endpoint(), "http://127.0.0.1:10000/devstoreaccount1");
    let (azure, _) = open(
        &[],
        &[
            key,
            ("AZURE_STORAGE_ACCOUNT", ACCOUNT),
            ("AZURE_STORAGE_SERVICE_ENDPOINT", "https://blob.example"),
        ],
    );
    assert_eq!(azure.endpoint(), "https://blob.example");
}

#[test]
fn options_and_accounts_are_checked() {
    let open = |options: &[(&str, &str)], vars: &[(&str, &str)]| {
        config_error(AzureBlob::with_env(
            "az://c/p",
            &self::options(options),
            &env(vars),
        ))
    };
    let key = ("AZURE_STORAGE_KEY", KEY);
    assert_eq!(
        open(&[("aws_region", "x")], &[key]),
        "az:// buckets take azure_storage_account, azure_storage_key, azure_endpoint, but \
         aws_region is set"
    );
    // A key signs for an account, whatever the endpoint.
    assert_eq!(
        open(&[("azure_endpoint", "https://blob.example")], &[key]),
        "set azure_storage_account or AZURE_STORAGE_ACCOUNT"
    );
    for account in ["ab", "Upper", "a.b", "evil.com/x", &"a".repeat(25)] {
        let message = open(&[("azure_storage_account", account)], &[key]);
        assert!(
            message.contains("is not a storage account name"),
            "{message}"
        );
    }
    let message = open(
        &[
            ("azure_storage_account", "acct"),
            ("azure_storage_key", "not base64!"),
        ],
        &[],
    );
    assert_eq!(message, "azure_storage_key is not a base64 account key");
    let message = open(&[("azure_storage_account", "acct")], &[]);
    assert!(
        message.starts_with("no credentials for az://c/p. Set azure_storage_key"),
        "{message}"
    );
    assert!(message.contains("Workload Identity"), "{message}");
}

#[test]
fn a_key_takes_precedence_over_workload_identity() {
    let identity = workload_identity("https://login.microsoftonline.com/", "/t");
    let auth = |options: &[(&str, &str)], vars: &[(&str, String)]| {
        let mut options = self::options(options);
        options.push(("azure_storage_account".into(), "acct".into()));
        let (azure, _) = AzureBlob::with_env("az://c", &options, &env(vars)).unwrap();
        match &azure.dialect().auth {
            Auth::SharedKey { account, .. } => format!("key of {account}"),
            Auth::Token(credentials) => credentials.describe(),
        }
    };
    assert_eq!(
        auth(&[], &identity),
        "Workload Identity client at https://login.microsoftonline.com/tenant/oauth2/v2.0/token"
    );
    assert_eq!(
        auth(&[("azure_storage_key", KEY)], &identity),
        "key of acct"
    );
    let mut vars = identity.clone();
    vars.push(("AZURE_STORAGE_KEY", KEY.into()));
    assert_eq!(auth(&[], &vars), "key of acct");
    // A key given empty is no key, whatever the environment holds.
    let unset = auth(&[("azure_storage_key", "")], &vars);
    assert!(unset.starts_with("Workload Identity client"), "{unset}");
}

/// The endpoint is checked as `check_credential_url` checks a URL a token
/// goes to; a key is never sent.
#[test]
fn a_token_goes_in_the_clear_only_to_a_loopback_address() {
    let identity = workload_identity("https://login.microsoftonline.com/", "/t");
    let open = |endpoint: &str| {
        let options = options(&[("azure_endpoint", endpoint)]);
        AzureBlob::with_env("az://c", &options, &env(&identity))
    };
    assert!(open("http://127.0.0.1:10000/devstoreaccount1").is_ok());
    assert_eq!(
        config_error(open("http://blob.example")),
        "azure_endpoint \"http://blob.example\" must be https, or http on a loopback address"
    );
    let options = options(&[
        ("azure_endpoint", "http://blob.example"),
        ("azure_storage_account", "acct"),
        ("azure_storage_key", KEY),
    ]);
    assert!(AzureBlob::with_env("az://c", &options, &no_env()).is_ok());
}

/// The signatures the Azure SDK for Python's `SharedKeyCredentialPolicy`
/// makes of the same requests.
#[test]
fn shared_key_signatures_are_the_sdks() {
    let date = "Mon, 16 Nov 2026 08:34:56 GMT";
    let common = [("x-ms-version", "2025-11-05"), ("x-ms-date", date)];
    let put = [("x-ms-blob-type", "BlockBlob")];
    for (what, method, path, query, length, more, signature) in [
        (
            "a conditional write with metadata and a content header, of a key that needs \
             encoding",
            "PUT",
            "/c/ns/a%20b%2Bc",
            "",
            3,
            &[
                ("if-none-match", "*"),
                ("x-ms-meta-workerd_r2", "{}"),
                ("x-ms-meta-a1", "x"),
                ("x-ms-blob-content-type", "text/plain"),
            ][..],
            "IaW4lygzItMBTdS6VvJACIOUVyfKjR1L+hZfZrTBkR0=",
        ),
        (
            "a listing, whose query values are signed decoded",
            "GET",
            "/c",
            "comp=list&delimiter=%2F&marker=2%21a&prefix=p%2Fq&restype=container",
            0,
            &[][..],
            "UM+MGg2F3mGvTYAwPHOLU01mkVrMvWQ2P4959swvBDE=",
        ),
        (
            "an emulator's path, with the account in it, and an empty body",
            "PUT",
            "/devstoreaccount1/c/k",
            "",
            0,
            &[("if-match", "\"0x8D1\"")][..],
            "5eEdlVuIQ44LwftQJsp+UPOXfZjMzgZPiJJ1GhlQLsA=",
        ),
        (
            "metadata names that Azure orders an underscore before a digit in, where \
             ASCII does not",
            "PUT",
            "/c/k",
            "",
            1,
            &[("x-ms-meta-a1", "x"), ("x-ms-meta-a_b", "y")][..],
            "Lr4SopSDASkdqsP5XYzuQVXzyiubaT4NuoQK8JyXBtQ=",
        ),
        (
            "query names, which are signed in lower case",
            "GET",
            "/devstoreaccount1/c",
            "comp=list&maxresults=2&prefix=p%2F&restype=container&startFrom=p%2Fa%01",
            0,
            &[][..],
            "pWBv7PteoW0it31XvpDghc0aniLae1ZumcyGil+JEjw=",
        ),
    ] {
        let mut headers: Vec<_> = common.to_vec();
        if method == "PUT" {
            headers.extend(put);
        }
        headers.extend(more);
        let mut request = Request {
            method,
            host: "devstoreaccount1.blob.core.windows.net",
            path,
            query,
            length,
            headers: headers
                .iter()
                .map(|(name, value)| ((*name).to_owned(), (*value).to_owned()))
                .collect(),
        };
        sign(&mut request, ACCOUNT, &STANDARD.decode(KEY).unwrap()).unwrap();
        let (_, authorization) = request.headers.last().unwrap();
        assert_eq!(
            *authorization,
            format!("SharedKey devstoreaccount1:{signature}"),
            "{what}"
        );
    }
}

#[test]
fn preconditions_name_etags() {
    assert_eq!(
        Azure::precondition(&Guard::Absent).unwrap(),
        ("if-none-match".to_owned(), "*".to_owned())
    );
    let etag = "\"0x8DF549579209834\"";
    assert_eq!(
        Azure::precondition(&Guard::Match(Version(etag.into()))).unwrap(),
        ("if-match".to_owned(), etag.to_owned())
    );
    // No condition at all, and one that any version meets.
    for version in ["", "*"] {
        assert!(Azure::precondition(&Guard::Match(Version(version.into()))).is_err());
    }
}

#[test]
fn metadata_names_are_c_sharp_identifiers() {
    for name in ["owner", "workerd_r2", "_a1", "A_b"] {
        let header = format!("x-ms-meta-{name}");
        assert_eq!(Azure::metadata_header(name), Ok(header.clone()));
        let read = Azure::metadata_name(&header.to_ascii_lowercase());
        assert_eq!(read, Some(name.to_ascii_lowercase()));
    }
    // R2's record, which is no C# identifier, goes as one that no user may
    // name, in any case, and reads back as itself.
    let record = "x-ms-meta-workerdr2".to_owned();
    assert_eq!(Azure::metadata_header("workerd-r2"), Ok(record.clone()));
    assert_eq!(Azure::metadata_name(&record).as_deref(), Some("workerd-r2"));
    assert_eq!(Azure::metadata_name("x-ms-blob-type"), None);
    for (name, why) in [
        ("a-b", "\"a-b\" is not a C# identifier"),
        ("1a", "\"1a\" is not a C# identifier"),
        ("é", "\"é\" is not a C# identifier"),
        ("", "\"\" is not a C# identifier"),
        ("workerdr2", "\"workerdr2\" is reserved"),
        ("WorkerdR2", "\"WorkerdR2\" is reserved"),
        ("workerdetag", "\"workerdetag\" is reserved"),
        ("WorkerdETag", "\"WorkerdETag\" is reserved"),
    ] {
        assert_eq!(Azure::metadata_header(name), Err(why.to_owned()), "{name}");
    }
    assert_eq!(Azure::metadata_name("x-ms-meta-workerdetag"), None);
    assert_eq!(Azure::metadata_name("x-ms-version"), None);
}

#[test]
fn metadata_azure_cannot_hold_is_refused_unsent() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        let none = Headers::default();
        let pair = |name: &str, value: &str| (name.to_owned(), value.to_owned());
        for (metadata, why) in [
            (vec![pair("a-b", "1")], "\"a-b\" is not a C# identifier"),
            (
                vec![pair("workerdetag", "1")],
                "\"workerdetag\" is reserved",
            ),
            (vec![pair("a", "1"), pair("a", "2")], "\"a\" given twice"),
            // Azure's names are case-insensitive.
            (vec![pair("ab", "1"), pair("AB", "2")], "\"AB\" given twice"),
            // The name R2's record goes as.
            (vec![pair("WORKERDR2", "{}")], "\"WORKERDR2\" is reserved"),
        ] {
            let body = Payload::Bytes("x".into());
            let write = bucket.write("k", body, None, &none, &metadata);
            let Err(Error::Refused { what, status, code }) = write.await else {
                panic!("not refused: {metadata:?}");
            };
            assert_eq!((status, code.as_str()), (400, "InvalidArgument"));
            assert_eq!(what, format!("PUT pre/k: metadata {why}"));
        }
        assert_eq!(fake.server.requests(), 0);
    });
}

/// A List Blobs answer as Azure gave it, with a delimiter, cut to what is
/// read and a property more.
const DELIMITED: &str = "\u{feff}<?xml version=\"1.0\" encoding=\"utf-8\"?><EnumerationResults \
    ServiceEndpoint=\"https://acct.blob.core.windows.net/\" ContainerName=\"container\"><Prefix>p/\
    </Prefix><Delimiter>/</Delimiter><Blobs><BlobPrefix><Name>p/a/</Name></BlobPrefix>\
    <BlobPrefix><Name>p/b/</Name></BlobPrefix><Blob><Name>p/c</Name><Properties>\
    <Creation-Time>Mon, 07 Dec 2026 19:09:03 GMT</Creation-Time><Last-Modified>Mon, 07 Dec 2026 \
    19:09:03 GMT</Last-Modified><Etag>0x8DF54958EC473A2</Etag><Content-Length>3</Content-Length>\
    <Content-Type>application/octet-stream</Content-Type><Content-Encoding /><Content-MD5>\
    0kQW7DaPyNLmI1lDb89YGg==</Content-MD5><BlobType>BlockBlob</BlobType></Properties><OrMetadata />\
    </Blob><Blob><Name>p/d&amp;e&lt;f</Name><Properties><Last-Modified>Mon, 07 Dec 2026 19:09:04 \
    GMT</Last-Modified><Etag>0x8DF54958F1610A9</Etag><Content-Length>7</Content-Length>\
    </Properties></Blob></Blobs><NextMarker /></EnumerationResults>";

#[test]
fn a_listing_is_blobs_and_prefixes() {
    let listing = Listing {
        prefix: "p/",
        delimiter: Some("/"),
        ..Listing::default()
    };
    let page = Azure::list_page(&listing, DELIMITED.as_bytes()).unwrap();
    assert_eq!(
        page.entries,
        [
            Entry {
                key: "p/c".into(),
                size: 3,
                // Its MD5; the next blob has none.
                etag: "d24416ec368fc8d2e62359436fcf581a".into(),
                version: Version("\"0x8DF54958EC473A2\"".into()),
                modified_ms: 1_796_670_543_000,
            },
            Entry {
                key: "p/d&e<f".into(),
                size: 7,
                etag: "0x8DF54958F1610A9".into(),
                version: Version("\"0x8DF54958F1610A9\"".into()),
                modified_ms: 1_796_670_544_000,
            },
        ]
    );
    assert_eq!(page.prefixes, ["p/a/", "p/b/"]);
    assert_eq!(page.token, None);
    // Azure lists names in UTF-16 order.
    assert!(page.utf16_order);
    // A page that goes on, even empty.
    let more = "<EnumerationResults><Blobs /><NextMarker>2!68!MDAw&amp;</NextMarker>\
                </EnumerationResults>";
    let page = Azure::list_page(&listing, more.as_bytes()).unwrap();
    assert_eq!(page.token.as_deref(), Some("2!68!MDAw&"));
    assert!(page.entries.is_empty());
    // A blob listed without an `Etag` has no version, which a write
    // refuses to guard on (`Azure::precondition`), not a quoted empty one.
    let bare = |properties: &str| {
        let xml = format!(
            "<EnumerationResults><Blobs><Blob><Name>p/x</Name><Properties>{properties}\
             </Properties></Blob></Blobs><NextMarker /></EnumerationResults>"
        );
        Azure::list_page(&listing, xml.as_bytes())
    };
    let size = "<Content-Length>0</Content-Length>";
    let modified = "<Last-Modified>Mon, 07 Dec 2026 19:09:03 GMT</Last-Modified>";
    let page = bare(&format!("{size}{modified}")).unwrap();
    assert_eq!(page.entries[0].version, Version(String::new()));
    assert_eq!(page.entries[0].etag, "");
    // One without a size or a time, or with one Azure would not write, is
    // a malformed listing rather than an empty blob from 1970.
    for properties in [
        size.to_owned(),
        modified.to_owned(),
        format!("<Content-Length>-1</Content-Length>{modified}"),
        format!("{size}<Last-Modified>yesterday</Last-Modified>"),
    ] {
        let Err(Error::Http(message)) = bare(&properties) else {
            panic!("{properties} listed");
        };
        assert_eq!(
            message,
            "LIST p/: \"p/x\" without a valid Content-Length and Last-Modified"
        );
    }
}

#[test]
fn a_name_xml_cannot_carry_is_percent_encoded() {
    let xml = "<EnumerationResults><Blobs><Blob><Name Encoded=\"true\">a%EF%BF%BEb</Name>\
               <Properties><Etag>0x1</Etag><Content-Length>0</Content-Length>\
               <Last-Modified>Mon, 07 Dec 2026 19:09:03 GMT</Last-Modified></Properties></Blob>\
               <Blob><Name>a%20b</Name><Properties><Etag>0x2</Etag>\
               <Content-Length>0</Content-Length>\
               <Last-Modified>Mon, 07 Dec 2026 19:09:03 GMT</Last-Modified></Properties></Blob><BlobPrefix><Name Encoded=\"true\">\
               p%EF%BF%BF/</Name></BlobPrefix></Blobs><NextMarker /></EnumerationResults>";
    let page = Azure::list_page(&Listing::default(), xml.as_bytes()).unwrap();
    let keys: Vec<_> = page.entries.iter().map(|e| e.key.as_str()).collect();
    assert_eq!(keys, ["a\u{fffe}b", "a%20b"]);
    assert_eq!(page.prefixes, ["p\u{ffff}/"]);
    assert_eq!(decoded("%41%4a%+1%4"), "AJ%+1%4");
}

/// A blob a completion wrote, listed with its metadata as Azure lists it,
/// beside one whose user metadata is named as properties are.
const WITH_METADATA: &str = "<EnumerationResults><Blobs><Blob><Name>p/m</Name><Properties>\
    <Etag>0x8DF54AD6622B5D6</Etag><Content-Length>4</Content-Length><Content-MD5 />\
    <Last-Modified>Mon, 07 Dec 2026 19:09:03 GMT</Last-Modified>\
    </Properties><Metadata><workerdetag>0123456789abcdef0123456789abcdef-2</workerdetag>\
    <Name>n</Name></Metadata><OrMetadata /></Blob><Blob><Name>p/n</Name><Properties>\
    <Etag>0x2</Etag><Content-Length>3</Content-Length><Content-MD5>0kQW7DaPyNLmI1lDb89YGg==\
    </Content-MD5><Last-Modified>Mon, 07 Dec 2026 19:09:03 GMT</Last-Modified></Properties>\
    <Metadata><Etag>e</Etag><Content-Length>9</Content-Length>\
    <workerdetag>not-an-etag</workerdetag></Metadata></Blob></Blobs><NextMarker />\
    </EnumerationResults>";

/// The MD5 of `hello world`, as Azure answers it, and its hex.
const MD5: &str = "XrY7u+Ae7tCTyyK7j1rNww==";
const MD5_HEX: &str = "5eb63bbbe01eeed093cb22bb8f5acdc3";

#[test]
fn a_multipart_objects_etag_is_in_its_metadata() {
    let page = Azure::list_page(&Listing::default(), WITH_METADATA.as_bytes()).unwrap();
    let listed: Vec<_> = page
        .entries
        .iter()
        .map(|e| (e.key.as_str(), e.etag.as_str(), e.size, e.version.as_str()))
        .collect();
    assert_eq!(
        listed,
        [
            (
                "p/m",
                "0123456789abcdef0123456789abcdef-2",
                4,
                "\"0x8DF54AD6622B5D6\""
            ),
            // Metadata named as properties are is not read as them, nor is
            // an etag that is not a multipart object's.
            ("p/n", "d24416ec368fc8d2e62359436fcf581a", 3, "\"0x2\""),
        ]
    );
    // A HEAD or a read answers it as a header, which is no user metadata.
    let etag_header = etag_header();
    let mut headers = http::HeaderMap::new();
    headers.insert("content-md5", MD5.parse().unwrap());
    let response = |headers| HttpResponse {
        status: 200,
        etag: "\"0x1\"".into(),
        headers,
        ..HttpResponse::default()
    };
    assert_eq!(Azure::etag(&response(headers.clone())), MD5_HEX);
    headers.insert(
        http::HeaderName::try_from(&etag_header).unwrap(),
        "not-an-etag".parse().unwrap(),
    );
    assert_eq!(Azure::etag(&response(headers.clone())), MD5_HEX);
    let etag = "0123456789ABCDEF0123456789abcdef-10000";
    headers.insert(
        http::HeaderName::try_from(&etag_header).unwrap(),
        etag.parse().unwrap(),
    );
    assert_eq!(Azure::etag(&response(headers)), etag);
    assert_eq!(Azure::etag(&response(http::HeaderMap::new())), "0x1");
    assert_eq!(Azure::metadata_name(&etag_header), None);
    for etag in [
        "0123456789abcdef0123456789abcdef-",
        "0123456789abcdef0123456789abcde-1",
        "x",
    ] {
        assert!(!is_multipart_etag(etag), "{etag}");
    }
}

#[test]
fn a_listing_after_a_key_starts_from_the_least_name_after_it() {
    assert_eq!(start_from("p/c"), "p/c\u{1}");
    // A name holds no character below U+0020, and Azure fails a
    // `startFrom` with U+0000 in it.
    assert_eq!(start_from("p/c\u{0}d"), "p/c\u{1}");
    assert_eq!(start_from("p/c\u{1f}d"), "p/c\u{1}");
    // Nor U+007F, but names with U+0020 to U+007E there come before it.
    assert_eq!(start_from("p/c\u{7f}d"), "p/c\u{7f}d\u{1}");
    // A page after the first goes on from its marker alone, as Azure
    // ignores `startFrom` beside it.
    let listing = Listing {
        prefix: "p/",
        start_after: Some("p/c"),
        token: Some("m"),
        ..Listing::default()
    };
    let query = Azure::list_query(&listing);
    assert!(query.contains(&("marker", "m".to_owned())), "{query:?}");
    assert!(query.iter().all(|(name, _)| *name != "startFrom"));
}

/// A page asks for no more entries than fit in a response body, however
/// large each is, and for those when asked for none in particular, which
/// Azure would answer with 5000. Only R2's listing, which reads etags,
/// asks for the metadata, which makes an entry larger.
#[test]
fn a_page_asks_for_no_more_than_fits_in_a_body() {
    let asked = |max, etags| {
        let listing = Listing {
            max,
            etags,
            ..Listing::default()
        };
        let query = Azure::list_query(&listing);
        let field = |wanted| {
            let found = query.iter().find(|(name, _)| *name == wanted);
            found.map(|(_, value)| value.clone())
        };
        (field("include"), field("maxresults"))
    };
    let (metadata, most) = (Some("metadata".to_owned()), Some(MAX_PAGE.to_string()));
    assert_eq!(asked(Some(1000), true), (metadata.clone(), most.clone()));
    assert_eq!(asked(None, true), (metadata.clone(), most));
    assert_eq!(asked(Some(2), true), (metadata, Some("2".to_owned())));
    assert!((100..1000).contains(&MAX_PAGE), "{MAX_PAGE}");
    let plain = Some(MAX_PLAIN_PAGE.to_string());
    assert_eq!(MAX_PLAIN_PAGE, 1000);
    assert_eq!(asked(None, false), (None, plain.clone()));
    assert_eq!(asked(Some(5000), false), (None, plain));
    assert_eq!(asked(Some(2), false), (None, Some("2".to_owned())));
}

// The client against the fake container.

#[test]
fn only_a_failed_precondition_fails_a_guard() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        let current = || Guard::Match(Version("\"0x1\"".into()));
        for (guard, status, code, failed) in [
            (Guard::Absent, 409, "ContainerBeingDeleted", false),
            (Guard::Absent, 409, "BlobImmutableDueToPolicy", false),
            // If-Match fails 412, never 409.
            (current(), 409, "BlobAlreadyExists", false),
            (current(), 412, "LeaseIdMissing", false),
            (Guard::Absent, 412, "LeaseIdMissing", false),
            (Guard::Absent, 409, "BlobAlreadyExists", true),
            (Guard::Absent, 412, "ConditionNotMet", true),
            (current(), 412, "ConditionNotMet", true),
        ] {
            fake.state().hook = Some(Box::new(move |_, _| Some(error(status, code))));
            let write = bucket.put_if("k", b"1".to_vec(), guard).await;
            match write {
                Ok(None) => assert!(failed, "{status} {code}"),
                Err(Error::Refused {
                    status: s, code: c, ..
                }) => {
                    assert!(!failed, "{status} {code}");
                    assert_eq!((s, c.as_str()), (status, code));
                }
                other => panic!("{status} {code}: {other:?}"),
            }
        }
    });
}

#[test]
fn guarded_writes_answer_as_r2s_do() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        let created = bucket.put_if("k", b"1".to_vec(), Guard::Absent).await;
        let first = created.unwrap().unwrap();
        assert_eq!(first.0, fake.state().blobs["pre/k"].etag);
        let again = bucket.put_if("k", b"2".to_vec(), Guard::Absent).await;
        assert!(matches!(again, Ok(None)), "{again:?}");
        let stale = Guard::Match(Version("\"0x1\"".into()));
        let stale = bucket.put_if("k", b"3".to_vec(), stale).await;
        assert!(matches!(stale, Ok(None)), "{stale:?}");
        let replaced = bucket.put_if("k", b"4".to_vec(), Guard::Match(first.clone()));
        let replaced = replaced.await.unwrap().unwrap();
        assert_ne!(replaced, first);
        assert_eq!(
            bucket.get("k").await.unwrap(),
            Some((b"4".to_vec(), replaced))
        );
        // A delete of what is not there is no error.
        bucket.delete("k").await.unwrap();
        bucket.delete("k").await.unwrap();
        assert!(fake.state().blobs.is_empty());
    });
}

#[test]
fn a_listing_goes_on_from_the_marker_in_utf_16_order() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        // U+E000 comes before U+10000 in UTF-8 (EE < F0), after it in
        // UTF-16 (E000 > D800).
        let keys = ["a", "b&c", "x/1", "x/2", "\u{10000}", "\u{e000}"];
        for key in keys {
            bucket.put(key, b"v".to_vec(), &[]).await.unwrap();
        }
        fake.state().page = 2;
        fake.server.take();
        let listed: Vec<_> = bucket.list("").await.unwrap();
        let listed: Vec<_> = listed.iter().map(|e| e.key.as_str()).collect();
        assert_eq!(listed, keys);
        assert_eq!(fake.server.take().len(), 3);
        assert_eq!(bucket.prefixes("").await.unwrap(), ["x/"]);
        // After a key, without it.
        fake.state().page = 10;
        let page = bucket.page("", Some("b&c"), Some("/"), 10, None).await;
        let page = page.unwrap();
        let listed: Vec<_> = page.entries.iter().map(|e| e.key.as_str()).collect();
        assert_eq!(listed, ["\u{10000}", "\u{e000}"]);
        assert_eq!(page.prefixes, ["x/"]);
        assert!(page.utf16_order);
    });
}

/// Azure refuses a name with a character below U+0020 or U+007F: the
/// least name after one is past those of its first such character.
#[test]
fn a_listing_after_a_name_azure_refuses_starts_past_it() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        for key in ["a", "a b", "a~", "b"] {
            bucket.put(key, b"v".to_vec(), &[]).await.unwrap();
        }
        for key in ["a\u{5}z", "a\u{7f}"] {
            let Err(Error::Refused { status, code, .. }) =
                bucket.put(key, b"v".to_vec(), &[]).await
            else {
                panic!("{key:?} was written");
            };
            assert_eq!((status, code.as_str()), (400, "InvalidUri"));
        }
        let bucket = &bucket;
        let after = |key| async move {
            let page = bucket.page("", Some(key), None, 10, None).await.unwrap();
            page.entries.into_iter().map(|e| e.key).collect::<Vec<_>>()
        };
        assert_eq!(after("a\u{5}z").await, ["a b", "a~", "b"]);
        assert_eq!(after("a\u{7f}z").await, ["b"]);
    });
}

/// Another tool may name a blob's metadata as a listing's elements are:
/// they hide no blob, page or etag.
#[test]
fn metadata_named_as_a_listings_elements_is_only_metadata() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        let etag = "0123456789abcdef0123456789abcdef-2";
        // A marker of a page that starts at the last blob.
        let marker = STANDARD.encode("pre/c");
        let decoys = [
            "NextMarker",
            "Blob",
            "BlobPrefix",
            "Blobs",
            "Metadata",
            "Name",
        ];
        let mut headers: Vec<_> = decoys
            .iter()
            .map(|name| (format!("x-ms-meta-{name}"), marker.clone()))
            .collect();
        headers.push(("x-ms-meta-workerdetag".into(), etag.into()));
        for key in ["pre/a", "pre/b", "pre/c"] {
            let blob = Blob {
                body: b"v".to_vec(),
                etag: "\"0x1\"".into(),
                md5: None,
                headers: headers.clone(),
            };
            fake.state().blobs.insert(key.into(), blob);
        }
        let page = bucket.page("", None, None, 10, None).await.unwrap();
        assert_eq!(page.token, None);
        assert!(page.prefixes.is_empty());
        // Across pages of R2's listing, which asks for the metadata.
        fake.state().page = 2;
        let mut listed = Vec::new();
        let mut token = None;
        loop {
            let page = bucket.page("", None, None, 10, token.as_deref());
            let page = page.await.unwrap();
            assert!(page.prefixes.is_empty());
            listed.extend(page.entries.into_iter().map(|e| (e.key, e.etag)));
            token = page.token;
            if token.is_none() {
                break;
            }
        }
        let listed: Vec<_> = listed
            .iter()
            .map(|(k, e)| (k.as_str(), e.as_str()))
            .collect();
        assert_eq!(listed, [("a", etag), ("b", etag), ("c", etag)]);
    });
}

#[test]
fn r2s_calls_name_azures_headers() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        let content = Headers {
            content_type: Some("text/plain".into()),
            content_disposition: Some("attachment".into()),
            cache_control: Some("max-age=5".into()),
            ..Headers::default()
        };
        // R2's record and a name of the user's.
        let metadata = [
            ("workerd-r2".to_owned(), "{}".to_owned()),
            ("owner".to_owned(), "me".to_owned()),
        ];
        let body = Payload::Bytes("hello world".into());
        let written = bucket.write("k", body, None, &content, &metadata).await;
        let written = written.unwrap().unwrap();
        assert_eq!(written.etag, MD5_HEX);
        let object = bucket.head("k").await.unwrap().unwrap();
        assert_eq!(object.size, 11);
        assert_eq!(Some(&object.version), written.version.as_ref());
        assert_eq!(object.etag, MD5_HEX);
        assert_eq!(object.metadata, metadata);
        assert_eq!(object.headers, content);
        assert_eq!(object.modified_ms, 1_796_680_782_000);
        let (read, body) = bucket.read("k", None).await.unwrap().unwrap();
        assert_eq!(read.metadata, metadata);
        assert_eq!(bytes(body).await, b"hello world");
        assert!(bucket.head("gone").await.unwrap().is_none());
        let blob = fake.state().blobs["pre/k"].clone();
        assert_eq!(blob.md5.as_deref(), Some(MD5));
        // Azure keeps the record under a C# identifier.
        let stored: Vec<_> = blob
            .headers
            .iter()
            .filter(|(name, _)| name.starts_with("x-ms-meta-"))
            .collect();
        assert_eq!(
            stored,
            [
                &("x-ms-meta-workerdr2".to_owned(), "{}".to_owned()),
                &("x-ms-meta-owner".to_owned(), "me".to_owned()),
            ]
        );
    });
}

/// The bytes of `body`.
async fn bytes(body: crate::bucket::Body) -> Vec<u8> {
    let chunks: Vec<_> = futures::StreamExt::collect(body).await;
    chunks
        .into_iter()
        .flat_map(|c| c.unwrap().to_vec())
        .collect()
}

#[test]
fn a_suffix_is_read_as_the_range_a_head_sizes() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        bucket.put("k", b"0123456789".to_vec(), &[]).await.unwrap();
        // The object changes between the HEAD and the read, once.
        let mut changed = false;
        fake.state().hook = Some(Box::new(move |request, c| {
            if !changed && request.header("range").is_some() {
                changed = true;
                c.commit("pre/k", b"abcdefghij", Some(MD5.into()));
            }
            None
        }));
        let read = bucket.read("k", Some(Range::Suffix(3))).await;
        let (object, body) = read.unwrap().unwrap();
        assert_eq!((object.range, object.size), (Some((7, 3)), 10));
        // The MD5 of a range's blob is `x-ms-blob-content-md5`.
        assert_eq!(object.etag, MD5_HEX);
        assert_eq!(bytes(body).await, b"hij");
        // An empty object has no suffix; an absent one is none.
        bucket.put("empty", Vec::new(), &[]).await.unwrap();
        let Err(Error::Refused { status, code, .. }) =
            bucket.read("empty", Some(Range::Suffix(3))).await
        else {
            panic!("expected a refusal");
        };
        assert_eq!((status, code.as_str()), (416, "InvalidRange"));
        let gone = bucket.read("gone", Some(Range::Suffix(3))).await;
        assert!(gone.unwrap().is_none());
    });
}

#[test]
fn a_changing_object_ends_a_suffix_read() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::SharedKey).await;
        let bucket = fake.bucket("pre");
        bucket.put("k", b"0123456789".to_vec(), &[]).await.unwrap();
        fake.state().hook = Some(Box::new(|request, c| {
            if request.header("range").is_some() {
                c.commit("pre/k", b"0123456789", None);
            }
            None
        }));
        let Err(Error::Refused { status, .. }) = bucket.read("k", Some(Range::Suffix(3))).await
        else {
            panic!("expected a refusal");
        };
        assert_eq!(status, 412);
    });
}

#[test]
fn a_refused_token_is_replaced_once() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::Token).await;
        let bucket = fake.bucket("pre");
        bucket.put("k", b"x".to_vec(), &[]).await.unwrap();
        // The token expires early: the container answers 401, and the call
        // exchanges the service account token again.
        fake.state().tokens.accepted.clear();
        assert!(bucket.get("k").await.unwrap().is_some());
        let object = "/devstoreaccount1/c/pre/k".to_owned();
        assert_eq!(
            sent(&fake.server),
            [
                (TOKEN.into(), String::new()),
                (object.clone(), bearer("t1")),
                (object.clone(), bearer("t1")),
                (TOKEN.into(), String::new()),
                (object, bearer("t2")),
            ]
        );
    });
}

#[test]
fn a_missing_role_is_no_refused_token() {
    runtime().block_on(async {
        let fake = Fake::new(FakeAuth::Token).await;
        let bucket = fake.bucket("pre");
        fake.state().hook = Some(Box::new(|_, _| {
            Some(error(403, "AuthorizationPermissionMismatch"))
        }));
        let Err(Error::Http(message)) = bucket.get("k").await else {
            panic!("expected an error");
        };
        assert_eq!(message, "GET pre/k: 403 AuthorizationPermissionMismatch");
        // An answer to a HEAD has its code only in a header.
        let refused = bucket.head("k").await.map(drop).unwrap_err().to_string();
        assert_eq!(
            refused,
            "bucket: HEAD pre/k: 403 AuthorizationPermissionMismatch"
        );
        let object = "/devstoreaccount1/c/pre/k".to_owned();
        assert_eq!(
            sent(&fake.server),
            [
                (TOKEN.into(), String::new()),
                (object.clone(), bearer("t1")),
                (object, bearer("t1")),
            ]
        );
    });
}
