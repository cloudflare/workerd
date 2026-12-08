// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use percent_encoding::percent_decode_str;

use super::*;
use crate::fake_http::Server;
use crate::fake_http::reply;
use crate::refresh::Source as _;
use crate::refresh::Timing;
use crate::testing::env;
use crate::testing::runtime;
use crate::testing::timing;
use crate::testing::token_file;
use crate::testing::workload_identity;

/// A token endpoint's answer: token `t<n>`, valid for an hour.
fn token_answer(n: usize) -> String {
    serde_json::json!({
        "token_type": "Bearer",
        "expires_in": 3599,
        "ext_expires_in": 3599,
        "access_token": format!("t{n}"),
    })
    .to_string()
}

#[test]
fn the_environment_names_the_identity() {
    let source = |vars: &[(&'static str, String)]| Source::from_env(&env(vars));
    assert!(source(&[]).unwrap().is_none());
    // Empty variables are unset.
    assert!(
        source(&[("AZURE_CLIENT_ID", String::new())])
            .unwrap()
            .is_none()
    );
    // What the AKS webhook sets, the authority with its trailing slash.
    let mut vars = workload_identity(
        "https://login.microsoftonline.com/",
        "/var/run/secrets/azure/tokens/azure-identity-token",
    );
    let aks = source(&vars).unwrap().unwrap();
    assert_eq!(
        aks.url,
        "https://login.microsoftonline.com/tenant/oauth2/v2.0/token"
    );
    assert_eq!(aks.client_id, "client");
    assert_eq!(
        aks.token_file,
        PathBuf::from("/var/run/secrets/azure/tokens/azure-identity-token")
    );
    assert_eq!(
        aks.describe(),
        "Workload Identity client at https://login.microsoftonline.com/tenant/oauth2/v2.0/token"
    );
    // Without AZURE_AUTHORITY_HOST, Azure's public cloud.
    vars.pop();
    assert_eq!(source(&vars).unwrap().unwrap().url, aks.url);
    // Another cloud's authority, without the trailing slash.
    vars.push((
        "AZURE_AUTHORITY_HOST",
        "https://login.microsoftonline.us".into(),
    ));
    assert_eq!(
        source(&vars).unwrap().unwrap().url,
        "https://login.microsoftonline.us/tenant/oauth2/v2.0/token"
    );
}

#[test]
fn a_partial_identity_names_what_it_lacks() {
    let Err(Error::Config(message)) =
        Source::from_env(&env(&[("AZURE_FEDERATED_TOKEN_FILE", "/t")]))
    else {
        panic!("expected a config error");
    };
    assert_eq!(
        message,
        "Workload Identity needs AZURE_CLIENT_ID and AZURE_TENANT_ID set too"
    );
    let vars = [
        ("AZURE_CLIENT_ID", "c".to_owned()),
        ("AZURE_TENANT_ID", "t".to_owned()),
    ];
    let Err(Error::Config(message)) = Source::from_env(&env(&vars)) else {
        panic!("expected a config error");
    };
    assert_eq!(
        message,
        "Workload Identity needs AZURE_FEDERATED_TOKEN_FILE set too"
    );
}

#[test]
fn the_tenant_cannot_change_the_path() {
    for tenant in ["a/b", "../x", "t?x=1", "t#x", "..", ".", "..."] {
        let mut vars = workload_identity("https://login.microsoftonline.com/", "/t");
        vars[1].1 = tenant.into();
        let Err(Error::Config(message)) = Source::from_env(&env(&vars)) else {
            panic!("{tenant} was accepted");
        };
        assert!(message.starts_with("AZURE_TENANT_ID"), "{message}");
    }
    let mut vars = workload_identity("https://login.microsoftonline.com/", "/t");
    vars[1].1 = "contoso.onmicrosoft.com".into();
    assert!(Source::from_env(&env(&vars)).unwrap().is_some());
}

/// The authority is checked as `check_credential_url` checks one, and the
/// token endpoint's path follows its own, which a query or a fragment
/// would swallow.
#[test]
fn an_authority_in_the_clear_must_be_local() {
    let source = |authority| Source::from_env(&env(&workload_identity(authority, "/t")));
    let Err(Error::Config(message)) = source("http://login.example/") else {
        panic!("expected a config error");
    };
    assert_eq!(
        message,
        "AZURE_AUTHORITY_HOST \"http://login.example/\" must be https, or http on a loopback \
         address"
    );
    for authority in [
        "https://login.example/base?x=1",
        "https://login.example/base#x",
    ] {
        let Err(Error::Config(message)) = source(authority) else {
            panic!("{authority} was accepted");
        };
        assert_eq!(
            message,
            "AZURE_AUTHORITY_HOST (a URL with a user name, a password, a query or a fragment) \
             must not hold a query or a fragment"
        );
    }
    let source = source("https://login.example/base/").unwrap().unwrap();
    assert_eq!(
        source.url,
        "https://login.example/base/tenant/oauth2/v2.0/token"
    );
}

#[test]
fn tokens_come_from_the_exchange_of_the_rotated_file() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, n| reply(200, &token_answer(n))).await;
        let path = token_file("azure-rotated", "service-account-token-1\n");
        let authority = format!("http://{}/", endpoint.host);
        let vars = workload_identity(&authority, path.to_str().unwrap());
        let source = Source::from_env(&env(&vars)).unwrap().unwrap();
        let credentials = Credentials::over(source, Http::new().unwrap(), timing());
        assert_eq!(credentials.token().await.unwrap(), "t1");
        // Kubelet replaces the token: the next exchange reads it again.
        std::fs::write(&path, "service-account-token-2").unwrap();
        assert!(credentials.forget("t1"));
        assert_eq!(credentials.token().await.unwrap(), "t2");
        let received = endpoint.received();
        assert_eq!(received.len(), 2);
        for (request, assertion) in received
            .iter()
            .zip(["service-account-token-1", "service-account-token-2"])
        {
            assert_eq!(request.method, "POST");
            assert_eq!(request.path, "/tenant/oauth2/v2.0/token");
            assert_eq!(
                request.header("content-type"),
                Some("application/x-www-form-urlencoded")
            );
            let form: Vec<(String, String)> = url_decoded(&request.body);
            assert_eq!(
                form,
                [
                    ("client_id", "client"),
                    ("scope", "https://storage.azure.com/.default"),
                    (
                        "client_assertion_type",
                        "urn:ietf:params:oauth:client-assertion-type:jwt-bearer"
                    ),
                    ("client_assertion", assertion),
                    ("grant_type", "client_credentials"),
                ]
                .map(|(name, value)| (name.to_owned(), value.to_owned()))
            );
        }
    });
}

