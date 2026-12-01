// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;
use crate::fake_http::Server;
use crate::fake_http::reply;
use crate::refresh::Source as _;
use crate::refresh::Timing;

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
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

/// An endpoint's answer: keys `k<n>`, valid for an hour from now.
fn keys_answer(n: usize) -> String {
    let expiration = crate::s3::format_rfc3339_nano(unix_ms() + 3_600_000);
    serde_json::json!({
        "AccessKeyId": format!("k{n}"),
        "SecretAccessKey": format!("s{n}"),
        "Token": format!("t{n}"),
        "Expiration": expiration,
        "AccountId": "123456789012",
    })
    .to_string()
}

fn unix_ms() -> i64 {
    let since = SystemTime::now().duration_since(std::time::UNIX_EPOCH);
    i64::try_from(since.unwrap().as_millis()).unwrap()
}

/// A request at most a few seconds, and a pause no test waits through.
fn timing() -> Timing {
    Timing {
        attempt: Duration::from_secs(5),
        budget: Duration::from_secs(5),
        pause: Duration::from_millis(1),
        max_pause: Duration::from_millis(1),
        backoff: Duration::from_hours(1),
        max_backoff: Duration::from_hours(1),
    }
}

/// A token file named `name`, holding `contents`, in the test's own
/// temporary directory.
fn token_file(name: &str, contents: &str) -> PathBuf {
    let root = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
    let path = root.join(format!("aws-auth-{}-{name}", std::process::id()));
    std::fs::write(&path, contents).unwrap();
    path
}

