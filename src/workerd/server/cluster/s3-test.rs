// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(clippy::unwrap_used)]

use std::time::Duration;

use super::*;
use crate::testing::env;
use crate::testing::no_env;
use crate::testing::options;

#[test]
fn dates_round_trip() {
    let t = UNIX_EPOCH + Duration::from_millis(1_790_348_414_500);
    assert_eq!(
        format_rfc3339_nano(1_790_348_414_500),
        "2026-09-25T15:00:14.5Z"
    );
    assert_eq!(
        format_rfc3339_nano(1_790_348_414_000),
        "2026-09-25T15:00:14Z"
    );
    assert_eq!(amz_date(t).1, "20260925T150014Z");
    assert_eq!(civil(11_016), (2000, 2, 29));
}

#[test]
fn credentials_from_an_env_file() {
    let c = Credentials::parse(
        "# r2\nexport AWS_ACCESS_KEY_ID='k'\nAWS_SECRET_ACCESS_KEY=\"s\"\n\
         AWS_SESSION_TOKEN=t=\nS3_ENDPOINT=https://x\n",
        None,
    )
    .unwrap();
    assert_eq!(
        (&*c.keys.key_id, &*c.keys.secret, c.keys.token.as_deref()),
        ("k", "s", Some("t="))
    );
    assert!(Credentials::parse("AWS_ACCESS_KEY_ID=k\n", None).is_none());
}

/// EKS Pod Identity's variables, with the endpoint at `host`.
fn pod_identity(host: &str) -> Vec<(&'static str, String)> {
    vec![
        (
            "AWS_CONTAINER_CREDENTIALS_FULL_URI",
            format!("http://{host}/v1/credentials"),
        ),
        ("AWS_CONTAINER_AUTHORIZATION_TOKEN", "pod-token".into()),
    ]
}

#[test]
fn a_missing_credential_names_its_variable() {
    let options = options(&[("aws_access_key_id", "k")]);
    let Err(Error::Config(message)) = S3::with_env("s3://bucket/prefix", &options, &no_env())
    else {
        panic!("expected a config error");
    };
    assert_eq!(
        message,
        "set aws_secret_access_key or AWS_SECRET_ACCESS_KEY"
    );
    let Err(Error::Config(message)) = S3::with_env("s3://bucket/prefix", &[], &no_env()) else {
        panic!("expected a config error");
    };
    assert!(message.contains("Pod Identity"), "{message}");
}

#[test]
fn keys_and_files_take_precedence_over_a_container_endpoint() {
    let container = pod_identity("169.254.170.23");
    let source = |options: &[(String, String)], vars: &[(&'static str, String)]| {
        let (s3, _) = S3::with_env("s3://b/p", options, &env(vars)).unwrap();
        match &s3.dialect().keys {
            KeySource::Fixed { file: Some(_), .. } => "file",
            KeySource::Fixed { file: None, .. } => "keys",
            KeySource::Container(_) => "container",
        }
    };
    assert_eq!(source(&[], &container), "container");
    let keys = options(&[("aws_access_key_id", "k"), ("aws_secret_access_key", "s")]);
    assert_eq!(source(&keys, &container), "keys");
    let mut vars = container.clone();
    vars.extend([
        ("AWS_ACCESS_KEY_ID", "k".to_owned()),
        ("AWS_SECRET_ACCESS_KEY", "s".to_owned()),
    ]);
    assert_eq!(source(&[], &vars), "keys");
    // An empty variable is no variable, as for the AWS tools.
    let mut vars = container.clone();
    vars.push(("AWS_ACCESS_KEY_ID", String::new()));
    assert_eq!(source(&[], &vars), "container");
    let root = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
    let path = root.join(format!("s3-test-{}-credentials", std::process::id()));
    std::fs::write(&path, "AWS_ACCESS_KEY_ID=k\nAWS_SECRET_ACCESS_KEY=s\n").unwrap();
    let file = options(&[("aws_credentials_file", path.to_str().unwrap())]);
    assert_eq!(source(&file, &container), "file");
}

#[test]
fn expired_or_replaced_keys_are_refused_keys() {
    let response = |status, code: &str| HttpResponse {
        status,
        etag: String::new(),
        generation: String::new(),
        date: String::new(),
        metadata_flavor: String::new(),
        headers: http::HeaderMap::new(),
        body: format!("<Error><Code>{code}</Code><Message>m</Message></Error>").into_bytes(),
        stream: None,
    };
    for (status, code) in [
        (400, "ExpiredToken"),
        (400, "InvalidToken"),
        (400, "TokenRefreshRequired"),
        (403, "InvalidAccessKeyId"),
        (401, ""),
    ] {
        assert!(
            SigV4::refuses_credential(&response(status, code)),
            "{status} {code}"
        );
    }
    for (status, code) in [
        (403, "AccessDenied"),
        (403, "SignatureDoesNotMatch"),
        (400, "InvalidArgument"),
        (404, "ExpiredToken"),
    ] {
        assert!(
            !SigV4::refuses_credential(&response(status, code)),
            "{status} {code}"
        );
    }
}

#[test]
fn expired_keys_from_a_container_endpoint_are_replaced() {
    use crate::bucket::Store;
    use crate::fake_http::Answer;
    use crate::fake_http::Server;
    use crate::fake_http::reply;

    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    runtime.block_on(async {
        let keys = |n: usize| {
            let expiration = format_rfc3339_nano(4_102_444_800_000);
            let body = format!(
                r#"{{"AccessKeyId": "k{n}", "SecretAccessKey": "s{n}", "Token": "t{n}",
                     "Expiration": "{expiration}"}}"#
            );
            reply(200, &body)
        };
        let endpoint = Server::serving(move |_, n| keys(n)).await;
        let bucket = Server::serving(|_, n| {
            if n == 1 {
                reply(400, "<Error><Code>ExpiredToken</Code></Error>")
            } else {
                Answer::Reply {
                    status: 200,
                    headers: vec![("etag".into(), "\"e\"".into())],
                    body: "x".into(),
                }
            }
        })
        .await;
        let options = options(&[
            ("aws_endpoint", &format!("http://{}", bucket.host)),
            ("aws_region", "auto"),
        ]);
        let vars = pod_identity(&endpoint.host);
        let (s3, prefix) = S3::with_env("s3://b/p", &options, &env(&vars)).unwrap();
        assert_eq!(prefix, "p");
        let (body, _) = s3.get("p/k", None).await.unwrap().unwrap();
        assert_eq!(body, b"x");
        let received = bucket.received();
        assert_eq!(received.len(), 2);
        for (request, n) in received.iter().zip([1, 2]) {
            let authorization = request.header("authorization").unwrap();
            assert!(
                authorization.starts_with(&format!("AWS4-HMAC-SHA256 Credential=k{n}/")),
                "{authorization}"
            );
            assert_eq!(
                request.header("x-amz-security-token"),
                Some(format!("t{n}").as_str())
            );
        }
        let fetched = endpoint.received();
        assert_eq!(fetched.len(), 2);
        assert!(
            fetched
                .iter()
                .all(|r| r.header("authorization") == Some("pod-token"))
        );
    });
}

