// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use boring::pkey::Id;
use boring::rsa::Rsa;

use super::*;
use crate::fake_http::Answer;
use crate::fake_http::Server;
use crate::fake_http::reply;
use crate::refresh::Timing;
use crate::refresh::tests::PATIENCE;
use crate::refresh::tests::cache_due;
use crate::refresh::tests::end_pause;
use crate::refresh::tests::last_error;
use crate::refresh::tests::patient;
use crate::refresh::tests::requesting;
use crate::refresh::tests::runtime;
use crate::refresh::tests::tokens;
use crate::refresh::tests::until;

const TEST_KEY: &str = include_str!("google_auth-test.pem");

fn service_account(fields: &str) -> String {
    let key = serde_json::to_string(TEST_KEY).unwrap();
    format!(
        r#"{{"type": "service_account", "client_email": "sa@p.iam.gserviceaccount.com",
             "private_key": {key} {fields}}}"#
    )
}

fn test_key() -> PKey<Private> {
    let der = PrivatePkcs8KeyDer::from_pem_slice(TEST_KEY.as_bytes()).unwrap();
    service_account_key(der.secret_pkcs8_der()).unwrap()
}

fn parse(text: &str) -> std::result::Result<Source, String> {
    parse_file(text)
}

#[test]
fn a_token_is_replaced_before_it_expires() {
    let now = Instant::now();
    let token = Token::new("t".into(), now, Duration::from_hours(1));
    assert_eq!(token.refresh_at - now, Duration::from_mins(55));
    assert_eq!(token.expires_at - now, Duration::from_hours(1));
    // A short-lived token, halfway through its lifetime.
    let token = Token::new("t".into(), now, Duration::from_secs(400));
    assert_eq!(token.refresh_at - now, Duration::from_secs(200));
    let token = Token::new("t".into(), now, Duration::ZERO);
    assert_eq!(token.refresh_at, now);
}

#[test]
fn a_token_does_not_show_in_debug_output() {
    let token = Token::new(
        "ya29.secret".into(),
        Instant::now(),
        Duration::from_hours(1),
    );
    let shown = format!("{token:?}");
    assert!(!shown.contains("ya29"), "{shown}");
    assert!(shown.contains("<redacted>"), "{shown}");
}

