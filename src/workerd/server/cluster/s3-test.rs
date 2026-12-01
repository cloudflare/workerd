// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(clippy::unwrap_used)]

use std::time::Duration;

use super::*;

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

/// The environment `vars` make.
fn env(vars: &[(&'static str, String)]) -> impl Fn(&str) -> Option<String> {
    let vars = vars.to_vec();
    move |name| {
        vars.iter()
            .find(|(n, _)| *n == name)
            .map(|(_, v)| v.clone())
    }
}

fn options(pairs: &[(&str, &str)]) -> Vec<(String, String)> {
    pairs
        .iter()
        .map(|(name, value)| ((*name).to_owned(), (*value).to_owned()))
        .collect()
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
    let Err(Error::Config(message)) = S3::with_env("s3://bucket/prefix", &options, &env(&[]))
    else {
        panic!("expected a config error");
    };
    assert_eq!(
        message,
        "set aws_secret_access_key or AWS_SECRET_ACCESS_KEY"
    );
    let Err(Error::Config(message)) = S3::with_env("s3://bucket/prefix", &[], &env(&[])) else {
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
fn every_amz_header_is_signed() {
    // The signature botocore's S3SigV4Auth makes of the same request,
    // with payload signing off.
    let mut request = Request {
        method: "PUT",
        host: "s3.us-east-1.amazonaws.com",
        path: "/b/k",
        query: "partNumber=1&uploadId=u",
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
