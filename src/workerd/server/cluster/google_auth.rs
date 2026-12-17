// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! OAuth 2.0 access tokens for Cloud Storage, from the service account key
//! `GOOGLE_APPLICATION_CREDENTIALS` names, else from the metadata server of
//! the Compute Engine VM or GKE pod the process runs on. GKE's Workload
//! Identity serves the token of the pod's Kubernetes service account there.
//!
//! A service account key signs a JWT that its token endpoint exchanges for a
//! token (the JWT bearer grant, RFC 7523). Other kinds of credentials file
//! are refused. A key's token endpoint must be `https`, or on a loopback
//! address.
//!
//! `refresh.rs` caches the token in use and requests the next; a token the
//! bucket refuses (401) is dropped there. The metadata server of a new GKE
//! pod may refuse requests for its first seconds, which the retries of a
//! first token there cover.
//!
//! Off Google Cloud, the metadata server is not there: when nothing suggests
//! that it is (`google_cloud`), the first request for a first token from it
//! is preceded by a connection to it, and when that is refused or does not
//! connect within a second, the request gives up at once, saying how to
//! provide credentials, instead of retrying. At the default address, on
//! Google Cloud or off it, an answer without Google's `Metadata-Flavor:
//! Google` header is from another server there, such as another cloud's
//! metadata server, unless its status says to try again (429, 5xx): a first
//! token is given up on at once in the same way, and any other request
//! fails. A metadata server `GCE_METADATA_HOST` names, such as a proxy or an
//! emulator, need not send the header.

use std::path::Path;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use base64::Engine;
use base64::engine::general_purpose::URL_SAFE_NO_PAD;
use boring::hash::MessageDigest;
use boring::pkey::PKey;
use boring::pkey::Private;
use boring::rsa::Padding;
use boring::sign::Signer;
use der::Decode;
use rustls::pki_types::PrivatePkcs8KeyDer;
use rustls::pki_types::pem::PemObject;
use serde::Deserialize;

use crate::Error;
use crate::Result;
use crate::http::Http;
use crate::http::Payload;
use crate::http::check_credential_url;
use crate::oauth::error_text;
use crate::oauth::parse_token;
use crate::refresh;
use crate::refresh::Failure;
use crate::refresh::form_body;

/// Cloud Storage's access tokens, and where they come from.
pub type Credentials = refresh::Credentials<Source>;
/// An access token and when it is due to be replaced.
pub type Token = refresh::Token<String>;

/// The metadata server's address on Compute Engine and GKE, unless
/// `GCE_METADATA_HOST` names another.
pub const METADATA_HOST: &str = "169.254.169.254";
/// Where a key without a `token_uri` exchanges its JWT.
const TOKEN_URI: &str = "https://oauth2.googleapis.com/token";
/// Reading, writing, listing and deleting objects.
const SCOPE: &str = "https://www.googleapis.com/auth/devstorage.read_write";
/// The lifetime a service account's JWT asks for, the most Google allows.
const JWT_LIFETIME_S: u64 = 3600;

/// Where tokens come from.
pub enum Source {
    /// A service account's key: it signs a JWT that `token_uri` exchanges.
    ServiceAccount {
        email: String,
        key_id: Option<String>,
        key: PKey<Private>,
        token_uri: String,
    },
    /// The metadata server's token endpoint; with `probe`, its `host:port`,
    /// which may have nothing there. With `flavor`, an answer that is not
    /// to be retried must carry `Metadata-Flavor: Google`.
    Metadata {
        url: String,
        probe: Option<String>,
        flavor: bool,
    },
}

/// The fields of a credentials file this reads.
#[derive(Deserialize)]
struct File {
    #[serde(rename = "type")]
    kind: String,
    client_email: Option<String>,
    private_key: Option<String>,
    private_key_id: Option<String>,
    token_uri: Option<String>,
}

impl Credentials {
    /// The credentials file at `path`, whose tokens come over `http`.
    pub fn from_file(path: &Path, http: Http) -> Result<Self> {
        let shown = path.display();
        let text =
            std::fs::read_to_string(path).map_err(|e| Error::Config(format!("{shown}: {e}")))?;
        Self::from_json(&text, http).map_err(|e| Error::Config(format!("{shown}: {e}")))
    }

    /// A credentials file's contents.
    pub fn from_json(text: &str, http: Http) -> std::result::Result<Self, String> {
        Ok(Self::new(parse_file(text)?, http))
    }

    /// The metadata server at `named`, `host[:port]` from
    /// `GCE_METADATA_HOST`, else at `METADATA_HOST` (`metadata_server`).
    pub fn metadata(named: Option<&str>, on_google: bool, http: Http) -> Self {
        Self::new(metadata_server(named, on_google), http)
    }
}

