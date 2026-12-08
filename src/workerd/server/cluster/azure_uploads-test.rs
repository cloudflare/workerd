// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::fmt::Debug;

use super::*;
use crate::Bucket;
use crate::azure_fake::Auth;
use crate::azure_fake::Fake;
use crate::azure_fake::error;
use crate::bucket::Payload;
use crate::fake_http::Answer;
use crate::testing::runtime;

/// A fake container and a client of it under the prefix `pre`, as a bucket
/// of `pre/v1/`, as a cluster's is.
async fn container(auth: Auth) -> (Fake, Bucket) {
    let fake = Fake::new(auth).await;
    let bucket = fake.bucket("pre/v1");
    (fake, bucket)
}

/// Begins an upload of `key` and uploads `body` as its part 1: the upload's
/// ID and the part's etag.
async fn begun(bucket: &Bucket, key: &str, body: &str) -> (String, String) {
    let upload = bucket.begin(key, &Headers::default(), &[]).await.unwrap();
    let body = Bytes::copy_from_slice(body.as_bytes());
    let etag = bucket.part(key, &upload, 1, body).await.unwrap();
    (upload, etag)
}

/// The name of the record of `upload` of `key`, in the bucket of `pre/v1/`.
fn record_of(key: &str, upload: &str) -> String {
    let key = crate::hex(&crate::md5(format!("pre/v1/{key}").as_bytes()));
    format!("pre/uploads/{key}/{upload}")
}

/// The status and code of a refusal.
fn refusal<T: Debug>(result: Result<T>) -> (u16, String) {
    match result {
        Err(Error::Refused { status, code, .. }) => (status, code),
        other => panic!("not refused: {other:?}"),
    }
}

/// `n` bytes of `byte`.
fn bytes(byte: u8, n: u64) -> Bytes {
    Bytes::from(vec![byte; usize::try_from(n).unwrap()])
}

fn md5_hex(body: &[u8]) -> String {
    crate::hex(&crate::md5(body))
}

/// S3's etag of an object of parts with these etags.
fn s3_etag(etags: &[&str]) -> String {
    let md5s: Vec<u8> = etags
        .iter()
        .flat_map(|e| crate::unhex(e).unwrap())
        .collect();
    format!("{}-{}", md5_hex(&md5s), etags.len())
}

#[test]
fn an_upload_is_blocks_committed_at_once() {
    for auth in [Auth::SharedKey, Auth::Token] {
        runtime().block_on(async {
            let (fake, bucket) = container(auth).await;
            let headers = Headers {
                content_type: Some("text/plain".into()),
                cache_control: Some("max-age=5".into()),
                ..Headers::default()
            };
            // A user's metadata, and R2's record, which Azure keeps under
            // another name.
            let metadata = [
                ("a_b".to_owned(), "{}".to_owned()),
                ("workerd-r2".to_owned(), "{\"x\":1}".to_owned()),
            ];
            let upload = bucket.begin("k", &headers, &metadata).await.unwrap();
            let big = bytes(b'a', MIN_PART);
            let first = bucket.part("k", &upload, 1, big.clone()).await.unwrap();
            let tail = bucket.part("k", &upload, 2, "tail".into()).await.unwrap();
            // A part uploaded again with other bytes is a block beside it,
            // and with the same bytes the same block.
            let end = bucket.part("k", &upload, 2, "end".into()).await.unwrap();
            bucket.part("k", &upload, 2, "end".into()).await.unwrap();
            assert_eq!(
                (first.as_str(), tail.as_str(), end.as_str()),
                (&*md5_hex(&big), &*md5_hex(b"tail"), &*md5_hex(b"end"))
            );
            let mut uploaded = vec![
                (1, first.clone(), MIN_PART),
                (2, tail.clone(), 4),
                (2, end.clone(), 3),
            ];
            uploaded.sort();
            assert_eq!(bucket.parts("k", &upload).await.unwrap(), uploaded);
            // Nothing is listed, nor is the object there; the record holds
            // what the object gets, and room for its etag.
            assert!(bucket.list("").await.unwrap().is_empty());
            assert!(bucket.head("k").await.unwrap().is_none());
            let mut record = fake.state().blobs[&record_of("k", &upload)].headers.clone();
            record.sort();
            let record: Vec<_> = record
                .iter()
                .map(|(n, v)| (n.as_str(), v.as_str()))
                .collect();
            assert_eq!(
                record,
                [
                    ("cache-control", "max-age=5"),
                    ("content-type", "text/plain"),
                    ("x-ms-meta-a_b", "{}"),
                    ("x-ms-meta-workerdetag", PLACEHOLDER),
                    ("x-ms-meta-workerdr2", "{\"x\":1}"),
                ]
            );

            let parts = [(1, first.clone()), (2, format!("\"{end}\""))];
            let written = bucket.complete("k", &upload, &parts).await.unwrap();
            let etag = s3_etag(&[&first, &end]);
            assert_eq!(written.etag, etag);
            // The etag is S3's wherever the object is answered.
            let object = bucket.head("k").await.unwrap().unwrap();
            assert_eq!(Some(&object.version), written.version.as_ref());
            assert_eq!(
                (object.etag.as_str(), object.size),
                (etag.as_str(), MIN_PART + 3)
            );
            assert_eq!(object.headers, headers);
            assert_eq!(object.metadata, metadata);
            // R2's listing reads the etag from the metadata; the cluster's
            // own, which asks for none, still has the version.
            let page = bucket.page("", None, None, 10, None).await.unwrap();
            let listed = &page.entries;
            assert_eq!(
                (listed.len(), &listed[0].etag, &listed[0].version),
                (1, &etag, &object.version)
            );
            let listed = bucket.list("").await.unwrap();
            assert_eq!((listed.len(), &listed[0].version), (1, &object.version));
            let mut expected = big.to_vec();
            expected.extend_from_slice(b"end");
            let blobs = fake.state().blobs.clone();
            assert!(blobs["pre/v1/k"].body == expected);
            let committed = &blobs["pre/v1/k"].headers;
            let record = ("x-ms-meta-workerdr2".to_owned(), "{\"x\":1}".to_owned());
            assert!(committed.contains(&record), "{committed:?}");
            // The record is gone, and so is the upload.
            assert_eq!(blobs.keys().collect::<Vec<_>>(), ["pre/v1/k"]);
            assert!(fake.state().uncommitted.is_empty());
            assert_eq!(
                refusal(bucket.parts("k", &upload).await),
                (404, "NoSuchUpload".into())
            );
        });
    }
}