/// A form body's fields, decoded.
fn url_decoded(body: &[u8]) -> Vec<(String, String)> {
    let text = std::str::from_utf8(body).unwrap();
    text.split('&')
        .map(|pair| {
            let (name, value) = pair.split_once('=').unwrap();
            let decode = |s: &str| percent_decode_str(s).decode_utf8().unwrap().into_owned();
            (decode(name), decode(value))
        })
        .collect()
}

#[test]
fn a_refusing_endpoint_names_itself_and_its_answer() {
    runtime().block_on(async {
        let answer = r#"{"error": "invalid_client", "error_description": "AADSTS70021: No matching federated identity record found"}"#;
        let endpoint = Server::serving(move |_, _| reply(400, answer)).await;
        let path = token_file("azure-refused", "sa-token");
        let authority = format!("http://{}", endpoint.host);
        let vars = workload_identity(&authority, path.to_str().unwrap());
        let source = Source::from_env(&env(&vars)).unwrap().unwrap();
        let timing = Timing {
            budget: Duration::from_millis(50),
            ..timing()
        };
        let credentials = Credentials::over(source, Http::new().unwrap(), timing);
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        let prefix = format!(
            "token from Workload Identity client at http://{}/tenant/oauth2/v2.0/token: 400 \
             invalid_client: AADSTS70021: No matching federated identity record found (",
            endpoint.host
        );
        assert!(message.starts_with(&prefix), "{message}");
        assert!(endpoint.requests() >= 1);
    });
}

#[test]
fn a_refusal_that_echoes_the_assertion_does_not_repeat_it() {
    runtime().block_on(async {
        let answer = r#"{"error": "invalid_grant", "error_description": "bad sa-token"}"#;
        let endpoint = Server::serving(move |_, _| reply(400, answer)).await;
        let path = token_file("azure-echoed", "sa-token");
        let authority = format!("http://{}", endpoint.host);
        let vars = workload_identity(&authority, path.to_str().unwrap());
        let source = Source::from_env(&env(&vars)).unwrap().unwrap();
        let timing = Timing {
            budget: Duration::from_millis(50),
            ..timing()
        };
        let credentials = Credentials::over(source, Http::new().unwrap(), timing);
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        assert!(
            message.contains(": 400 invalid_grant: bad <redacted> ("),
            "{message}"
        );
        assert!(!message.contains("sa-token"), "{message}");
    });
}

#[test]
fn a_missing_or_empty_token_file_fails_before_a_request() {
    runtime().block_on(async {
        let endpoint = Server::serving(|_, n| reply(200, &token_answer(n))).await;
        let authority = format!("http://{}/", endpoint.host);
        let timing = Timing {
            budget: Duration::from_millis(50),
            ..timing()
        };
        let empty = token_file("azure-empty", " \n");
        for (file, error) in [
            (
                PathBuf::from("/nonexistent/token"),
                "/nonexistent/token: ".to_owned(),
            ),
            (empty.clone(), format!("{} is empty", empty.display())),
        ] {
            let vars = workload_identity(&authority, file.to_str().unwrap());
            let source = Source::from_env(&env(&vars)).unwrap().unwrap();
            let credentials = Credentials::over(source, Http::new().unwrap(), timing);
            let Err(Error::Http(message)) = credentials.token().await else {
                panic!("expected an error");
            };
            assert!(message.contains(&error), "{message}");
        }
        assert_eq!(endpoint.requests(), 0);
    });
}