/// A key file's `token_uri` is checked as `check_credential_url` checks
/// one.
#[test]
fn token_endpoints_are_https_unless_on_loopback() {
    let file = service_account(r#", "token_uri": "http://oauth2.googleapis.com/token""#);
    let Err(message) = parse(&file) else {
        panic!("a cleartext token_uri was accepted");
    };
    assert_eq!(
        message,
        "token_uri \"http://oauth2.googleapis.com/token\" must be https, or http on a loopback \
         address"
    );
}

#[test]
fn credentials_files() {
    let file = service_account(r#", "private_key_id": "k1""#);
    let credentials = Credentials::from_json(&file, Http::new().unwrap()).unwrap();
    assert_eq!(
        credentials.describe(),
        "service account sa@p.iam.gserviceaccount.com"
    );
    let Source::ServiceAccount {
        key_id, token_uri, ..
    } = parse(&file).unwrap()
    else {
        panic!("expected a service account");
    };
    assert_eq!(key_id.as_deref(), Some("k1"));
    assert_eq!(token_uri, TOKEN_URI);
    let file = service_account(r#", "token_uri": "http://127.0.0.1:1/token""#);
    let Source::ServiceAccount { token_uri, .. } = parse(&file).unwrap() else {
        panic!("expected a service account");
    };
    assert_eq!(token_uri, "http://127.0.0.1:1/token");

    for (file, error) in [
        (
            r#"{"type": "service_account", "client_email": "sa@p"}"#.to_owned(),
            "service_account credentials have no private_key",
        ),
        (
            r#"{"type": "service_account", "private_key": "x", "client_email": "sa@p"}"#.to_owned(),
            "private_key: ",
        ),
        (
            r#"{"type": "authorized_user", "client_id": "c", "client_secret": "s",
                "refresh_token": "r"}"#
                .to_owned(),
            "credentials of type \"authorized_user\" are not supported",
        ),
        (
            r#"{"type": "external_account"}"#.to_owned(),
            "credentials of type \"external_account\" are not supported",
        ),
        ("{".to_owned(), "EOF"),
    ] {
        let Err(message) = parse(&file) else {
            panic!("{file} was accepted");
        };
        assert!(message.contains(error), "{message}");
    }
}

#[test]
fn service_account_key_requires_rsa_of_at_least_2048_bits() {
    let rsa = |bits| {
        PKey::from_rsa(Rsa::generate(bits).unwrap())
            .unwrap()
            .private_key_to_der_pkcs8()
            .unwrap()
    };
    assert!(service_account_key(&rsa(1024)).is_err());
    assert!(service_account_key(&rsa(2560)).is_ok());
    let other = PKey::generate(Id::ED25519)
        .unwrap()
        .private_key_to_der_pkcs8()
        .unwrap();
    assert!(service_account_key(&other).is_err());
}

#[test]
fn service_account_key_rejects_trailing_bytes() {
    let der = PrivatePkcs8KeyDer::from_pem_slice(TEST_KEY.as_bytes()).unwrap();
    let mut bytes = der.secret_pkcs8_der().to_vec();
    bytes.push(0);
    assert!(service_account_key(&bytes).is_err());
}

#[test]
fn a_service_account_signs_its_assertion() {
    let key = test_key();
    let audience = "https://oauth2.googleapis.com/token";
    let jwt = assertion(&key, "sa@p", Some("k1"), audience, 1_700_000_000).unwrap();
    let parts: Vec<_> = jwt.split('.').collect();
    assert_eq!(parts.len(), 3);
    let decode = |part: &str| -> serde_json::Value {
        serde_json::from_slice(&URL_SAFE_NO_PAD.decode(part).unwrap()).unwrap()
    };
    assert_eq!(
        decode(parts[0]),
        serde_json::json!({ "alg": "RS256", "typ": "JWT", "kid": "k1" })
    );
    assert_eq!(
        decode(parts[1]),
        serde_json::json!({
            "iss": "sa@p",
            "scope": "https://www.googleapis.com/auth/devstorage.read_write",
            "aud": audience,
            "iat": 1_700_000_000,
            "exp": 1_700_003_600,
        })
    );
    // RS256 is deterministic. Sign the header and claims independently with
    // openssl dgst -sha256 -sign google_auth-test.pem.
    assert_eq!(
        parts[2],
        concat!(
            "Ecgjudqa9sd9Evu06LP4pxrT4PytfOwI11_BojwnDhMMX0gme3RddgK15r4Sb6geg6tZeYiwoUXE",
            "hJ8BrmN9aYFAHE6xYNYRQMeEMUY_KFDxblerFLBO2Bm4Vo1u0ft_Xc5LQJgqCGNEXF_DqHpuQsEh",
            "uib9WheBHRL__iX-gajlKcUxlIXwBH5ilmnVww2HMxh68sUvsqWJRRPqwSPjmdSuhwW7QEEdO7Y1",
            "VwVC0gkSd8caviQJ2DuyfdGlU1sa__ckCX24TYAy6I3rvCgQISRiMWzumk2k32j45hiiDlyVjSdu",
            "2WI4Zk4jrk9quX8ZaCL_NzE6VumF-AZU8M0tCA",
        )
    );

    let jwt = assertion(&key, "sa@p", None, audience, 1_700_000_000).unwrap();
    let header = jwt.split('.').next().unwrap();
    assert_eq!(
        decode(header),
        serde_json::json!({ "alg": "RS256", "typ": "JWT" })
    );
}

/// `status` and `body`, with `Metadata-Flavor: Google` as the metadata
/// server answers.
fn google(status: u16, body: &str) -> Answer {
    Answer::Reply {
        status,
        headers: vec![("metadata-flavor".into(), "Google".into())],
        body: body.into(),
    }
}

/// The metadata server's token `t<n>`.
fn token(n: usize) -> Answer {
    let token = serde_json::json!({ "access_token": format!("t{n}"), "expires_in": 3600 });
    google(200, &token.to_string())
}

/// A metadata server that answers `script` in turn, then `token(n)` to its
/// `n`th request.
async fn tokens_after(script: Vec<Answer>) -> Server {
    Server::serving(move |_, n| script.get(n - 1).cloned().unwrap_or_else(|| token(n))).await
}

/// The tokens of the metadata server at `server`, as on Google Cloud.
fn metadata(server: &Server, timing: Timing) -> Credentials {
    Credentials::over(
        metadata_source(&server.host, true),
        Http::new().unwrap(),
        timing,
    )
}

/// Short limits, for tests that wait through them: a budget of one
/// attempt, and an attempt longer than a stall of a busy machine, so that
/// one answered at once, or a byte the fake server dribbles every 20 ms,
/// is never late for it.
fn quick() -> Timing {
    Timing {
        attempt: Duration::from_millis(600),
        budget: Duration::from_millis(600),
        pause: Duration::from_millis(15),
        max_pause: Duration::from_millis(30),
        ..patient()
    }
}

#[test]
fn a_dribbling_endpoint_is_given_up_on() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, _| Answer::Dribble(Vec::new())).await;
        // Each 600 ms attempt would take over half an hour to read the whole answer, which
        // never pauses for as long as an attempt.
        let credentials = metadata(&endpoint, quick());
        let answers = tokens(&credentials, 5, PATIENCE).await;
        assert!(answers.iter().all(Result::is_err));
        // The same, for the replacement of a valid token.
        cache_due(&credentials, "old");
        end_pause(&credentials);
        let requests = endpoint.requests();
        assert_eq!(credentials.token().await.unwrap(), "old");
        until("the request to fail", || !requesting(&credentials)).await;
        assert_eq!(endpoint.requests(), requests + 1);
        let error = last_error(&credentials);
        assert_eq!(error.as_deref(), Some("no answer within 0.6 s"));
    });
}

