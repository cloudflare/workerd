// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Temporary AWS keys for S3 from a container credentials endpoint: EKS Pod
//! Identity's, or ECS's for a task role. The platform names the endpoint in
//! the environment of each container it gives credentials to, as the AWS
//! SDKs read it:
//!
//! - `AWS_CONTAINER_CREDENTIALS_RELATIVE_URI`, a path on ECS's endpoint
//!   `http://169.254.170.2`; else
//! - `AWS_CONTAINER_CREDENTIALS_FULL_URI`, a whole URL, which EKS Pod
//!   Identity sets to `http://169.254.170.23/v1/credentials`.
//!
//! A request carries an `Authorization` header when the platform gives a
//! token for it: the contents of the file `AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE`
//! names, reread for every request since the platform replaces it, else
//! `AWS_CONTAINER_AUTHORIZATION_TOKEN`. EKS Pod Identity mounts that file in
//! each container of a pod whose service account has an association.
//!
//! A full URL that a token would reach in the clear must be one of these
//! platforms' link-local endpoints or on a loopback address; any other must
//! be `https`.
//!
//! `refresh.rs` caches the keys in use and requests the next before they
//! expire.

use std::path::PathBuf;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use serde::Deserialize;

use crate::Error;
use crate::Result;
use crate::client::iso_ms;
use crate::http::Http;
use crate::http::Payload;
use crate::http::is_loopback;
use crate::refresh;
use crate::refresh::Failure;
use crate::refresh::MAX_ERROR_TEXT;

/// Temporary AWS keys, and where they come from.
pub type Credentials = refresh::Credentials<Source>;
/// Keys and when they are due to be replaced.
pub type Token = refresh::Token<Keys>;

/// ECS's credentials endpoint, which `AWS_CONTAINER_CREDENTIALS_RELATIVE_URI`
/// is a path on.
const ECS_ENDPOINT: &str = "http://169.254.170.2";
/// The hosts a full URL may name over plain HTTP: ECS's endpoint and EKS Pod
/// Identity's, IPv4 and IPv6.
const LINK_LOCAL_HOSTS: [&str; 3] = ["169.254.170.2", "169.254.170.23", "[fd00:ec2::23]"];
/// How to provide credentials, for an error that finds none.
const HINT: &str = "Set AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY or AWS_CREDENTIALS_FILE, or \
                    run on EKS with a Pod Identity association or on ECS with a task role";

/// An access key, its secret, and for temporary keys their session token.
#[derive(Clone, Default, PartialEq, Eq)]
pub struct Keys {
    pub key_id: String,
    pub secret: String,
    pub token: Option<String>,
}

impl std::fmt::Debug for Keys {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Keys")
            .field("key_id", &self.key_id)
            .field("secret", &"<redacted>")
            .field("token", &self.token.as_ref().map(|_| "<redacted>"))
            .finish()
    }
}

/// A container credentials endpoint.
pub struct Source {
    url: String,
    authorization: Authorization,
}

/// What a request's `Authorization` header carries.
#[derive(Debug, PartialEq, Eq)]
enum Authorization {
    None,
    /// The contents of this file, as they are at the request.
    File(PathBuf),
    Value(String),
}

/// An endpoint's answer.
#[derive(Deserialize)]
#[serde(rename_all = "PascalCase")]
struct Answer {
    access_key_id: String,
    secret_access_key: String,
    token: Option<String>,
    expiration: String,
}

impl Source {
    /// The endpoint the environment names (`env`), if it names one.
    pub fn from_env(env: &dyn Fn(&str) -> Option<String>) -> Result<Option<Self>> {
        let env = |name: &str| env(name).filter(|value| !value.is_empty());
        let url = match (
            env("AWS_CONTAINER_CREDENTIALS_RELATIVE_URI"),
            env("AWS_CONTAINER_CREDENTIALS_FULL_URI"),
        ) {
            (Some(path), _) if path.starts_with('/') => format!("{ECS_ENDPOINT}{path}"),
            (Some(path), _) => {
                return Err(Error::Config(format!(
                    "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI {path:?} must start with /"
                )));
            }
            (None, Some(url)) => {
                check_full_uri(&url).map_err(Error::Config)?;
                url
            }
            (None, None) => return Ok(None),
        };
        let authorization = match (
            env("AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE"),
            env("AWS_CONTAINER_AUTHORIZATION_TOKEN"),
        ) {
            (Some(path), _) => Authorization::File(PathBuf::from(path)),
            (None, Some(value)) => Authorization::Value(value),
            (None, None) => Authorization::None,
        };
        Ok(Some(Self { url, authorization }))
    }

    /// The `Authorization` header's value, if a request carries one.
    fn authorization(&self) -> std::result::Result<Option<String>, String> {
        let value = match &self.authorization {
            Authorization::None => return Ok(None),
            Authorization::Value(value) => value.clone(),
            Authorization::File(path) => std::fs::read_to_string(path)
                .map_err(|e| format!("{}: {e}", path.display()))?
                .trim_end()
                .to_owned(),
        };
        if value.contains(['\r', '\n']) {
            return Err("the authorization token holds a line break".into());
        }
        Ok(Some(value))
    }
}

