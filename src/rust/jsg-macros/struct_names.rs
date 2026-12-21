// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The JavaScript property names of a `#[jsg_struct]`'s fields: the field's name as written, its
//! `camelCase` form under `#[jsg_struct(rename_all = "camelCase")]`, or the name a field's
//! `#[jsg(name = "...")]` gives, which wins over both.

use syn::ext::IdentExt;
use syn::punctuated::Punctuated;

use crate::utils::snake_to_camel;

/// How a `#[jsg_struct]` names the property of a field without `#[jsg(name = "...")]`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RenameRule {
    /// The field's name, without the `r#` of a raw identifier, as C++ `JSG_STRUCT` names a
    /// field's property after the field.
    AsWritten,
    /// The field's name converted from `snake_case` to `camelCase`, as `#[jsg_method]` names a
    /// method: each `_` is dropped and the character after it uppercased, so `content_type` is
    /// `contentType`, `ipv4_addr` is `ipv4Addr` and a trailing `_` disappears (`type_` is
    /// `type`). A field that starts with `_` is an error, since its property would start with a
    /// capital. Two fields that convert to one name, such as `a_1` and `a1`, are an error too.
    CamelCase,
}

/// The `rename_all = "..."` argument of `#[jsg_struct(...)]`, or `AsWritten` without one.
///
/// An argument list that doesn't parse, such as one missing a comma, gives `AsWritten`, as
/// `has_flag` and `extract_name_attribute` give their defaults: `typescript_options`, which parses
/// the same list, reports the syntax error, so that it is reported once.
pub fn parse_rename_rule(attr: proc_macro2::TokenStream) -> syn::Result<RenameRule> {
    let Ok(parsed) = syn::parse::Parser::parse2(
        Punctuated::<syn::Meta, syn::Token![,]>::parse_terminated,
        attr,
    ) else {
        return Ok(RenameRule::AsWritten);
    };
    let mut rule = None;
    for meta in &parsed {
        if !meta.path().is_ident("rename_all") {
            continue;
        }
        let syn::Meta::NameValue(nv) = meta else {
            return Err(syn::Error::new_spanned(
                meta,
                "expected `rename_all = \"camelCase\"`",
            ));
        };
        let syn::Expr::Lit(syn::ExprLit {
            lit: syn::Lit::Str(value),
            ..
        }) = &nv.value
        else {
            return Err(syn::Error::new_spanned(
                &nv.value,
                "expected `rename_all = \"camelCase\"`",
            ));
        };
        if value.value() != "camelCase" {
            return Err(syn::Error::new_spanned(
                value,
                "unknown `rename_all` rule; the only one is \"camelCase\"",
            ));
        }
        if rule.replace(RenameRule::CamelCase).is_some() {
            return Err(syn::Error::new_spanned(&nv.path, "duplicate `rename_all`"));
        }
    }
    Ok(rule.unwrap_or(RenameRule::AsWritten))
}

/// Whether `attr` is a field's `#[jsg(...)]`.
fn is_jsg_field_attr(attr: &syn::Attribute) -> bool {
    attr.path().is_ident("jsg")
}

/// The name a field's `#[jsg(name = "...")]` gives its property, if it has one.
fn explicit_name(field: &syn::Field) -> syn::Result<Option<syn::LitStr>> {
    let mut name: Option<syn::LitStr> = None;
    for attr in field.attrs.iter().filter(|attr| is_jsg_field_attr(attr)) {
        let mut arguments = 0;
        attr.parse_nested_meta(|meta| {
            arguments += 1;
            if !meta.path.is_ident("name") {
                return Err(meta.error("unknown `jsg` field argument; the only one is `name`"));
            }
            let value: syn::LitStr = meta.value()?.parse()?;
            check_property_name(&value)?;
            if name.replace(value).is_some() {
                return Err(meta.error("duplicate `name`"));
            }
            Ok(())
        })?;
        if arguments == 0 {
            return Err(syn::Error::new_spanned(
                attr,
                "expected `#[jsg(name = \"...\")]`",
            ));
        }
    }
    Ok(name)
}

