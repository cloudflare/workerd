// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use quote::quote;
use syn::parse_quote;

use super::*;

fn fields_of(
    input: &syn::DeriveInput,
) -> &syn::punctuated::Punctuated<syn::Field, syn::token::Comma> {
    let syn::Data::Struct(data) = &input.data else {
        panic!("expected a struct");
    };
    let syn::Fields::Named(fields) = &data.fields else {
        panic!("expected named fields");
    };
    &fields.named
}

/// The property names, which must have been made without a mistake.
fn names_of(input: &syn::DeriveInput, rule: RenameRule) -> Vec<String> {
    let names = property_names(fields_of(input), rule);
    if let Some(error) = names.error {
        panic!("unexpected error: {error}");
    }
    names.names.into_iter().map(|(_, name)| name).collect()
}

/// The message of the mistake made naming the properties, which there must be.
fn error_of(input: &syn::DeriveInput, rule: RenameRule) -> String {
    property_names(fields_of(input), rule)
        .error
        .expect("expected an error")
        .to_string()
}

/// Asserts that `message` contains `expected`.
fn assert_message(message: &str, expected: &str) {
    assert!(
        message.contains(expected),
        "expected an error containing {expected:?}, got {message:?}"
    );
}

#[test]
fn rename_rule_defaults_to_as_written() {
    assert_eq!(parse_rename_rule(quote! {}).unwrap(), RenameRule::AsWritten);
    assert_eq!(
        parse_rename_rule(quote! { name = "Foo", custom_holds_no_gc_references }).unwrap(),
        RenameRule::AsWritten
    );
}

#[test]
fn rename_rule_leaves_an_unparsable_list_to_typescript_options() {
    // `typescript_options` reports the syntax error; reporting it here too would report it twice.
    assert_eq!(
        parse_rename_rule(quote! { rename_all = "camelCase" name = "Foo" }).unwrap(),
        RenameRule::AsWritten
    );
}

#[test]
fn rename_rule_camel_case() {
    assert_eq!(
        parse_rename_rule(quote! { name = "Foo", rename_all = "camelCase" }).unwrap(),
        RenameRule::CamelCase
    );
}

#[test]
fn rename_rule_rejects_malformed_unknown_and_duplicate() {
    for (attr, expected) in [
        (
            quote! { rename_all },
            "expected `rename_all = \"camelCase\"`",
        ),
        (
            quote! { rename_all("camelCase") },
            "expected `rename_all = \"camelCase\"`",
        ),
        (
            quote! { rename_all = camelCase },
            "expected `rename_all = \"camelCase\"`",
        ),
        (
            quote! { rename_all = "snake_case" },
            "unknown `rename_all` rule",
        ),
        (
            quote! { rename_all = "camelcase" },
            "unknown `rename_all` rule",
        ),
        (
            quote! { rename_all = "camelCase", rename_all = "camelCase" },
            "duplicate `rename_all`",
        ),
    ] {
        let message = parse_rename_rule(attr.clone())
            .expect_err(&format!("accepted {attr}"))
            .to_string();
        assert_message(&message, expected);
    }
}