#[test]
fn an_error_answer_names_its_status() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, _| google(403, r#"{"error": "nope"}"#)).await;
        let credentials = metadata(&endpoint, quick());
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        let prefix = format!(
            "token from metadata server http://{}/computeMetadata/v1/instance/service-accounts/\
             default/token: 403 nope (",
            endpoint.host
        );
        assert!(message.starts_with(&prefix), "{message}");
    });
}

#[test]
fn a_refusal_that_echoes_the_assertion_does_not_repeat_it() {
    runtime().block_on(async {
        // As an endpoint might: the assertion in its description, with a
        // line break.
        let endpoint = Server::serving(|request, _| {
            let form = String::from_utf8_lossy(&request.body).into_owned();
            let jwt = form
                .split('&')
                .find_map(|pair| pair.strip_prefix("assertion="))
                .unwrap_or("")
                .to_owned();
            let body = serde_json::json!({
                "error": "invalid_grant",
                "error_description": format!("bad\r\n{jwt}"),
            });
            reply(400, &body.to_string())
        })
        .await;
        let uri = format!(r#", "token_uri": "http://{}/token""#, endpoint.host);
        let credentials = Credentials::over(
            parse(&service_account(&uri)).unwrap(),
            Http::new().unwrap(),
            quick(),
        );
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        let prefix = "token from service account sa@p.iam.gserviceaccount.com: 400 \
                      invalid_grant: bad<redacted> (";
        assert!(message.starts_with(prefix), "{message}");
    });
}

#[test]
fn signs_of_google_cloud() {
    let env = |vars: &'static [(&'static str, &'static str)]| {
        move |name: &str| {
            vars.iter()
                .find(|(n, _)| *n == name)
                .map(|(_, v)| (*v).to_owned())
        }
    };
    assert!(!google_cloud(&env(&[]), None));
    assert!(!google_cloud(&env(&[]), Some("Virtual Machine\n")));
    assert!(!google_cloud(&env(&[("GCE_METADATA_HOST", "")]), None));
    assert!(google_cloud(&env(&[]), Some("Google Compute Engine\n")));
    assert!(google_cloud(&env(&[]), Some("Google")));
    assert!(google_cloud(&env(&[("GCE_METADATA_HOST", "h:1")]), None));
    assert!(google_cloud(
        &env(&[("KUBERNETES_SERVICE_HOST", "10.0.0.1")]),
        None
    ));
    // Cloud Run services, jobs and functions, and App Engine.
    assert!(google_cloud(&env(&[("K_SERVICE", "svc")]), None));
    assert!(google_cloud(&env(&[("CLOUD_RUN_JOB", "job")]), None));
    assert!(google_cloud(&env(&[("FUNCTION_TARGET", "main")]), None));
    assert!(google_cloud(&env(&[("FUNCTION_NAME", "f")]), None));
    assert!(google_cloud(&env(&[("GAE_ENV", "standard")]), None));
    assert!(google_cloud(&env(&[("GAE_SERVICE", "default")]), None));
    // Only a metadata server off Google Cloud is probed first.
    let Source::Metadata { probe, .. } = metadata_source("169.254.169.254", false) else {
        panic!("expected a metadata server");
    };
    assert_eq!(probe.as_deref(), Some("169.254.169.254:80"));
    for (host, address) in [
        ("h:8080", "h:8080"),
        ("[::1]", "[::1]:80"),
        ("[::1]:9", "[::1]:9"),
    ] {
        let Source::Metadata { probe, .. } = metadata_source(host, false) else {
            panic!("expected a metadata server");
        };
        assert_eq!(probe.as_deref(), Some(address));
    }
    let Source::Metadata { probe, .. } = metadata_source("169.254.169.254", true) else {
        panic!("expected a metadata server");
    };
    assert_eq!(probe, None);
}

