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
    sign(&mut request, &keys, "us-east-1", now).unwrap();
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
    )
    .unwrap();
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

/// The endpoint and the addressing of the client of `url` with `given`
/// options and the environment `vars`, with keys; else the config error.
fn addressed(
    url: &str,
    given: &[(&str, &str)],
    vars: &[(&str, &str)],
) -> std::result::Result<(String, Addressing), String> {
    let mut given = given.to_vec();
    given.extend([("aws_access_key_id", "k"), ("aws_secret_access_key", "s")]);
    match S3::with_env(url, &options(&given), &env(vars)) {
        Ok((s3, _)) => Ok((s3.endpoint(), s3.addressing().clone())),
        Err(Error::Config(message)) => Err(message),
        Err(other) => panic!("{other}"),
    }
}

fn path_style(endpoint: &str, bucket: &str) -> (String, Addressing) {
    (endpoint.to_owned(), Addressing::Path(bucket.to_owned()))
}

fn virtual_hosted(endpoint: &str) -> (String, Addressing) {
    (endpoint.to_owned(), Addressing::Host)
}

/// Unset, the style is botocore's `auto`: virtual-hosted to AWS's own
/// endpoint for a bucket that is one label of a host name, and path-style
/// to any other bucket or to a configured endpoint.
#[test]
fn the_addressing_style_is_virtual_hosted_only_to_aws_by_default() {
    let aws = "https://s3.us-east-1.amazonaws.com";
    assert_eq!(
        addressed("s3://my-bucket-1/p", &[], &[]),
        Ok(virtual_hosted(
            "https://my-bucket-1.s3.us-east-1.amazonaws.com"
        ))
    );
    assert_eq!(
        addressed("s3://abc/p", &[("aws_region", "eu-west-1")], &[]),
        Ok(virtual_hosted("https://abc.s3.eu-west-1.amazonaws.com"))
    );
    let longest = "a".repeat(63);
    let too_long = "a".repeat(64);
    assert_eq!(
        addressed(&format!("s3://{longest}"), &[], &[]),
        Ok(virtual_hosted(&format!(
            "https://{longest}.s3.us-east-1.amazonaws.com"
        )))
    );
    // Not one label of a host name: path-style.
    for bucket in [
        "my.bucket",
        "192.168.1.1",
        "My-Bucket",
        "my_bucket",
        "ab",
        "-ab",
        "ab-",
        too_long.as_str(),
    ] {
        assert_eq!(
            addressed(&format!("s3://{bucket}/p"), &[], &[]),
            Ok(path_style(aws, bucket)),
            "{bucket}"
        );
    }
    // A configured endpoint, whether as an option or in the environment.
    let endpoint = "https://s3.example";
    assert_eq!(
        addressed("s3://b-1/p", &[("aws_endpoint", endpoint)], &[]),
        Ok(path_style(endpoint, "b-1"))
    );
    for var in ["AWS_ENDPOINT_URL", "AWS_ENDPOINT_URL_S3"] {
        assert_eq!(
            addressed("s3://b-1/p", &[], &[(var, endpoint)]),
            Ok(path_style(endpoint, "b-1")),
            "{var}"
        );
    }
    // Even one whose host names the bucket.
    assert_eq!(
        addressed(
            "s3://b-1/p",
            &[("aws_endpoint", "https://b-1.s3.example")],
            &[]
        ),
        Ok(path_style("https://b-1.s3.example", "b-1"))
    );
}

