// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;
use crate::testing::env;
use crate::testing::no_env;
use crate::testing::options;

#[test]
fn a_bucket_url_is_a_name_and_a_prefix() {
    let split = |url| split_bucket_url(url, "az", "container");
    assert_eq!(split("az://c/p/q"), Ok(("c", "p/q")));
    assert_eq!(split("az://c"), Ok(("c", "")));
    assert_eq!(split("az://c/"), Ok(("c", "")));
    let form = "az://<container>[/<prefix>]";
    for url in ["s3://c/p", "azure://c/p", "az:/c", "c/p"] {
        assert_eq!(split(url), Err(format!("expected {form}")), "{url}");
    }
    for url in ["az://", "az:///p", "az://a b/p"] {
        let why = format!("expected a container name in {form}");
        assert_eq!(split(url), Err(why), "{url}");
    }
    assert_eq!(
        bucket_url_forms(),
        "s3://<bucket>[/<prefix>], gs://<bucket>[/<prefix>] or az://<container>[/<prefix>]"
    );
    let Err(Error::Config(message)) = bucket_url("gs:///p", "gs", "bucket") else {
        panic!("an empty bucket name was accepted");
    };
    assert_eq!(
        message,
        "gs:///p: expected a bucket name in gs://<bucket>[/<prefix>]"
    );
}

const NAMES: &Names<'static> = &[
    ("x_region", &["X_REGION"]),
    ("x_key", &["X_KEY"]),
    ("x_endpoint", &["X_ENDPOINT_URL_S", "X_ENDPOINT_URL"]),
];

#[test]
fn an_option_falls_back_to_its_environment_variable() {
    let vars = env(&[("X_REGION", ""), ("X_KEY", "from-env")]);
    let options = Options::new("x", NAMES, &[], &vars).unwrap();
    assert_eq!(options.get("x_key").as_deref(), Some("from-env"));
    // An empty variable is no value.
    assert_eq!(options.get("x_region"), None);
    let Err(Error::Config(message)) = options.required("x_region") else {
        panic!("a missing option was found");
    };
    assert_eq!(message, "set x_region or X_REGION");
    let given = self::options(&[("x_key", "given")]);
    let options = Options::new("x", NAMES, &given, &vars).unwrap();
    assert_eq!(options.get("x_key").as_deref(), Some("given"));
    // An option given empty is unset: the variable does not stand in.
    let given = self::options(&[("x_key", "")]);
    let options = Options::new("x", NAMES, &given, &vars).unwrap();
    assert_eq!(options.get("x_key"), None);
}

#[test]
fn an_option_falls_back_to_the_first_of_its_variables_with_a_value() {
    let endpoint = |given: &[(&str, &str)], vars: &[(&str, &str)]| {
        let (given, vars) = (options(given), env(vars));
        Options::new("x", NAMES, &given, &vars)
            .unwrap()
            .get("x_endpoint")
    };
    let both = [("X_ENDPOINT_URL_S", "s"), ("X_ENDPOINT_URL", "any")];
    assert_eq!(endpoint(&[], &both).as_deref(), Some("s"));
    assert_eq!(endpoint(&[], &both[1..]).as_deref(), Some("any"));
    // An empty variable is no value, and the next one stands in.
    let empty = [("X_ENDPOINT_URL_S", ""), ("X_ENDPOINT_URL", "any")];
    assert_eq!(endpoint(&[], &empty).as_deref(), Some("any"));
    let given = [("x_endpoint", "given")];
    assert_eq!(endpoint(&given, &both).as_deref(), Some("given"));
    assert_eq!(endpoint(&[("x_endpoint", "")], &both), None);
    let vars = no_env();
    let options = Options::new("x", NAMES, &[], &vars).unwrap();
    let Err(Error::Config(message)) = options.required("x_endpoint") else {
        panic!("a missing option was found");
    };
    assert_eq!(
        message,
        "set x_endpoint or X_ENDPOINT_URL_S or X_ENDPOINT_URL"
    );
}

#[test]
fn an_option_the_bucket_does_not_take_is_refused() {
    let vars = no_env();
    let given = options(&[("x_region", "r"), ("y_region", "r")]);
    let refusal = |names: &Names<'_>| match Options::new("x", names, &given, &vars) {
        Err(Error::Config(message)) => message,
        _ => panic!("an unknown option was accepted"),
    };
    assert_eq!(
        refusal(NAMES),
        "x:// buckets take x_region, x_key, x_endpoint, but y_region is set"
    );
    assert_eq!(
        refusal(&[]),
        "x:// buckets take no bucketOptions, but x_region is set"
    );
}

/// Each scheme of `BUCKET_SCHEMES` opens its own backend, which names the
/// scheme and its noun as the table does: a scheme that `open_bucket`
/// misses, or that a backend names otherwise, fails here.
#[test]
fn every_scheme_opens_its_backend() {
    for (scheme, noun) in BUCKET_SCHEMES {
        let url = format!("{scheme}://");
        let Err(Error::Config(why)) = crate::open_bucket(&url, &[]) else {
            panic!("{url} opened");
        };
        let expected = format!("{url}: expected a {noun} name in {scheme}://<{noun}>[/<prefix>]");
        assert_eq!(why, expected);
    }
}