impl refresh::Source for Source {
    type Value = String;
    const NOUN: &'static str = "token";

    fn describe(&self) -> String {
        match self {
            Self::ServiceAccount { email, .. } => format!("service account {email}"),
            Self::Metadata { url, .. } => format!("metadata server {url}"),
        }
    }

    fn hint(&self) -> &'static str {
        HINT
    }

    fn id(value: &String) -> &str {
        value
    }

    /// Off Google Cloud, a connection to the metadata server first.
    async fn check(&self) -> std::result::Result<(), String> {
        match self {
            Self::Metadata {
                probe: Some(address),
                ..
            } => probe(address).await,
            _ => Ok(()),
        }
    }

    async fn fetch(&self, http: &Http, timeout: Duration) -> std::result::Result<Token, Failure> {
        let form = || {
            let content_type = "application/x-www-form-urlencoded";
            vec!["content-type".to_owned(), content_type.to_owned()]
        };
        let (method, url, headers, body, assertion) = match self {
            Self::ServiceAccount {
                email,
                key_id,
                key,
                token_uri,
            } => {
                let jwt = assertion(key, email, key_id.as_deref(), token_uri, unix_s())?;
                let body = form_body(&[
                    ("grant_type", "urn:ietf:params:oauth:grant-type:jwt-bearer"),
                    ("assertion", &jwt),
                ]);
                ("POST", token_uri.clone(), form(), body, Some(jwt))
            }
            Self::Metadata { url, .. } => (
                "GET",
                url.clone(),
                vec!["metadata-flavor".into(), "Google".into()],
                String::new(),
                None,
            ),
        };
        let body = Payload::Bytes(body.into_bytes().into());
        let response = http
            .send(method.into(), url, headers, body, None, (timeout, timeout))
            .await
            .map_err(|error| error.message)?;
        let retryable = response.status == 429 || response.status >= 500;
        let flavor = matches!(self, Self::Metadata { flavor: true, .. });
        if flavor && !retryable && response.metadata_flavor != "Google" {
            return Err(Failure {
                text: format!(
                    "the {} answer is not from Google's metadata server, having no \
                     `Metadata-Flavor: Google` header",
                    response.status
                ),
                retry: false,
            });
        }
        if response.status != 200 {
            let detail = error_text(&response.body, assertion.as_deref());
            return Err(format!("{} {detail}", response.status).into());
        }
        Ok(parse_token(&response.body, Instant::now())?)
    }
}

/// A credentials file's contents as the source of its tokens.
fn parse_file(text: &str) -> std::result::Result<Source, String> {
    let file: File = serde_json::from_str(text).map_err(|e| e.to_string())?;
    let required = |value: Option<String>, name: &str| {
        value
            .filter(|v| !v.is_empty())
            .ok_or_else(|| format!("{} credentials have no {name}", file.kind))
    };
    let token_uri = file.token_uri.clone().unwrap_or_else(|| TOKEN_URI.into());
    if file.kind != "service_account" {
        return Err(format!(
            "credentials of type {:?} are not supported: use a service account key or the \
             metadata server",
            file.kind
        ));
    }
    check_credential_url("token_uri", &token_uri, &[], "")?;
    let pem = required(file.private_key.clone(), "private_key")?;
    let der = PrivatePkcs8KeyDer::from_pem_slice(pem.as_bytes())
        .map_err(|e| format!("private_key: {e}"))?;
    let key =
        service_account_key(der.secret_pkcs8_der()).map_err(|e| format!("private_key: {e}"))?;
    Ok(Source::ServiceAccount {
        email: required(file.client_email.clone(), "client_email")?,
        key_id: file.private_key_id.clone(),
        key,
        token_uri,
    })
}

/// The metadata server at `named`, which `GCE_METADATA_HOST` names, else at
/// `METADATA_HOST`, where an answer without `Metadata-Flavor: Google` is from
/// something else. Unless `on_google`, which says the process runs on Google
/// Cloud, a first token is not waited for when nothing is there.
fn metadata_server(named: Option<&str>, on_google: bool) -> Source {
    let mut source = metadata_source(named.unwrap_or(METADATA_HOST), on_google);
    if let Source::Metadata { flavor, .. } = &mut source {
        *flavor = named.is_none();
    }
    source
}

/// The metadata server at `host`, as at the default address.
fn metadata_source(host: &str, on_google: bool) -> Source {
    let url = format!("http://{host}/computeMetadata/v1/instance/service-accounts/default/token");
    let probe = (!on_google).then(|| {
        let port = if host.rsplit_once(':').is_some_and(|(_, p)| !p.contains(']')) {
            ""
        } else {
            ":80"
        };
        format!("{host}{port}")
    });
    Source::Metadata {
        url,
        probe,
        flavor: true,
    }
}