#[test]
fn names_as_written_keep_the_field_name_without_raw_prefix() {
    let input: syn::DeriveInput = parse_quote! {
        struct S { pub content_type: u32, pub r#type: u32 }
    };
    assert_eq!(
        names_of(&input, RenameRule::AsWritten),
        ["content_type", "type"]
    );
}

#[test]
fn names_in_camel_case() {
    let input: syn::DeriveInput = parse_quote! {
        struct S { pub content_type: u32, pub delay_seconds: u32, pub r#type: u32, pub limit: u32 }
    };
    assert_eq!(
        names_of(&input, RenameRule::CamelCase),
        ["contentType", "delaySeconds", "type", "limit"]
    );
}

#[test]
fn camel_case_drops_each_underscore() {
    let input: syn::DeriveInput = parse_quote! {
        struct S { pub ipv4_addr: u32, pub type_: u32, pub a__b: u32, pub already: u32 }
    };
    assert_eq!(
        names_of(&input, RenameRule::CamelCase),
        ["ipv4Addr", "type", "aB", "already"]
    );
}

#[test]
fn camel_case_rejects_a_leading_underscore() {
    let input: syn::DeriveInput = parse_quote! { struct S { pub _internal_id: u32 } };
    assert_message(
        &error_of(&input, RenameRule::CamelCase),
        "can't start with `_`",
    );
    assert_eq!(names_of(&input, RenameRule::AsWritten), ["_internal_id"]);
    let named: syn::DeriveInput = parse_quote! {
        struct S { #[jsg(name = "internalId")] pub _internal_id: u32 }
    };
    assert_eq!(names_of(&named, RenameRule::CamelCase), ["internalId"]);
}

#[test]
fn explicit_name_wins_over_the_rule() {
    let input: syn::DeriveInput = parse_quote! {
        struct S {
            #[jsg(name = "$id")]
            pub id: u32,
            #[jsg(name = "cacheTTL")]
            pub cache_ttl: u32,
            pub other_field: u32,
        }
    };
    assert_eq!(
        names_of(&input, RenameRule::CamelCase),
        ["$id", "cacheTTL", "otherField"]
    );
    assert_eq!(
        names_of(&input, RenameRule::AsWritten),
        ["$id", "cacheTTL", "other_field"]
    );
}

#[test]
fn field_attr_errors() {
    let cases: [(syn::DeriveInput, &str); 12] = [
        (
            parse_quote! { struct S { #[jsg(rename = "x")] pub a: u32 } },
            "unknown `jsg` field argument",
        ),
        (
            parse_quote! { struct S { #[jsg(name = x)] pub a: u32 } },
            "expected string literal",
        ),
        (
            parse_quote! { struct S { #[jsg(name = "")] pub a: u32 } },
            "a property name can't be empty",
        ),
        (
            parse_quote! { struct S { #[jsg(name = "data-id")] pub a: u32 } },
            "a property name must be an ASCII identifier",
        ),
        (
            parse_quote! { struct S { #[jsg(name = "1st")] pub a: u32 } },
            "a property name must be an ASCII identifier",
        ),
        (
            parse_quote! { struct S { #[jsg(name = "has space")] pub a: u32 } },
            "a property name must be an ASCII identifier",
        ),
        (
            parse_quote! { struct S { #[jsg(name = "__proto__")] pub a: u32 } },
            "`__proto__` can't name a property",
        ),
        (
            parse_quote! { struct S { #[jsg(name = "x", name = "y")] pub a: u32 } },
            "duplicate `name`",
        ),
        (
            parse_quote! { struct S { #[jsg()] pub a: u32 } },
            "expected `#[jsg(name = \"...\")]`",
        ),
        (
            parse_quote! { struct S { pub a: u32, b: u32 } },
            "so each must be `pub`",
        ),
        (
            parse_quote! {
                struct S { pub content_type: u32, #[jsg(name = "contentType")] pub b: u32 }
            },
            "`content_type` already has the property name `contentType`",
        ),
        (
            parse_quote! { struct S { pub a_1: u32, pub a1: u32 } },
            "`a_1` already has the property name `a1`",
        ),
    ];
    for (input, expected) in &cases {
        assert_message(&error_of(input, RenameRule::CamelCase), expected);
    }
}

#[test]
fn a_private_field_is_an_error_but_keeps_its_name() {
    // The conversions are still generated with the field, so the error is the only one reported.
    let input: syn::DeriveInput = parse_quote! { struct S { pub a: u32, b_c: u32 } };
    let names = property_names(fields_of(&input), RenameRule::CamelCase);
    assert_message(
        &names.error.expect("expected an error").to_string(),
        "so each must be `pub`",
    );
    let names: Vec<_> = names.names.into_iter().map(|(_, name)| name).collect();
    assert_eq!(names, ["a", "bC"]);
}

#[test]
fn mistakes_are_all_reported_and_keep_each_name() {
    let input: syn::DeriveInput = parse_quote! {
        struct S { #[jsg(name = "")] pub content_type: u32, #[jsg(rename = "x")] pub b: u32 }
    };
    let names = property_names(fields_of(&input), RenameRule::CamelCase);
    let message = names
        .error
        .expect("expected an error")
        .into_iter()
        .map(|error| error.to_string())
        .collect::<Vec<_>>();
    assert_eq!(message.len(), 2, "{message:?}");
    assert_message(&message[0], "a property name can't be empty");
    assert_message(&message[1], "unknown `jsg` field argument");
    let names: Vec<_> = names.names.into_iter().map(|(_, name)| name).collect();
    assert_eq!(names, ["contentType", "b"]);
}

#[test]
fn camel_case_collision_is_an_error() {
    let input: syn::DeriveInput = parse_quote! {
        struct S { pub content_type: u32, pub contentType: u32 }
    };
    assert_message(
        &error_of(&input, RenameRule::CamelCase),
        "`content_type` already has the property name `contentType`",
    );
    assert_eq!(
        names_of(&input, RenameRule::AsWritten),
        ["content_type", "contentType"]
    );
}

#[test]
fn strip_removes_only_jsg_field_attrs() {
    let mut input: syn::DeriveInput = parse_quote! {
        struct S {
            /// Documented.
            #[jsg(name = "x")]
            #[allow(dead_code)]
            pub a: u32,
        }
    };
    strip_field_attrs(&mut input);
    let syn::Data::Struct(data) = &input.data else {
        panic!("expected a struct");
    };
    let attrs = &data.fields.iter().next().unwrap().attrs;
    assert_eq!(attrs.len(), 2);
    assert!(attrs.iter().all(|attr| !attr.path().is_ident("jsg")));
}