#[test]
fn true_puts_the_bucket_in_the_host_unless_the_endpoint_names_it() {
    let forced = |url: &str, endpoint: Option<&str>| {
        let mut given = vec![("aws_virtual_hosted_style_request", "true")];
        given.extend(endpoint.map(|endpoint| ("aws_endpoint", endpoint)));
        addressed(url, &given, &[])
    };
    assert_eq!(
        forced("s3://b/p", Some("https://s3.example:9000/base/")),
        Ok(virtual_hosted("https://b.s3.example:9000/base"))
    );
    // A host that starts with `<bucket>.`, in any case, already names it.
    assert_eq!(
        forced("s3://b/p", Some("https://b.tos.example")),
        Ok(virtual_hosted("https://b.tos.example"))
    );
    assert_eq!(
        forced("s3://b/p", Some("https://B.tos.example")),
        Ok(virtual_hosted("https://B.tos.example"))
    );
    assert_eq!(
        forced("s3://b/p", Some("https://bb.tos.example")),
        Ok(virtual_hosted("https://b.bb.tos.example"))
    );
    // Dots and `localhost` are a host name's.
    assert_eq!(
        forced("s3://my.bucket/p", None),
        Ok(virtual_hosted(
            "https://my.bucket.s3.us-east-1.amazonaws.com"
        ))
    );
    assert_eq!(
        forced("s3://b/p", Some("http://localhost:9000")),
        Ok(virtual_hosted("http://b.localhost:9000"))
    );
    let refused = |why: &str| {
        Err(format!(
            "aws_virtual_hosted_style_request puts the bucket in the endpoint's host, {why}"
        ))
    };
    for (endpoint, host) in [
        ("http://127.0.0.1:9000", "127.0.0.1"),
        ("http://[::1]:9000/", "[::1]"),
    ] {
        assert_eq!(
            forced("s3://b/p", Some(endpoint)),
            refused(&format!("which is the IP address {host}"))
        );
    }
    let over_63 = "a".repeat(64);
    for bucket in [
        "My-Bucket",
        "my_bucket",
        "a..b",
        ".ab",
        "-ab",
        "ab-",
        "a.-b",
        over_63.as_str(),
    ] {
        assert_eq!(
            forced(&format!("s3://{bucket}/p"), Some("https://s3.example")),
            refused(&format!("which cannot hold the bucket name {bucket:?}")),
            "{bucket}"
        );
    }
}

#[test]
fn false_is_path_style_even_to_aws() {
    let given = [("aws_virtual_hosted_style_request", "false")];
    assert_eq!(
        addressed("s3://my-bucket/p", &given, &[]),
        Ok(path_style(
            "https://s3.us-east-1.amazonaws.com",
            "my-bucket"
        ))
    );
}

#[test]
fn the_addressing_style_falls_back_to_its_variable() {
    let endpoint = [("aws_endpoint", "https://s3.example")];
    let var = |value| [("AWS_VIRTUAL_HOSTED_STYLE_REQUEST", value)];
    assert_eq!(
        addressed("s3://b/p", &endpoint, &var("true")),
        Ok(virtual_hosted("https://b.s3.example"))
    );
    assert_eq!(
        addressed("s3://my-bucket/p", &[], &var("false")),
        Ok(path_style(
            "https://s3.us-east-1.amazonaws.com",
            "my-bucket"
        ))
    );
    // The option, given, takes precedence; given empty, it is unset.
    let mut given = endpoint.to_vec();
    given.push(("aws_virtual_hosted_style_request", "false"));
    assert_eq!(
        addressed("s3://b/p", &given, &var("true")),
        Ok(path_style("https://s3.example", "b"))
    );
    assert_eq!(
        addressed(
            "s3://my-bucket/p",
            &[("aws_virtual_hosted_style_request", "")],
            &var("false")
        ),
        Ok(virtual_hosted(
            "https://my-bucket.s3.us-east-1.amazonaws.com"
        ))
    );
    // Booleans as `object_store` reads them, in any case.
    let style = |value| addressed("s3://b/p", &endpoint, &var(value)).map(|(_, a)| a);
    for value in ["true", "TRUE", "1", "yes", "Y", "On"] {
        assert_eq!(style(value), Ok(Addressing::Host), "{value}");
    }
    for value in ["false", "False", "0", "no", "N", "OFF"] {
        assert_eq!(style(value), Ok(Addressing::Path("b".into())), "{value}");
    }
    for value in ["maybe", "2", "t", " true"] {
        assert_eq!(
            style(value),
            Err(format!(
                "aws_virtual_hosted_style_request (or AWS_VIRTUAL_HOSTED_STYLE_REQUEST) is \
                 {value:?}, not one of true, false, 1, 0, yes, no, y, n, on, off"
            ))
        );
    }
}

/// As the AWS SDKs read them: the option, else `AWS_ENDPOINT_URL_S3`, else
/// `AWS_ENDPOINT_URL`.
#[test]
fn the_endpoint_is_the_option_else_the_s3_variable_else_the_general_one() {
    let (s3, any, given) = (
        ("AWS_ENDPOINT_URL_S3", "https://s3.example"),
        ("AWS_ENDPOINT_URL", "https://any.example"),
        [("aws_endpoint", "https://given.example")],
    );
    assert_eq!(
        addressed("s3://b/p", &[], &[any]),
        Ok(path_style("https://any.example", "b"))
    );
    assert_eq!(
        addressed("s3://b/p", &[], &[any, s3]),
        Ok(path_style("https://s3.example", "b"))
    );
    assert_eq!(
        addressed("s3://b/p", &given, &[any, s3]),
        Ok(path_style("https://given.example", "b"))
    );
}