#[test]
fn refused_keys_are_replaced_once_and_fixed_keys_never() {
    use crate::bucket::Store;
    use crate::fake_http::Server;
    use crate::fake_http::reply;

    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    runtime.block_on(async {
        let endpoint = Server::serving(|_, n| {
            let expiration = format_rfc3339_nano(4_102_444_800_000);
            reply(
                200,
                &format!(
                    r#"{{"AccessKeyId": "k{n}", "SecretAccessKey": "s{n}",
                         "Expiration": "{expiration}"}}"#
                ),
            )
        })
        .await;
        let refusing =
            || Server::serving(|_, _| reply(400, "<Error><Code>ExpiredToken</Code></Error>"));
        // Keys from the endpoint: dropped and replaced once per request.
        let bucket = refusing().await;
        let aws_endpoint = format!("http://{}", bucket.host);
        let from_endpoint = options(&[("aws_endpoint", &aws_endpoint), ("aws_region", "auto")]);
        let vars = pod_identity(&endpoint.host);
        let (s3, _) = S3::with_env("s3://b/p", &from_endpoint, &env(&vars)).unwrap();
        assert!(s3.get("p/k", None).await.is_err());
        assert_eq!(bucket.received().len(), 2);
        assert_eq!(endpoint.received().len(), 2);
        // Fixed keys: sent once and kept.
        let bucket = refusing().await;
        let aws_endpoint = format!("http://{}", bucket.host);
        let fixed = options(&[
            ("aws_endpoint", &aws_endpoint),
            ("aws_region", "auto"),
            ("aws_access_key_id", "fixed"),
            ("aws_secret_access_key", "s"),
        ]);
        let (s3, _) = S3::with_env("s3://b/p", &fixed, &no_env()).unwrap();
        assert!(s3.get("p/k", None).await.is_err());
        assert!(s3.get("p/k", None).await.is_err());
        let received = bucket.received();
        assert_eq!(received.len(), 2);
        assert!(received.iter().all(|r| {
            r.header("authorization")
                .is_some_and(|a| a.starts_with("AWS4-HMAC-SHA256 Credential=fixed/"))
        }));
    });
}

#[test]
fn every_amz_header_is_signed() {
    // The signature botocore's S3SigV4Auth makes of the same request,
    // with payload signing off.
    let mut request = Request {
        method: "PUT",
        host: "s3.us-east-1.amazonaws.com",
        path: "/b/k",
        query: "partNumber=1&uploadId=u",
        length: 0,
        headers: vec![
            ("x-amz-meta-m".into(), "  a  b ".into()),
            ("x-amz-meta-workerd-r2".into(), "{\"x\":1}".into()),
        ],
    };
    let keys = Keys {
        key_id: "AKIDEXAMPLE".into(),
        secret: "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY".into(),
        token: None,
    };
    let now = UNIX_EPOCH + Duration::from_secs(1_794_832_496);
    sign(&mut request, &keys, "us-east-1", now);
    let authorization = request.headers.iter().find(|(n, _)| n == "authorization");
    assert_eq!(
        authorization.unwrap().1,
        "AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20261116/us-east-1/s3/aws4_request, \
         SignedHeaders=host;x-amz-content-sha256;x-amz-date;x-amz-meta-m;\
         x-amz-meta-workerd-r2, \
         Signature=5ecc9bb05cd026951412503c39fc434ea74a9d952f1b5f7973c8fd625ddfa7a7"
    );
}