impl refresh::Source for Source {
    type Value = Keys;
    const NOUN: &'static str = "credential";

    fn describe(&self) -> String {
        format!("container credentials endpoint {}", self.url)
    }

    fn hint(&self) -> &'static str {
        HINT
    }

    fn id(value: &Keys) -> &str {
        &value.key_id
    }

    async fn fetch(&self, http: &Http, timeout: Duration) -> std::result::Result<Token, Failure> {
        let authorization = self.authorization()?;
        let headers = match &authorization {
            Some(value) => vec!["authorization".to_owned(), value.clone()],
            None => Vec::new(),
        };
        let body = Payload::Bytes(Vec::new().into());
        let response = http
            .send(
                "GET".into(),
                self.url.clone(),
                headers,
                body,
                None,
                (timeout, timeout),
            )
            .await
            .map_err(|error| error.message)?;
        if response.status != 200 {
            let detail = error_text(&response.body, authorization.as_deref());
            return Err(format!("{} {detail}", response.status)
                .trim_end()
                .to_owned()
                .into());
        }
        Ok(parse_keys(
            &response.body,
            SystemTime::now(),
            Instant::now(),
        )?)
    }
}

/// Refuses a full URL that the authorization token would reach in the clear,
/// unless on a loopback address or one of `LINK_LOCAL_HOSTS`, or that is not
/// an absolute `http` or `https` URL, or that holds a user name or password.
fn check_full_uri(text: &str) -> std::result::Result<(), String> {
    // A URL with a password in it is not repeated.
    let shown = if text.contains('@') {
        "(a URL with a user name or password)".to_owned()
    } else {
        format!("{text:?}")
    };
    let refuse = |why: &str| Err(format!("AWS_CONTAINER_CREDENTIALS_FULL_URI {shown} {why}"));
    let Ok(uri) = text.parse::<http::Uri>() else {
        return refuse("is not an absolute URL");
    };
    let (Some(scheme), Some(authority)) = (uri.scheme_str(), uri.authority()) else {
        return refuse("is not an absolute URL");
    };
    if authority.as_str().contains('@') {
        return refuse("must not hold a user name or password");
    }
    let host = authority.host();
    match scheme {
        "https" => Ok(()),
        "http" if is_loopback(host) || LINK_LOCAL_HOSTS.contains(&host) => Ok(()),
        _ => refuse(
            "must be https, or http on a loopback address or the EKS or ECS credentials endpoint",
        ),
    }
}

/// An endpoint's answer, received at `now` (`instant` on the monotonic
/// clock): the keys, valid until their `Expiration`.
fn parse_keys(
    body: &[u8],
    now: SystemTime,
    instant: Instant,
) -> std::result::Result<Token, String> {
    let answer: Answer =
        serde_json::from_slice(body).map_err(|e| format!("unexpected answer: {e}"))?;
    if answer.access_key_id.is_empty() || answer.secret_access_key.is_empty() {
        return Err("the answer has an empty AccessKeyId or SecretAccessKey".into());
    }
    let expiration = iso_ms(&answer.expiration)
        .map(|ms| UNIX_EPOCH + Duration::from_millis(ms))
        .ok_or_else(|| {
            format!(
                "the answer's Expiration {:?} is not a time",
                answer.expiration
            )
        })?;
    let lifetime = expiration
        .duration_since(now)
        .ok()
        .filter(|lifetime| !lifetime.is_zero())
        .ok_or_else(|| format!("the answer's keys expired at {}", answer.expiration))?;
    let keys = Keys {
        key_id: answer.access_key_id,
        secret: answer.secret_access_key,
        token: answer.token.filter(|token| !token.is_empty()),
    };
    Ok(Token::new(keys, instant, lifetime))
}

/// What an error answer says, at most `MAX_ERROR_TEXT` characters of it: a
/// JSON answer's `code` and `message`, whatever their case, as ECS answers;
/// else the first line of the body, as EKS Pod Identity's agent answers in
/// plain text. Not the request's `authorization` token, should the endpoint
/// echo it.
fn error_text(body: &[u8], authorization: Option<&str>) -> String {
    let text = if let Ok(serde_json::Value::Object(fields)) = serde_json::from_slice(body) {
        let field = |name: &str| {
            fields
                .iter()
                .find(|(key, _)| key.eq_ignore_ascii_case(name))
                .and_then(|(_, value)| value.as_str())
        };
        let parts = [field("code"), field("message")];
        parts.into_iter().flatten().collect::<Vec<_>>().join(": ")
    } else {
        let body = String::from_utf8_lossy(body);
        body.lines().next().unwrap_or("").trim().to_owned()
    };
    let text = match authorization.filter(|token| !token.is_empty()) {
        Some(token) => text.replace(token, "<redacted>"),
        None => text,
    };
    text.chars()
        .filter(|c| !c.is_control())
        .take(MAX_ERROR_TEXT)
        .collect()
}

#[cfg(test)]
#[path = "aws_auth-test.rs"]
mod tests;