#[test]
fn nothing_at_the_metadata_server_fails_at_once() {
    runtime().block_on(async {
        // Nothing listens on port 1. The pauses are an hour: a retry would
        // outlast the test.
        let source = metadata_source("127.0.0.1:1", false);
        let credentials = Credentials::over(source, Http::new().unwrap(), patient());
        let Ok(Err(Error::Http(message))) = tokio::time::timeout(PATIENCE, credentials.token()).await
        else {
            panic!("expected an error");
        };
        let prefix = "token from metadata server \
                      http://127.0.0.1:1/computeMetadata/v1/instance/service-accounts/default/token: \
                      no credentials found: nothing is at the metadata server 127.0.0.1:1 (";
        assert!(message.starts_with(prefix), "{message}");
        assert!(
            message.ends_with(
                "). Set GOOGLE_APPLICATION_CREDENTIALS to a service account key, or run on \
                 Compute Engine or GKE"
            ),
            "{message}"
        );
    });
}

#[test]
fn a_metadata_server_that_is_there_is_retried() {
    runtime().block_on(async {
        // It accepts connections, then refuses requests in each way a new
        // GKE pod's might.
        let refused = |status| google(status, r#"{"error": "nope"}"#);
        let script = vec![refused(503), Answer::Close, google(429, ""), refused(403)];
        let endpoint = tokens_after(script).await;
        let source = metadata_source(&endpoint.host, false);
        let timing = Timing {
            attempt: Duration::from_secs(5),
            ..patient()
        };
        let credentials = Credentials::over(source, Http::new().unwrap(), timing);
        let token = tokio::time::timeout(PATIENCE, credentials.token()).await;
        assert_eq!(token.unwrap().unwrap(), "t5");
        let path = "/computeMetadata/v1/instance/service-accounts/default/token";
        let received = endpoint.received();
        assert_eq!(received.len(), 5);
        for request in received {
            assert_eq!(request.path, path);
            assert_eq!(request.header("metadata-flavor"), Some("Google"));
        }
    });
}

#[test]
fn a_closed_connection_is_retried() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, _| Answer::Close).await;
        let timing = Timing {
            budget: Duration::from_millis(200),
            pause: Duration::from_millis(10),
            max_pause: Duration::from_millis(20),
            ..patient()
        };
        let credentials = metadata(&endpoint, timing);
        let Ok(Err(Error::Http(message))) =
            tokio::time::timeout(PATIENCE, credentials.token()).await
        else {
            panic!("expected an error");
        };
        assert!(!message.contains("no credentials found"), "{message}");
        assert!(message.contains(" attempts in "), "{message}");
        assert!(endpoint.requests() >= 2, "{message}");
    });
}

