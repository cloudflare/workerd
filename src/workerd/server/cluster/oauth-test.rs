// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn an_answer_is_a_bearer_token_for_its_lifetime() {
    let now = Instant::now();
    // Google's, and Entra ID's v2.0 endpoint's.
    for body in [
        r#"{"access_token": "t", "expires_in": 3599, "token_type": "Bearer"}"#,
        r#"{"token_type": "Bearer", "expires_in": 3599, "ext_expires_in": 3599,
            "access_token": "t"}"#,
    ] {
        let token = parse_token(body.as_bytes(), now).unwrap();
        assert_eq!(token.value, "t");
        assert_eq!(token.expires_at - now, Duration::from_secs(3599));
        assert_eq!(token.expires_at - token.refresh_at, Duration::from_mins(5));
    }
    // No token_type is a bearer token, and any case of Bearer is.
    for body in [
        r#"{"expires_in": 60, "access_token": "a"}"#,
        r#"{"token_type": "bearer", "expires_in": 60, "access_token": "a"}"#,
    ] {
        assert!(parse_token(body.as_bytes(), now).is_ok(), "{body}");
    }
    for (body, error) in [
        (
            r#"{"token_type": "Bearer", "expires_in": 60, "access_token": ""}"#,
            "the answer has an empty access_token",
        ),
        (
            r#"{"token_type": "Bearer", "expires_in": 0, "access_token": "a"}"#,
            "the answer's token has expired",
        ),
        (
            r#"{"token_type": "pop", "expires_in": 60, "access_token": "a"}"#,
            "the answer's token_type is \"pop\", not Bearer",
        ),
    ] {
        assert_eq!(parse_token(body.as_bytes(), now).unwrap_err(), error);
    }
    for body in [
        r#"{"access_token": "a"}"#,
        r#"{"expires_in": 1}"#,
        r#"{"access_token": "t", "expires_in": "600"}"#,
        "<html>",
        r#"{"access_token": "t", "expires_in": -1}"#,
        r#"{"access_token": "t", "expires_in": 1e30}"#,
    ] {
        let error = parse_token(body.as_bytes(), now).unwrap_err();
        assert!(error.starts_with("unexpected answer: "), "{body}: {error}");
    }
    // However long a token claims to last, it is replaced within a day.
    let body = format!(r#"{{"access_token": "t", "expires_in": {}}}"#, u64::MAX);
    let token = parse_token(body.as_bytes(), now).unwrap();
    assert_eq!(token.expires_at - now, Duration::from_hours(24));
    assert_eq!(token.refresh_at - now, Duration::from_mins(24 * 60 - 5));
}

#[test]
fn error_answers_name_their_error_and_description() {
    let oauth = br#"{"error": "invalid_grant", "error_description": "Invalid JWT"}"#;
    assert_eq!(error_text(oauth, None), "invalid_grant: Invalid JWT");
    assert_eq!(
        error_text(br#"{"error": "invalid_grant"}"#, None),
        "invalid_grant"
    );
    assert_eq!(
        error_text(
            br#"{"error": "invalid_client", "error_description": "AADSTS700016: no app",
                 "error_codes": [700016], "trace_id": "x"}"#,
            Some("assertion")
        ),
        "invalid_client: AADSTS700016: no app"
    );
    // Scrubbed (`refresh::scrubbed`) of the request's credential, should
    // the endpoint echo it.
    assert_eq!(
        error_text(
            br#"{"error": "invalid_grant", "error_description": "bad sa.jwt"}"#,
            Some("sa.jwt")
        ),
        "invalid_grant: bad <redacted>"
    );
    // A Google API error.
    let api = br#"{"error": {"code": 403, "status": "PERMISSION_DENIED", "message": "denied"}}"#;
    assert_eq!(error_text(api, None), "PERMISSION_DENIED: denied");
    assert_eq!(
        error_text(br#"{"error": {"code": 404, "message": "gone"}}"#, None),
        "gone"
    );
    // Anything else of a body stays out of messages: it may echo the
    // request's credentials.
    for body in [
        &b"Not Found"[..],
        b"<html>gateway</html>",
        b"Bearer ya29.secret",
        br#"{"authorization": "Bearer ya29.secret"}"#,
        br#"{"error": 401, "echo": "Bearer ya29.secret"}"#,
        b"",
    ] {
        assert_eq!(
            error_text(body, Some("x")),
            "",
            "{}",
            String::from_utf8_lossy(body)
        );
    }
}