/// Every call, R2's multipart ones too, goes to the bucket's host, which
/// its signature signs, with the key alone in the path after the
/// endpoint's; a listing's path is the endpoint's and `/`.
#[test]
fn virtual_hosted_requests_sign_the_bucket_host() {
    use crate::Bucket;
    use crate::bucket::Headers;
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
            let body = match (request.method.as_str(), request.query.as_str()) {
                ("GET", query) if query.starts_with("list-type=2") => {
                    "<ListBucketResult><Contents><Key>p/k</Key><Size>1</Size>\
                     <LastModified>2026-10-12T23:10:55.123Z</LastModified>\
                     <ETag>\"e\"</ETag></Contents></ListBucketResult>"
                }
                ("POST", "uploads=") => {
                    "<InitiateMultipartUploadResult><UploadId>u</UploadId>\
                                         </InitiateMultipartUploadResult>"
                }
                ("POST", _) => {
                    "<CompleteMultipartUploadResult><ETag>\"m-1\"</ETag>\
                                </CompleteMultipartUploadResult>"
                }
                _ => "x",
            };
            // A HEAD's answer has no body, but its size.
            let size = ("content-length".into(), body.len().to_string());
            Answer::Reply {
                status: 200,
                headers: vec![("etag".into(), "\"e\"".into()), size],
                body: body.into(),
            }
        })
        .await;
        let port = server.host.rsplit_once(':').unwrap().1;
        // To AWS by default, in the region `signed_as_received` signs for,
        // and to an endpoint with a path when forced.
        let aws = "vh-sign.s3.auto.amazonaws.com".to_owned();
        let gateway = format!("vh-sign.s3.test:{port}");
        server.alias(&format!("{aws}:443"));
        server.alias(&gateway);
        let keyed = [("aws_access_key_id", "k"), ("aws_secret_access_key", "s")];
        let mut forced = keyed.to_vec();
        let endpoint = format!("http://s3.test:{port}/gateway/");
        forced.extend([
            ("aws_endpoint", endpoint.as_str()),
            ("aws_virtual_hosted_style_request", "true"),
        ]);
        for (given, host, base) in [(&keyed[..], &aws, ""), (&forced[..], &gateway, "/gateway")] {
            let mut given = given.to_vec();
            given.push(("aws_region", "auto"));
            let (s3, prefix) = S3::with_env("s3://vh-sign/p", &options(&given), &no_env()).unwrap();
            let bucket = Bucket::new(s3, &prefix);
            bucket.put("k", b"x".to_vec(), &[]).await.unwrap();
            bucket.get("k").await.unwrap().unwrap();
            bucket.head("k").await.unwrap().unwrap();
            assert_eq!(bucket.list("").await.unwrap().len(), 1);
            let upload = bucket.begin("m", &Headers::default(), &[]).await.unwrap();
            let etag = bucket.part("m", &upload, 1, "x".into()).await.unwrap();
            bucket.complete("m", &upload, &[(1, etag)]).await.unwrap();
            bucket.abort("m", &upload).await.unwrap();
            bucket.delete("k").await.unwrap();
            let sent: Vec<_> = server
                .take()
                .iter()
                .map(|r| {
                    assert_eq!(r.header("host"), Some(host.as_str()), "{}", r.path);
                    let path = r.path.strip_prefix(base).unwrap().to_owned();
                    (r.method.clone(), path, r.query.clone())
                })
                .collect();
            let call = |method: &str, path: &str, query: &str| {
                (method.to_owned(), path.to_owned(), query.to_owned())
            };
            assert_eq!(
                sent,
                [
                    call("PUT", "/p/k", ""),
                    call("GET", "/p/k", ""),
                    call("HEAD", "/p/k", ""),
                    call("GET", "/", "list-type=2&prefix=p%2F"),
                    call("POST", "/p/m", "uploads="),
                    call("PUT", "/p/m", "partNumber=1&uploadId=u"),
                    call("POST", "/p/m", "uploadId=u"),
                    call("DELETE", "/p/m", "uploadId=u"),
                    call("DELETE", "/p/k", ""),
                ]
            );
        }
    });
}

#[test]
fn an_option_an_s3_bucket_does_not_take_is_refused() {
    let given = options(&[("aws_region", "auto"), ("azure_storage_key", "k")]);
    let Err(Error::Config(message)) = S3::with_env("s3://b/p", &given, &no_env()) else {
        panic!("an Azure option was accepted");
    };
    assert_eq!(
        message,
        "s3:// buckets take aws_endpoint, aws_virtual_hosted_style_request, aws_region, \
         aws_access_key_id, aws_secret_access_key, aws_token, aws_credentials_file, but \
         azure_storage_key is set"
    );
}