/// Whether `request` carries the `SigV4` signature with `keys` of what it
/// is as it arrived: its path, query, `Host` and `x-amz-*` headers.
fn signed_as_received(request: &crate::fake_http::Request, keys: &Keys) -> bool {
    let header = |name: &str| request.header(name).unwrap_or("");
    // `20261116T083456Z`, as `2026-11-16T08:34:56Z`.
    let time = header("x-amz-date");
    let part = |range: std::ops::Range<usize>| time.get(range).unwrap_or("");
    let iso = format!(
        "{}-{}-{}T{}:{}:{}Z",
        part(0..4),
        part(4..6),
        part(6..8),
        part(9..11),
        part(11..13),
        part(13..15)
    );
    let Some(ms) = crate::client::iso_ms(&iso) else {
        return false;
    };
    let added = ["x-amz-date", "x-amz-content-sha256", "x-amz-security-token"];
    let headers = request.headers.iter().filter_map(|(name, value)| {
        let name = name.as_str();
        (name.starts_with("x-amz-") && !added.contains(&name))
            .then(|| (name.to_owned(), value.to_str().unwrap().to_owned()))
    });
    let mut received = Request {
        method: &request.method,
        host: header("host"),
        path: &request.path,
        query: &request.query,
        length: request.body.len() as u64,
        headers: headers.collect(),
    };
    sign(
        &mut received,
        keys,
        "auto",
        UNIX_EPOCH + Duration::from_millis(ms),
    );
    let signed = received
        .headers
        .iter()
        .find(|(name, _)| name == "authorization");
    signed.is_some_and(|(_, value)| value == header("authorization"))
}

/// An endpoint's path, such as a gateway's, comes before the bucket's, in
/// the request and in its signature; the host signed is the host alone.
#[test]
fn an_endpoint_path_is_signed_with_the_bucket_path() {
    use crate::Bucket;
    use crate::fake_http::Answer;
    use crate::fake_http::Server;
    use crate::fake_http::reply;

    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    runtime.block_on(async {
        let keys = Keys {
            key_id: "k".into(),
            secret: "s".into(),
            token: None,
        };
        let server = Server::serving(move |request, _| {
            if !signed_as_received(request, &keys) {
                return reply(403, "<Error><Code>SignatureDoesNotMatch</Code></Error>");
            }
            Answer::Reply {
                status: 200,
                headers: vec![("etag".into(), "\"e\"".into())],
                body: String::new(),
            }
        })
        .await;
        let options = options(&[
            ("aws_endpoint", &format!("http://{}/gateway/", server.host)),
            ("aws_region", "auto"),
            ("aws_access_key_id", "k"),
            ("aws_secret_access_key", "s"),
        ]);
        let (s3, prefix) = S3::with_env("s3://b/p", &options, &no_env()).unwrap();
        let bucket = Bucket::new(s3, &prefix);
        bucket.put("k", b"x".to_vec(), &[]).await.unwrap();
        let request = &server.take()[0];
        assert_eq!(request.path, "/gateway/b/p/k");
        assert_eq!(request.header("host"), Some(server.host.as_str()));
    });
}

/// The endpoint is checked as `parse_endpoint` checks one.
#[test]
fn an_endpoint_is_an_http_url_without_a_query() {
    let keys = [("aws_access_key_id", "k"), ("aws_secret_access_key", "s")];
    let open = |endpoint: &str| {
        let mut given = keys.to_vec();
        given.push(("aws_endpoint", endpoint));
        S3::with_env("s3://b/p", &options(&given), &no_env())
    };
    let (s3, _) = open("http://[::1]:9000/minio/").unwrap();
    assert_eq!(s3.endpoint(), "http://[::1]:9000/minio");
    let Err(Error::Config(message)) = open("ftp://s3.example") else {
        panic!("an ftp endpoint was accepted");
    };
    assert_eq!(
        message,
        "aws_endpoint \"ftp://s3.example\" is not an http or https URL"
    );
}

#[test]
fn an_option_an_s3_bucket_does_not_take_is_refused() {
    let given = options(&[("aws_region", "auto"), ("azure_storage_key", "k")]);
    let Err(Error::Config(message)) = S3::with_env("s3://b/p", &given, &no_env()) else {
        panic!("an Azure option was accepted");
    };
    assert_eq!(
        message,
        "s3:// buckets take aws_endpoint, aws_region, aws_access_key_id, \
         aws_secret_access_key, aws_token, aws_credentials_file, but azure_storage_key is set"
    );
}