#[test]
fn a_part_is_a_block_named_for_its_upload_number_and_md5() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let (upload, etag) = begun(&bucket, "k", "one").await;
        let put = fake.server.take().pop().unwrap();
        assert_eq!(put.path, "/devstoreaccount1/c/pre/v1/k");
        let md5 = crate::md5(b"one");
        assert_eq!(put.header("content-md5"), Some(&*STANDARD.encode(md5)));
        assert_eq!(etag, crate::hex(&md5));
        let (_, id) = put
            .query
            .split('&')
            .find_map(|pair| pair.split_once('=').filter(|(name, _)| *name == "blockid"))
            .unwrap();
        let id = percent_encoding::percent_decode_str(id)
            .decode_utf8()
            .unwrap();
        let expected = [
            crate::unhex(&upload).unwrap(),
            1u32.to_be_bytes().to_vec(),
            md5.to_vec(),
        ];
        assert_eq!(STANDARD.decode(&*id).unwrap(), expected.concat());
        assert!(put.query.ends_with("&comp=block"), "{}", put.query);
    });
}

#[test]
fn an_upload_is_its_keys_alone() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let (upload, _) = begun(&bucket, "k", "x").await;
        fake.server.take();
        let no_upload = (404, "NoSuchUpload".to_owned());
        // Another key's, unknown, or no ID `begin` answers, which is not
        // sent at all.
        let (unknown, upper) = ("0".repeat(32), upload.to_uppercase());
        let slash = format!("{}/x", &upload[..30]);
        for (key, id, sent) in [
            ("other", upload.as_str(), true),
            ("k", &unknown, true),
            ("k", "../x", false),
            ("k", &upper, false),
            ("k", &slash, false),
        ] {
            let part = bucket.part(key, id, 1, "x".into()).await;
            assert_eq!(refusal(part), no_upload);
            assert_eq!(refusal(bucket.parts(key, id).await), no_upload);
            let complete = bucket.complete(key, id, &[(1, "e".into())]).await;
            assert_eq!(refusal(complete), no_upload);
            assert_eq!(refusal(bucket.abort(key, id).await), no_upload);
            let requests = fake.server.take();
            // Not a byte is uploaded.
            assert!(requests.iter().all(|r| r.method != "PUT"));
            assert_eq!(!requests.is_empty(), sent, "{id}");
        }
        for n in [0, 10_001] {
            let result = bucket.part("k", &upload, n, "x".into()).await;
            assert_eq!(refusal(result), (400, "InvalidArgument".into()));
        }
        assert_eq!(fake.server.requests(), 0);
    });
}