/// Fails unless `name`, a `#[jsg(name = "...")]`, can name a property: a non-empty ASCII
/// identifier (letters, digits, `_` and `$`, not starting with a digit), which the TypeScript
/// generator can write unquoted, and not `__proto__`, which, set as a property, would replace the
/// object's prototype instead.
fn check_property_name(name: &syn::LitStr) -> syn::Result<()> {
    let value = name.value();
    let mut chars = value.chars();
    let Some(first) = chars.next() else {
        return Err(syn::Error::new_spanned(
            name,
            "a property name can't be empty",
        ));
    };
    let is_part = |c: char| c.is_ascii_alphanumeric() || c == '_' || c == '$';
    if first.is_ascii_digit() || !is_part(first) || !chars.all(is_part) {
        return Err(syn::Error::new_spanned(
            name,
            "a property name must be an ASCII identifier: letters, digits, `_` and `$`, not \
             starting with a digit",
        ));
    }
    if value == "__proto__" {
        return Err(syn::Error::new_spanned(
            name,
            "`__proto__` can't name a property",
        ));
    }
    Ok(())
}

/// Adds `error` to `errors`, so that the macro reports every mistake at once.
fn push_error(errors: &mut Option<syn::Error>, error: syn::Error) {
    match errors {
        Some(errors) => errors.combine(error),
        None => *errors = Some(error),
    }
}

/// The property names of a `#[jsg_struct]`'s fields, and the mistakes made naming them.
pub struct PropertyNames<'a> {
    /// Each field, in order, with its property name. A field whose naming is a mistake has the
    /// name it would have without the mistake, so that the macro can still generate the struct's
    /// conversions and report only the mistake.
    pub names: Vec<(&'a syn::Field, String)>,
    /// Every mistake, combined, if there is one.
    pub error: Option<syn::Error>,
}

/// The JavaScript name of each field of `fields`, in order, with the field. Every field is a
/// property, since converting from JavaScript has to initialize it, so a field that isn't `pub`
/// is a mistake, and so are two fields with the same property name and, under
/// `rename_all = "camelCase"`, a field that starts with `_`.
pub fn property_names(
    fields: &Punctuated<syn::Field, syn::token::Comma>,
    rule: RenameRule,
) -> PropertyNames<'_> {
    let mut names: Vec<(&syn::Field, String)> = Vec::new();
    let mut error = None;
    for field in fields {
        let explicit = explicit_name(field).unwrap_or_else(|err| {
            push_error(&mut error, err);
            None
        });
        // Named fields always have an ident; guard is purely defensive.
        let Some(ident) = field.ident.as_ref() else {
            continue;
        };
        if !matches!(field.vis, syn::Visibility::Public(_)) {
            push_error(
                &mut error,
                syn::Error::new_spanned(
                    ident,
                    "a `#[jsg_struct]`'s fields are its properties, so each must be `pub`",
                ),
            );
        }
        // A raw identifier, such as `r#type`, is the property without its `r#`.
        let written = ident.unraw().to_string();
        let name = match (&explicit, rule) {
            (Some(explicit), _) => explicit.value(),
            (None, RenameRule::AsWritten) => written,
            (None, RenameRule::CamelCase) => {
                if written.starts_with('_') {
                    push_error(
                        &mut error,
                        syn::Error::new_spanned(
                            ident,
                            "under `rename_all = \"camelCase\"` a field can't start with `_`; \
                             name its property with `#[jsg(name = \"...\")]`",
                        ),
                    );
                }
                snake_to_camel(&written)
            }
        };
        if let Some((other, _)) = names.iter().find(|(_, other)| *other == name) {
            let other = other
                .ident
                .as_ref()
                .map_or_else(String::new, ToString::to_string);
            let message = format!("`{other}` already has the property name `{name}`");
            push_error(
                &mut error,
                match &explicit {
                    Some(explicit) => syn::Error::new_spanned(explicit, message),
                    None => syn::Error::new_spanned(ident, message),
                },
            );
        }
        names.push((field, name));
    }
    PropertyNames { names, error }
}

/// Removes each field's `#[jsg(...)]` from `input`, which `property_names` has read: no
/// attribute macro defines `jsg`, so the compiler would reject it on the emitted struct.
pub fn strip_field_attrs(input: &mut syn::DeriveInput) {
    let syn::Data::Struct(data) = &mut input.data else {
        return;
    };
    for field in &mut data.fields {
        field.attrs.retain(|attr| !is_jsg_field_attr(attr));
    }
}

#[cfg(test)]
#[path = "struct_names-test.rs"]
mod tests;
