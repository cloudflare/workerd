// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Microsoft Entra ID access tokens for Azure Blob Storage, from AKS
//! Workload Identity. Its webhook sets, in each container of a pod whose
//! service account is federated with a managed identity or an application:
//!
//! - `AZURE_CLIENT_ID` and `AZURE_TENANT_ID`, the identity's client and
//!   tenant;
//! - `AZURE_FEDERATED_TOKEN_FILE`, the file that kubelet keeps the pod's
//!   service account token in, for audience `api://AzureADTokenExchange`;
//! - `AZURE_AUTHORITY_HOST`, the Entra ID endpoint, by default
//!   `https://login.microsoftonline.com/`.
//!
//! A token request is the client credentials grant with the service
//! account token as a JWT client assertion (RFC 7523), for the scope
//! `https://storage.azure.com/.default`. The file is reread for every
//! request, since kubelet replaces the token before it expires. The
//! authority must be `https`, or on a loopback address.
//!
//! The managed identity of a VM, through its instance metadata service, is
//! not a source: on AKS, Workload Identity gives each workload its own
//! identity, where the node's would serve every pod on the node.
//!
//! `refresh.rs` caches the token in use and requests the next; a token the
//! container refuses (401) is dropped there.

use std::path::PathBuf;
use std::time::Duration;
use std::time::Instant;

use crate::Error;
use crate::Result;
use crate::http::Http;
use crate::http::check_credential_url;
use crate::http::parse_endpoint;
use crate::oauth::error_text;
use crate::oauth::parse_token;
use crate::refresh;
use crate::refresh::Failure;
use crate::refresh::form_body;

/// Azure Blob Storage's access tokens, and where they come from.
pub type Credentials = refresh::Credentials<Source>;
/// An access token and when it is due to be replaced.
pub type Token = refresh::Token<String>;

/// Where tokens come from when `AZURE_AUTHORITY_HOST` is not set: Entra
/// ID's endpoint in Azure's public cloud.
const AUTHORITY_HOST: &str = "https://login.microsoftonline.com/";
/// Reading, writing, listing and deleting blobs, as the identity's roles
/// allow.
const SCOPE: &str = "https://storage.azure.com/.default";
/// How to provide credentials, for an error that finds none.
pub const HINT: &str = "Set azure_storage_key or AZURE_STORAGE_KEY, or run on AKS with \
                        Workload Identity, which sets AZURE_CLIENT_ID, AZURE_TENANT_ID and \
                        AZURE_FEDERATED_TOKEN_FILE";

/// An identity federated with a Kubernetes service account.
pub struct Source {
    /// The tenant's token endpoint.
    url: String,
    client_id: String,
    /// The service account token's file.
    token_file: PathBuf,
}

impl Source {
    /// The identity that Workload Identity's variables name (`env`), if they
    /// name one. Setting some of `AZURE_CLIENT_ID`, `AZURE_TENANT_ID` and
    /// `AZURE_FEDERATED_TOKEN_FILE` but not all is an error.
    pub fn from_env(env: &dyn Fn(&str) -> Option<String>) -> Result<Option<Self>> {
        let env = |name: &str| env(name).filter(|value| !value.is_empty());
        let names = [
            "AZURE_CLIENT_ID",
            "AZURE_TENANT_ID",
            "AZURE_FEDERATED_TOKEN_FILE",
        ];
        let [client_id, tenant, token_file] = names.map(env);
        let (Some(client_id), Some(tenant), Some(token_file)) = (&client_id, &tenant, &token_file)
        else {
            let missing: Vec<_> = names.into_iter().filter(|n| env(n).is_none()).collect();
            if missing.len() == names.len() {
                return Ok(None);
            }
            return Err(Error::Config(format!(
                "Workload Identity needs {} set too",
                missing.join(" and ")
            )));
        };
        // One path segment, and not `.` or `..`, which would climb it.
        let valid = |c: char| c.is_ascii_alphanumeric() || c == '-' || c == '.';
        if !tenant.chars().all(valid) || tenant.chars().all(|c| c == '.') {
            return Err(Error::Config(format!(
                "AZURE_TENANT_ID {tenant:?} is not a tenant ID or domain"
            )));
        }
        let authority = env("AZURE_AUTHORITY_HOST").unwrap_or_else(|| AUTHORITY_HOST.into());
        // The token endpoint's path follows the authority's, so a query or
        // a fragment in it would swallow the path.
        parse_endpoint(&authority)
            .map_err(|why| Error::Config(format!("AZURE_AUTHORITY_HOST {why}")))?;
        check_credential_url("AZURE_AUTHORITY_HOST", &authority, &[], "").map_err(Error::Config)?;
        let authority = authority.trim_end_matches('/');
        Ok(Some(Self {
            url: format!("{authority}/{tenant}/oauth2/v2.0/token"),
            client_id: client_id.clone(),
            token_file: PathBuf::from(token_file),
        }))
    }

    /// The service account token, as the file holds it now.
    fn assertion(&self) -> std::result::Result<String, String> {
        let path = &self.token_file;
        let text = std::fs::read_to_string(path).map_err(|e| format!("{}: {e}", path.display()))?;
        let token = text.trim();
        if token.is_empty() {
            return Err(format!("{} is empty", path.display()));
        }
        Ok(token.to_owned())
    }
}

impl refresh::Source for Source {
    type Value = String;
    const NOUN: &'static str = "token";

    fn describe(&self) -> String {
        format!("Workload Identity {} at {}", self.client_id, self.url)
    }

    fn hint(&self) -> &'static str {
        HINT
    }

    fn id(value: &String) -> &str {
        value
    }

    async fn fetch(&self, http: &Http, timeout: Duration) -> std::result::Result<Token, Failure> {
        let assertion = self.assertion()?;
        let body = form_body(&[
            ("client_id", &self.client_id),
            ("scope", SCOPE),
            (
                "client_assertion_type",
                "urn:ietf:params:oauth:client-assertion-type:jwt-bearer",
            ),
            ("client_assertion", &assertion),
            ("grant_type", "client_credentials"),
        ]);
        let detail = |body: &[u8]| error_text(body, Some(&assertion));
        let form = Some(body);
        let answer = refresh::fetch_answer(http, &self.url, Vec::new(), form, timeout, detail);
        Ok(parse_token(&answer.await?, Instant::now())?)
    }
}

#[cfg(test)]
#[path = "azure_auth-test.rs"]
mod tests;