#[test]
fn a_completion_checks_its_parts_as_s3_does() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let upload = bucket.begin("k", &Headers::default(), &[]).await.unwrap();
        let small = bytes(b'a', MIN_PART - 1);
        let small = bucket.part("k", &upload, 1, small).await.unwrap();
        let big = bucket.part("k", &upload, 2, bytes(b'b', MIN_PART));
        let big = big.await.unwrap();
        let tail = bucket.part("k", &upload, 3, "c".into()).await.unwrap();
        for (parts, expected) in [
            (vec![], "MalformedXML"),
            (vec![(2, big.clone()), (2, big.clone())], "InvalidPartOrder"),
            (
                vec![(3, tail.clone()), (2, big.clone())],
                "InvalidPartOrder",
            ),
            (vec![(2, big.clone()), (3, small.clone())], "InvalidPart"),
            (vec![(2, big.clone()), (4, tail.clone())], "InvalidPart"),
            (
                vec![(1, small.clone()), (3, tail.clone())],
                "EntityTooSmall",
            ),
        ] {
            let result = bucket.complete("k", &upload, &parts).await;
            assert_eq!(refusal(result), (400, expected.into()), "{parts:?}");
        }
        assert!(!fake.state().blobs.contains_key("pre/v1/k"));
        // The last part may be small; parts may be left out. An etag may
        // be quoted, in either case.
        let parts = [
            (2, big.clone()),
            (3, format!("\"{}\"", tail.to_uppercase())),
        ];
        let written = bucket.complete("k", &upload, &parts).await.unwrap();
        assert_eq!(written.etag, s3_etag(&[&big, &tail]));
        let size = fake.state().blobs["pre/v1/k"].body.len();
        assert_eq!(size, usize::try_from(MIN_PART).unwrap() + 1);
    });
}

/// A part's etag names an MD5 only as 32 hex digits.
#[test]
fn an_etag_is_an_md5_in_hex() {
    let md5 = [0xab; 16];
    assert_eq!(md5_of(&"ab".repeat(16)), Some(md5));
    assert_eq!(md5_of(&format!("\"{}\"", "AB".repeat(16))), Some(md5));
    // As `u8::from_str_radix` would read `+b`.
    assert_eq!(md5_of(&format!("+b{}", "ab".repeat(15))), None);
    assert_eq!(md5_of(&"ab".repeat(15)), None);
    assert_eq!(md5_of(&"ab".repeat(17)), None);
    assert_eq!(md5_of(&format!("{}a", "ab".repeat(15))), None);
}

/// The trade-off of blocks on the object's own blob: any commit of it, or
/// its deletion, drops them.
#[test]
fn a_write_delete_or_completion_of_the_key_discards_an_upload() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let none = Headers::default();
        let (lost, lost_part) = begun(&bucket, "k", "a").await;
        let (other, other_part) = begun(&bucket, "k", "b").await;
        // Each upload lists its own blocks of the blob alone.
        assert_eq!(
            bucket.parts("k", &lost).await.unwrap(),
            [(1, lost_part.clone(), 1)]
        );
        bucket
            .complete("k", &other, &[(1, other_part)])
            .await
            .unwrap();
        let result = bucket.complete("k", &lost, &[(1, lost_part)]).await;
        assert_eq!(refusal(result), (400, "InvalidPart".into()));
        let (written, written_part) = begun(&bucket, "k", "c").await;
        let body = Payload::Bytes("plain".into());
        bucket.write("k", body, None, &none, &[]).await.unwrap();
        let result = bucket.complete("k", &written, &[(1, written_part)]).await;
        assert_eq!(refusal(result), (400, "InvalidPart".into()));
        let (deleted, deleted_part) = begun(&bucket, "k", "d").await;
        bucket.delete("k").await.unwrap();
        assert_eq!(bucket.parts("k", &deleted).await.unwrap(), []);
        let result = bucket.complete("k", &deleted, &[(1, deleted_part)]).await;
        assert_eq!(refusal(result), (400, "InvalidPart".into()));
        // A delete of a key with no object but an upload's blocks, too.
        let (fresh, fresh_part) = begun(&bucket, "new", "f").await;
        bucket.delete("new").await.unwrap();
        let result = bucket.complete("new", &fresh, &[(1, fresh_part)]).await;
        assert_eq!(refusal(result), (400, "InvalidPart".into()));
        // Between the listing of the blocks and their commit, too.
        let (raced, raced_part) = begun(&bucket, "k", "e").await;
        fake.state().hook = Some(Box::new(|request, c| {
            if request.query == "comp=blocklist" {
                c.commit("pre/v1/k", b"other", None);
            }
            None
        }));
        let result = bucket.complete("k", &raced, &[(1, raced_part)]).await;
        assert_eq!(refusal(result), (400, "InvalidPart".into()));
        assert_eq!(fake.state().blobs["pre/v1/k"].body, b"other");
    });
}