/// How long a connection to a metadata server that may not be there has.
const PROBE_TIMEOUT: Duration = Duration::from_secs(1);
/// How to provide credentials, for an error that finds none.
const HINT: &str =
    "Set GOOGLE_APPLICATION_CREDENTIALS to a service account key, or run on Compute Engine or GKE";

/// Connects to the metadata server at `address`, `host:port`, which may not
/// be there: an error when nothing answers within `PROBE_TIMEOUT`.
async fn probe(address: &str) -> std::result::Result<(), String> {
    let connected = tokio::time::timeout(PROBE_TIMEOUT, tokio::net::TcpStream::connect(address));
    let problem = match connected.await {
        Ok(Ok(_)) => return Ok(()),
        Ok(Err(e)) => e.to_string(),
        Err(_) => format!("no connection within {} s", PROBE_TIMEOUT.as_secs()),
    };
    Err(format!(
        "no credentials found: nothing is at the metadata server {address} ({problem}). {HINT}"
    ))
}

/// Variables that suggest Google Cloud when set: `GCE_METADATA_HOST`,
/// Kubernetes', and those of Cloud Run services and jobs, Cloud Run functions
/// and App Engine.
const GOOGLE_CLOUD_VARIABLES: [&str; 8] = [
    "GCE_METADATA_HOST",
    "KUBERNETES_SERVICE_HOST",
    "K_SERVICE",
    "CLOUD_RUN_JOB",
    "FUNCTION_TARGET",
    "FUNCTION_NAME",
    "GAE_ENV",
    "GAE_SERVICE",
];

/// Whether the process runs on Google Cloud, where a metadata server may
/// refuse connections for a pod's first seconds: one of
/// `GOOGLE_CLOUD_VARIABLES` is set, or the machine's DMI product name,
/// `dmi_product`, is Google's.
pub fn google_cloud(env: &dyn Fn(&str) -> Option<String>, dmi_product: Option<&str>) -> bool {
    let set = |name| env(name).is_some_and(|value| !value.is_empty());
    GOOGLE_CLOUD_VARIABLES.into_iter().any(set)
        || dmi_product.is_some_and(|name| name.trim().starts_with("Google"))
}

/// The DMI product name of the machine, where Linux shows it.
pub fn dmi_product() -> Option<String> {
    std::fs::read_to_string("/sys/class/dmi/id/product_name").ok()
}

fn service_account_key(der: &[u8]) -> std::result::Result<PKey<Private>, &'static str> {
    const INVALID: &str = "invalid or unsupported PKCS#8 RSA private key";
    // d2i accepts trailing bytes. Require exactly one DER object.
    // TODO(cleanup): Once we pick up https://github.com/cloudflare/boring/pull/648,
    // use private_key_from_pkcs8_exact and drop the direct der dependency.
    der::AnyRef::from_der(der).map_err(|_| INVALID)?;
    let key = PKey::private_key_from_pkcs8(der).map_err(|_| INVALID)?;
    let rsa = key.rsa().map_err(|_| INVALID)?;
    // Accept valid RSA keys of at least 2048 bits, including sizes ring did not support.
    if key.bits() < 2048 || !rsa.check_key().map_err(|_| INVALID)? {
        return Err(INVALID);
    }
    Ok(key)
}

/// The JWT a service account signs to ask `audience` for a token at
/// `now_s`, in seconds since the epoch.
pub fn assertion(
    key: &PKey<Private>,
    email: &str,
    key_id: Option<&str>,
    audience: &str,
    now_s: u64,
) -> std::result::Result<String, String> {
    let mut header = serde_json::json!({ "alg": "RS256", "typ": "JWT" });
    if let Some(key_id) = key_id {
        header["kid"] = key_id.into();
    }
    let claims = serde_json::json!({
        "iss": email,
        "scope": SCOPE,
        "aud": audience,
        "iat": now_s,
        "exp": now_s + JWT_LIFETIME_S,
    });
    let signed = format!(
        "{}.{}",
        URL_SAFE_NO_PAD.encode(header.to_string()),
        URL_SAFE_NO_PAD.encode(claims.to_string())
    );
    let signature = Signer::new(MessageDigest::sha256(), key)
        .and_then(|mut signer| {
            signer.set_rsa_padding(Padding::PKCS1)?;
            signer.sign_oneshot_to_vec(signed.as_bytes())
        })
        .map_err(|_| "could not sign the JWT".to_owned())?;
    Ok(format!("{signed}.{}", URL_SAFE_NO_PAD.encode(signature)))
}

fn unix_s() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs()
}

#[cfg(test)]
#[path = "google_auth-test.rs"]
mod tests;