#[test]
fn the_environment_names_the_endpoint() {
    let source = |vars: &[(&'static str, String)]| Source::from_env(&env(vars));
    assert!(source(&[]).unwrap().is_none());
    assert!(
        source(&[("AWS_CONTAINER_CREDENTIALS_FULL_URI", String::new())])
            .unwrap()
            .is_none()
    );
    // EKS Pod Identity.
    let eks = source(&[
        (
            "AWS_CONTAINER_CREDENTIALS_FULL_URI",
            "http://169.254.170.23/v1/credentials".into(),
        ),
        (
            "AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE",
            "/var/run/secrets/pods.eks.amazonaws.com/serviceaccount/eks-pod-identity-token".into(),
        ),
    ])
    .unwrap()
    .unwrap();
    assert_eq!(eks.url, "http://169.254.170.23/v1/credentials");
    assert_eq!(
        eks.authorization,
        Authorization::File(
            "/var/run/secrets/pods.eks.amazonaws.com/serviceaccount/eks-pod-identity-token".into()
        )
    );
    assert_eq!(
        eks.describe(),
        "container credentials endpoint http://169.254.170.23/v1/credentials"
    );
    // ECS: a relative URI wins over a full one, and a token file over a
    // token.
    let ecs = source(&[
        (
            "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI",
            "/v2/credentials/x".into(),
        ),
        (
            "AWS_CONTAINER_CREDENTIALS_FULL_URI",
            "https://example.com/".into(),
        ),
        ("AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE", "/token".into()),
        ("AWS_CONTAINER_AUTHORIZATION_TOKEN", "secret".into()),
    ])
    .unwrap()
    .unwrap();
    assert_eq!(ecs.url, "http://169.254.170.2/v2/credentials/x");
    assert_eq!(ecs.authorization, Authorization::File("/token".into()));
    let token = source(&[
        (
            "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI",
            "/v2/credentials/x".into(),
        ),
        ("AWS_CONTAINER_AUTHORIZATION_TOKEN", "secret".into()),
    ])
    .unwrap()
    .unwrap();
    assert_eq!(token.authorization, Authorization::Value("secret".into()));
    // A relative URI is a path: anything else could name another host.
    let Err(Error::Config(message)) = source(&[(
        "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI",
        "@example.com/x".into(),
    )]) else {
        panic!("expected a config error");
    };
    assert_eq!(
        message,
        "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI \"@example.com/x\" must start with /"
    );
}

#[test]
fn a_full_uri_in_the_clear_must_be_local() {
    for allowed in [
        "https://credentials.example.com/v1",
        "http://169.254.170.2/v2/credentials",
        "http://169.254.170.23/v1/credentials",
        "http://[fd00:ec2::23]/v1/credentials",
        "http://127.0.0.1:8080/creds",
        "http://localhost/creds",
        "http://[::1]:9/creds",
    ] {
        assert_eq!(check_full_uri(allowed), Ok(()), "{allowed}");
    }
    for (refused, why) in [
        ("http://example.com/creds", "must be https"),
        ("http://169.254.169.254/creds", "must be https"),
        ("ftp://127.0.0.1/creds", "must be https"),
        ("https://user:pw@example.com/", "user name or password"),
        ("/v1/credentials", "is not an absolute URL"),
        ("not a url", "is not an absolute URL"),
    ] {
        let error = check_full_uri(refused).unwrap_err();
        assert!(error.contains(why), "{refused}: {error}");
    }
    // A password is not repeated.
    let error = check_full_uri("https://user:hunter2@example.com/").unwrap_err();
    assert!(!error.contains("hunter2"), "{error}");
    let vars = [(
        "AWS_CONTAINER_CREDENTIALS_FULL_URI",
        "http://example.com/".to_owned(),
    )];
    let Err(Error::Config(message)) = Source::from_env(&env(&vars)) else {
        panic!("expected a config error");
    };
    assert!(
        message.starts_with("AWS_CONTAINER_CREDENTIALS_FULL_URI"),
        "{message}"
    );
}

#[test]
fn an_answer_is_keys_until_their_expiration() {
    let now = SystemTime::now();
    let instant = Instant::now();
    let in_an_hour = crate::s3::format_rfc3339_nano(unix_ms() + 3_600_000);
    let body = format!(
        r#"{{"AccessKeyId": "ASIA", "SecretAccessKey": "s", "Token": "t",
             "Expiration": "{in_an_hour}", "RoleArn": "arn:aws:iam::1:role/r"}}"#
    );
    let token = parse_keys(body.as_bytes(), now, instant).unwrap();
    assert_eq!(
        token.value,
        Keys {
            key_id: "ASIA".into(),
            secret: "s".into(),
            token: Some("t".into()),
        }
    );
    let lifetime = token.expires_at - instant;
    assert!(
        lifetime > Duration::from_mins(59) && lifetime <= Duration::from_hours(1),
        "{lifetime:?}"
    );
    assert_eq!(token.expires_at - token.refresh_at, Duration::from_mins(5));
    // Long-term keys from a test endpoint carry no token.
    let body = format!(
        r#"{{"AccessKeyId": "AKIA", "SecretAccessKey": "s", "Expiration": "{in_an_hour}"}}"#
    );
    assert_eq!(
        parse_keys(body.as_bytes(), now, instant)
            .unwrap()
            .value
            .token,
        None
    );
    for (body, error) in [
        (
            r#"{"AccessKeyId": "a", "SecretAccessKey": "s", "Expiration": "2000-01-01T00:00:00Z"}"#,
            "the answer's keys expired at 2000-01-01T00:00:00Z",
        ),
        (
            r#"{"AccessKeyId": "a", "SecretAccessKey": "s", "Expiration": "soon"}"#,
            "the answer's Expiration \"soon\" is not a time",
        ),
        (
            r#"{"AccessKeyId": "", "SecretAccessKey": "s", "Expiration": "2100-01-01T00:00:00Z"}"#,
            "the answer has an empty AccessKeyId or SecretAccessKey",
        ),
    ] {
        assert_eq!(
            parse_keys(body.as_bytes(), now, instant).unwrap_err(),
            error
        );
    }
    let error = parse_keys(br#"{"AccessKeyId": "a"}"#, now, instant).unwrap_err();
    assert!(error.starts_with("unexpected answer: "), "{error}");
}

#[test]
fn keys_do_not_show_in_debug_output() {
    let keys = Keys {
        key_id: "ASIA".into(),
        secret: "very secret".into(),
        token: Some("session".into()),
    };
    let shown = format!("{keys:?}");
    assert!(shown.contains("ASIA"), "{shown}");
    assert!(
        !shown.contains("very secret") && !shown.contains("session"),
        "{shown}"
    );
}

#[test]
fn error_answers_name_their_code_and_message() {
    assert_eq!(
        error_text(
            br#"{"code": "AccessDeniedException", "message": "no association"}"#,
            None
        ),
        "AccessDeniedException: no association"
    );
    assert_eq!(
        error_text(
            br#"{"Code": "InvalidToken", "Message": "bad", "Echo": "secret"}"#,
            None
        ),
        "InvalidToken: bad"
    );
    // EKS Pod Identity's agent answers in plain text: its first line.
    assert_eq!(
        error_text(b"Service account token cannot be empty\nmore\n", None),
        "Service account token cannot be empty"
    );
    // Never the request's token, should the endpoint echo it.
    assert_eq!(
        error_text(b"invalid token: pod-token-123", Some("pod-token-123")),
        "invalid token: <redacted>"
    );
    assert_eq!(
        error_text(
            br#"{"message": "bad pod-token-123"}"#,
            Some("pod-token-123")
        ),
        "bad <redacted>"
    );
    // No control characters, which could forge or garble a log line.
    assert_eq!(
        error_text(br#"{"message": "bad\u001b[2K\rok\ttoken"}"#, None),
        "bad[2Koktoken"
    );
    assert_eq!(error_text(b"", None), "");
    let long = format!(r#"{{"message": "{}"}}"#, "x".repeat(500));
    assert_eq!(error_text(long.as_bytes(), None).len(), MAX_ERROR_TEXT);
}

#[test]
fn keys_come_from_the_endpoint_with_the_token_file() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, n| reply(200, &keys_answer(n))).await;
        let path = token_file("rotated", "pod-identity-token-1\n");
        let vars = [
            (
                "AWS_CONTAINER_CREDENTIALS_FULL_URI",
                format!("http://{}/v1/credentials", endpoint.host),
            ),
            (
                "AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE",
                path.display().to_string(),
            ),
        ];
        let source = Source::from_env(&env(&vars)).unwrap().unwrap();
        let credentials = Credentials::over(source, Http::new().unwrap(), timing());
        let keys = credentials.token().await.unwrap();
        assert_eq!(
            keys,
            Keys {
                key_id: "k1".into(),
                secret: "s1".into(),
                token: Some("t1".into()),
            }
        );
        // The platform replaces the token file: the next request reads it
        // again.
        std::fs::write(&path, "pod-identity-token-2").unwrap();
        assert!(credentials.forget("k1"));
        assert_eq!(credentials.token().await.unwrap().key_id, "k2");
        let received = endpoint.received();
        assert_eq!(received.len(), 2);
        for (request, token) in received
            .iter()
            .zip(["pod-identity-token-1", "pod-identity-token-2"])
        {
            assert_eq!(request.method, "GET");
            assert_eq!(request.path, "/v1/credentials");
            assert_eq!(request.header("authorization"), Some(token));
        }
    });
}