#[test]
fn a_commit_that_landed_unanswered_is_of_unknown_outcome() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let (upload, etag) = begun(&bucket, "k", "one").await;
        // The first Put Block List lands, but its connection drops before
        // the answer; the second finds its blocks committed.
        let mut dropped = false;
        fake.state().hook = Some(Box::new(move |request, c| {
            if dropped || request.query != "comp=blocklist" {
                return None;
            }
            dropped = true;
            drop(c.handle(request));
            Some(Answer::Close)
        }));
        let result = bucket.complete("k", &upload, &[(1, etag)]).await;
        assert!(
            matches!(result, Err(Error::OutcomeUnknown(_))),
            "{result:?}"
        );
        assert_eq!(fake.state().blobs["pre/v1/k"].body, b"one");
    });
}

#[test]
fn an_abort_deletes_the_record() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let (upload, etag) = begun(&bucket, "k", "x").await;
        bucket.abort("k", &upload).await.unwrap();
        // The upload is gone for every call. Its block stays uncommitted
        // until Azure drops it.
        let no_upload = (404, "NoSuchUpload".to_owned());
        let part = bucket.part("k", &upload, 2, "y".into()).await;
        assert_eq!(refusal(part), no_upload);
        let complete = bucket.complete("k", &upload, &[(1, etag)]).await;
        assert_eq!(refusal(complete), no_upload);
        assert_eq!(refusal(bucket.parts("k", &upload).await), no_upload);
        assert_eq!(refusal(bucket.abort("k", &upload).await), no_upload);
        assert!(fake.state().blobs.is_empty());
        assert_eq!(fake.state().uncommitted["pre/v1/k"].len(), 1);
        // An abort whose delete landed, but whose answer was lost, aborted.
        let upload = bucket.begin("k", &Headers::default(), &[]).await.unwrap();
        let mut dropped = false;
        fake.state().hook = Some(Box::new(move |request, c| {
            if dropped || request.method != "DELETE" {
                return None;
            }
            dropped = true;
            drop(c.handle(request));
            Some(Answer::Close)
        }));
        bucket.abort("k", &upload).await.unwrap();
        assert!(fake.state().blobs.is_empty());
    });
}

#[test]
fn metadata_the_object_cannot_hold_is_refused_at_the_beginning() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        // Azure takes 8 KiB of metadata, each name 3 bytes more; this is
        // under it but for the etag's room.
        let metadata = [("big".to_owned(), "x".repeat(8192 - 6 - 20))];
        let result = bucket.begin("k", &Headers::default(), &metadata).await;
        assert_eq!(refusal(result), (400, "MetadataTooLarge".into()));
        assert!(fake.state().blobs.is_empty());
    });
}

/// A refused Get Block List names the call that made it.
#[test]
fn a_refused_block_list_names_its_call() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let (upload, etag) = begun(&bucket, "k", "x").await;
        fake.state().hook = Some(Box::new(|request, _| {
            (request.method == "GET" && request.query.contains("blocklisttype"))
                .then(|| error(403, "AuthorizationPermissionMismatch"))
        }));
        let parts = bucket.parts("k", &upload).await.map(drop);
        let complete = bucket.complete("k", &upload, &[(1, etag)]).await.map(drop);
        for (call, result) in [("PARTS", parts), ("COMPLETE", complete)] {
            let Err(Error::Refused { what, status, .. }) = result else {
                panic!("{call} was not refused");
            };
            assert_eq!((what, status), (format!("{call} pre/v1/k"), 403));
        }
    });
}

#[test]
fn a_failure_to_delete_the_record_leaves_the_object_written() {
    runtime().block_on(async {
        let (fake, bucket) = container(Auth::SharedKey).await;
        let (upload, etag) = begun(&bucket, "k", "one").await;
        fake.state().hook = Some(Box::new(|request, _| {
            (request.method == "DELETE").then(|| error(403, "AuthorizationPermissionMismatch"))
        }));
        let written = bucket.complete("k", &upload, &[(1, etag)]).await.unwrap();
        assert!(written.version.is_some());
        let blobs = fake.state().blobs.clone();
        assert_eq!(blobs["pre/v1/k"].body, b"one");
        assert!(blobs.contains_key(&record_of("k", &upload)));
    });
}