#[test]
fn an_answer_that_is_not_googles_fails_at_once() {
    runtime().block_on(async {
        // Another cloud's metadata server, at the same address: on Google
        // Cloud or off it, its answers, a token among them, are not taken
        // and not retried.
        let token = r#"{"access_token":"x","expires_in":60}"#;
        for (status, body, on_google) in [
            (404, "<html>Not Found</html>", false),
            (401, "", true),
            (200, token, true),
        ] {
            let endpoint = Server::serving(move |_, _| reply(status, body)).await;
            let source = metadata_source(&endpoint.host, on_google);
            let credentials = Credentials::over(source, Http::new().unwrap(), patient());
            let Ok(Err(Error::Http(message))) =
                tokio::time::timeout(PATIENCE, credentials.token()).await
            else {
                panic!("expected an error for {status}");
            };
            let expected = format!(
                "token from metadata server http://{}/computeMetadata/v1/instance/\
                 service-accounts/default/token: no credentials found: the {status} answer is \
                 not from Google's metadata server, having no `Metadata-Flavor: Google` \
                 header. Set GOOGLE_APPLICATION_CREDENTIALS to a service account key, or run on \
                 Compute Engine or GKE",
                endpoint.host
            );
            assert_eq!(message, expected);
            assert_eq!(endpoint.requests(), 1);
        }
    });
}

#[test]
fn a_headerless_answer_that_says_to_retry_is_retried() {
    runtime().block_on(async {
        // At the default address, a 429 or 5xx without the header may be a
        // proxy's or a load balancer's: it is retried as Google's are.
        let script = vec![reply(503, ""), reply(429, ""), reply(500, "")];
        let endpoint = tokens_after(script).await;
        let source = metadata_source(&endpoint.host, true);
        let timing = Timing {
            attempt: Duration::from_secs(5),
            ..patient()
        };
        let credentials = Credentials::over(source, Http::new().unwrap(), timing);
        let token = tokio::time::timeout(PATIENCE, credentials.token()).await;
        assert_eq!(token.unwrap().unwrap(), "t4");
        assert_eq!(endpoint.requests(), 4);
    });
}

#[test]
fn a_named_metadata_server_needs_no_header() {
    runtime().block_on(async {
        // GCE_METADATA_HOST names it: a proxy or an emulator that sends no
        // `Metadata-Flavor` is taken at its word, errors and tokens alike.
        let token = r#"{"access_token":"x","expires_in":60}"#;
        let endpoint =
            Server::serving(move |_, n| reply(if n == 1 { 404 } else { 200 }, token)).await;
        let source = metadata_server(Some(&endpoint.host), true);
        let timing = Timing {
            attempt: Duration::from_secs(5),
            ..patient()
        };
        let credentials = Credentials::over(source, Http::new().unwrap(), timing);
        let token = tokio::time::timeout(PATIENCE, credentials.token()).await;
        assert_eq!(token.unwrap().unwrap(), "x");
        assert_eq!(endpoint.requests(), 2);
        // Without a name, the default address requires the header.
        let Source::Metadata { flavor, .. } = metadata_server(None, true) else {
            panic!("expected a metadata server");
        };
        assert!(flavor);
    });
}

#[test]
fn a_replacement_that_is_not_googles_fails() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, _| reply(404, "")).await;
        let credentials = metadata(&endpoint, patient());
        cache_due(&credentials, "old");
        assert_eq!(credentials.token().await.unwrap(), "old");
        until("the request to fail", || !requesting(&credentials)).await;
        let error = last_error(&credentials);
        assert_eq!(
            error.as_deref(),
            Some(
                "the 404 answer is not from Google's metadata server, having no \
                 `Metadata-Flavor: Google` header"
            )
        );
        assert_eq!(endpoint.requests(), 1);
    });
}