#[test]
fn a_failing_endpoint_names_itself_and_its_answer() {
    runtime().block_on(async {
        let answer = r#"{"code": "AccessDeniedException", "message": "no association"}"#;
        let endpoint = Server::serving(move |_, _| reply(400, answer)).await;
        let url = format!("http://{}/v1/credentials", endpoint.host);
        let source = Source {
            url: url.clone(),
            authorization: Authorization::None,
        };
        let timing = Timing {
            budget: Duration::from_millis(50),
            ..timing()
        };
        let credentials = Credentials::over(source, Http::new().unwrap(), timing);
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        let prefix = format!(
            "credential from container credentials endpoint {url}: 400 AccessDeniedException: \
             no association ("
        );
        assert!(message.starts_with(&prefix), "{message}");
        assert!(endpoint.requests() >= 1);
        assert!(endpoint.received()[0].header("authorization").is_none());
    });
}

#[test]
fn a_missing_token_file_fails_the_request() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, n| reply(200, &keys_answer(n))).await;
        let source = Source {
            url: format!("http://{}/", endpoint.host),
            authorization: Authorization::File("/nonexistent/token".into()),
        };
        let timing = Timing {
            budget: Duration::from_millis(50),
            ..timing()
        };
        let credentials = Credentials::over(source, Http::new().unwrap(), timing);
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        assert!(message.contains("/nonexistent/token: "), "{message}");
        assert_eq!(endpoint.requests(), 0);
        // A token with a line break in it is never sent.
        let path = token_file("line-break", "one\ntwo");
        let source = Source {
            url: format!("http://{}/", endpoint.host),
            authorization: Authorization::File(path),
        };
        assert_eq!(
            source.authorization().unwrap_err(),
            "the authorization token holds a line break"
        );
    });
}
