// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use proc_macro::TokenStream;
use quote::quote;
use quote::quote_spanned;
use syn::spanned::Spanned;

/// Expands `#[jsg_traced]` on a struct or an enum. Unlike `#[jsg_struct]`'s, the field bounds are
/// not higher-ranked: a trace that visits nothing is wrong for a field that holds a GC reference,
/// so such a field must fail to compile, at the field, rather than leave the type without the
/// marker. An enum's bounds cover the fields of every variant.
pub fn generate_traced_impl(item: TokenStream) -> TokenStream {
    generate(item, Kind::Traced)
}

/// Expands `#[jsg_no_gc_references]` on a struct or an enum: `jsg::NoGcReferences`, with each
/// field's type bound by it as `#[jsg_traced]` bounds them by `HoldsNoGcReferences`, and no
/// `Traced`.
pub fn generate_no_gc_references_impl(item: TokenStream) -> TokenStream {
    generate(item, Kind::NoGcReferences)
}

#[derive(Clone, Copy)]
enum Kind {
    Traced,
    NoGcReferences,
}

fn generate(item: TokenStream, kind: Kind) -> TokenStream {
    let input = syn::parse_macro_input!(item as syn::DeriveInput);
    let attribute = match kind {
        Kind::Traced => "#[jsg_traced]",
        Kind::NoGcReferences => "#[jsg_no_gc_references]",
    };
    let fields: Vec<&syn::Field> = match &input.data {
        syn::Data::Struct(data) => data.fields.iter().collect(),
        syn::Data::Enum(data) => data.variants.iter().flat_map(|v| &v.fields).collect(),
        syn::Data::Union(_) => {
            return syn::Error::new(
                input.span(),
                format!("{attribute} takes a struct or an enum"),
            )
            .to_compile_error()
            .into();
        }
    };
    let name = &input.ident;
    let (impl_generics, type_generics, where_clause) = input.generics.split_for_impl();
    let predicates: Vec<_> = where_clause
        .into_iter()
        .flat_map(|clause| &clause.predicates)
        .collect();
    // `Traced` needs each field to be `HoldsNoGcReferences`; the marker only `NoGcReferences`, so
    // that a generic `Wrapper<T>` is `NoGcReferences` wherever `T` is, as the containers are.
    // `HoldsNoGcReferences` is spelled out as its two halves, so that a field holding a GC
    // reference fails the same predicate in both impls and is reported once, whatever the
    // compiler version.
    let traced_bounds = fields.iter().map(|field| {
        let ty = &field.ty;
        quote_spanned! {ty.span()=> #ty: jsg::Traced, #ty: jsg::NoGcReferences,}
    });
    let traced_bounds = quote! { #(#predicates,)* #(#traced_bounds)* };
    let marker_bounds = fields.iter().map(|field| {
        let ty = &field.ty;
        quote_spanned! {ty.span()=> #ty: jsg::NoGcReferences,}
    });
    let marker_bounds = quote! { #(#predicates,)* #(#marker_bounds)* };
    let traced_impl = matches!(kind, Kind::Traced).then(|| {
        quote! {
            #[automatically_derived]
            impl #impl_generics jsg::Traced for #name #type_generics where #traced_bounds {
                fn trace(&self, _visitor: &mut jsg::GcVisitor) {}

                fn holds_gc_references() -> bool { false }
            }
        }
    });

    quote! {
        #input

        #traced_impl

        #[automatically_derived]
        impl #impl_generics jsg::NoGcReferences for #name #type_generics where #marker_bounds {}
    }
    .into()
}
