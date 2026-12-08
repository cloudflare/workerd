// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The answers of an OAuth 2.0 token endpoint (RFC 6749, section 5), as
//! Cloud Storage's token endpoint and metadata server (`google_auth.rs`)
//! and Entra ID (`azure_auth.rs`) give them.

use std::time::Duration;
use std::time::Instant;

use serde::Deserialize;

use crate::refresh::Token;
use crate::refresh::scrubbed;

/// A token answer.
#[derive(Deserialize)]
struct Answer {
    access_token: String,
    expires_in: u64,
    token_type: Option<String>,
}

/// A token answer, received at `now`: a bearer token, valid for
/// `expires_in` seconds. An answer without `token_type` is a bearer token
/// too.
pub fn parse_token(body: &[u8], now: Instant) -> std::result::Result<Token<String>, String> {
    let answer: Answer =
        serde_json::from_slice(body).map_err(|e| format!("unexpected answer: {e}"))?;
    if answer.access_token.is_empty() {
        return Err("the answer has an empty access_token".into());
    }
    if let Some(kind) = answer
        .token_type
        .filter(|kind| !kind.eq_ignore_ascii_case("bearer"))
    {
        return Err(format!("the answer's token_type is {kind:?}, not Bearer"));
    }
    if answer.expires_in == 0 {
        return Err("the answer's token has expired".into());
    }
    let lifetime = Duration::from_secs(answer.expires_in);
    Ok(Token::new(answer.access_token, now, lifetime))
}

/// What an error answer says (`refresh::scrubbed`): OAuth's `error` and
/// `error_description`, or a Google API error's `status` and `message`.
/// Nothing else of the body, nor `secret`, the request's credential: an
/// endpoint may echo it.
pub fn error_text(body: &[u8], secret: Option<&str>) -> String {
    #[derive(Deserialize)]
    #[serde(untagged)]
    enum Detail {
        OAuth(String),
        Api {
            status: Option<String>,
            message: Option<String>,
        },
    }
    #[derive(Deserialize)]
    struct ErrorAnswer {
        error: Detail,
        error_description: Option<String>,
    }
    let Ok(ErrorAnswer {
        error,
        error_description,
    }) = serde_json::from_slice(body)
    else {
        return String::new();
    };
    let parts = match error {
        Detail::OAuth(error) => [Some(error), error_description],
        Detail::Api { status, message } => [status, message],
    };
    let text = parts.into_iter().flatten().collect::<Vec<_>>().join(": ");
    scrubbed(&text, secret)
}

#[cfg(test)]
#[path = "oauth-test.rs"]
mod tests;
