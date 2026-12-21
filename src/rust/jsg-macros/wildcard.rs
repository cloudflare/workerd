// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `#[jsg_wildcard_property]`: the getter and query callbacks of a wildcard property.

use proc_macro::TokenStream;
use quote::quote;
use quote::quote_spanned;
use syn::FnArg;
use syn::ItemFn;
use syn::spanned::Spanned;

use crate::utils::is_lock_ref;

/// The name of the getter callback that `#[jsg_wildcard_property]` generates for `fn_name`.
pub fn getter_callback_name(fn_name: &syn::Ident) -> syn::Ident {
    syn::Ident::new(
        &format!("{fn_name}_wildcard_getter_callback"),
        fn_name.span(),
    )
}

/// The name of the query callback that `#[jsg_wildcard_property]` generates for `fn_name`.
pub fn query_callback_name(fn_name: &syn::Ident) -> syn::Ident {
    syn::Ident::new(
        &format!("{fn_name}_wildcard_query_callback"),
        fn_name.span(),
    )
}

/// Expands `#[jsg_wildcard_property]` on `item`, a method taking `&self`, optionally a
/// `&mut jsg::Lock`, and the property name as a `String`, `&str`, `jsg::Wtf8String` or
/// `&jsg::Wtf8String`, and returning `Option<T>` or `Result<Option<T>, E>`.
pub fn expand(attr: TokenStream, item: TokenStream) -> TokenStream {
    let input_fn = syn::parse_macro_input!(item as ItemFn);
    let fn_name = &input_fn.sig.ident;
    let getter_name = getter_callback_name(fn_name);
    let query_name = query_callback_name(fn_name);

    let signature = if attr.is_empty() {
        Signature::parse(&input_fn)
    } else {
        Err(syn::Error::new_spanned(
            proc_macro2::TokenStream::from(attr),
            "#[jsg_wildcard_property] takes no arguments",
        ))
    };
    let signature = match signature {
        Ok(signature) => signature,
        Err(error) => {
            // The method and its callbacks are still emitted, so that their callers and the
            // registration in `#[jsg_resource]` add no errors of their own.
            let error = error.to_compile_error();
            return quote! {
                #error
                #input_fn
                fn #getter_name() -> jsg::RawWildcardGetterCallback { unreachable!() }
                fn #query_name() -> jsg::RawWildcardQueryCallback { unreachable!() }
            }
            .into();
        }
    };

    let lookup = signature.lookup(fn_name);
    quote! {
        #input_fn

        #[automatically_derived]
        // Comments do not survive into the expansion, so the SAFETY comment on the `unsafe`
        // block that borrows the resource cannot satisfy the lint.
        #[expect(clippy::undocumented_unsafe_blocks)]
        fn #getter_name() -> jsg::RawWildcardGetterCallback {
            jsg::wildcard_getter_callback(|lock, name, args| {
                let this = args.this();
                #lookup
                // An error from converting the value is thrown as one the method returns.
                let converted = match result {
                    // Like a property getter, passes the receiver as the value's creator.
                    Ok(Some(value)) => {
                        let creator = jsg::v8::Local::<jsg::v8::Object>::try_from(args.this()).ok();
                        jsg::ToJS::to_js_with_creator(value, lock, creator).map(Some)
                    }
                    Ok(None) => Ok(None),
                    Err(err) => Err(err),
                };
                match converted {
                    Ok(Some(value)) => {
                        args.set_return_value(value);
                        jsg::Intercepted::Yes
                    }
                    Ok(None) => jsg::Intercepted::No,
                    Err(err) => {
                        lock.throw_exception(&err);
                        jsg::Intercepted::Yes
                    }
                }
            })
        }

        #[automatically_derived]
        #[expect(clippy::undocumented_unsafe_blocks)]
        fn #query_name() -> jsg::RawWildcardQueryCallback {
            jsg::wildcard_query_callback(|lock, name, args| {
                let this = args.this();
                #lookup
                match result {
                    Ok(Some(_)) => jsg::Intercepted::Yes,
                    Ok(None) => jsg::Intercepted::No,
                    Err(err) => {
                        lock.throw_exception(&err);
                        jsg::Intercepted::Yes
                    }
                }
            })
        }
    }
    .into()
}

/// The parts of a `#[jsg_wildcard_property]` method's signature that its callbacks depend on.
struct Signature {
    has_lock_param: bool,
    /// The type the property name converts to: `String` for a `String` or `&str` parameter,
    /// and the parameter's `Wtf8String` type for a `Wtf8String` or `&Wtf8String` one.
    name_type: syn::Type,
    /// Whether the method borrows the name, as a `&str` or `&Wtf8String`.
    name_is_ref: bool,
    /// Where a name type that `jsg::WildcardName` rejects, such as `v8::String`, is reported.
    name_span: proc_macro2::Span,
    /// Where a return type that is not `Option<T>` or `Result<Option<T>, E>` is reported.
    return_span: proc_macro2::Span,
}

impl Signature {
    fn parse(input_fn: &ItemFn) -> syn::Result<Self> {
        let sig = &input_fn.sig;
        let receiver_is_shared_self = sig.receiver().is_some_and(|receiver| {
            matches!(&*receiver.ty, syn::Type::Reference(r)
                if r.mutability.is_none()
                    && matches!(&*r.elem, syn::Type::Path(p)
                        if p.qself.is_none() && p.path.is_ident("Self")))
        });
        if !receiver_is_shared_self {
            let message = "a #[jsg_wildcard_property] method takes `&self`: JavaScript can call \
                           into the resource while the method runs, so the method cannot have \
                           exclusive access. Keep state that methods change in `Cell` or \
                           `RefCell` fields";
            return Err(match sig.receiver() {
                Some(receiver) => syn::Error::new_spanned(receiver, message),
                None => syn::Error::new_spanned(sig, message),
            });
        }

        let params: Vec<_> = sig
            .inputs
            .iter()
            .filter_map(|arg| match arg {
                FnArg::Typed(pat_type) => Some(&*pat_type.ty),
                FnArg::Receiver(_) => None,
            })
            .collect();
        let has_lock_param = params.first().is_some_and(|ty| is_lock_ref(ty));
        // Like C++ JSG, which takes the name as a `kj::String`, only string types are accepted.
        // The type is checked by name here, and then by `jsg::WildcardName`, which rejects a type
        // that merely ends in `String`, such as `v8::String`.
        let (name_type, name_is_ref, name_span) = match &params[usize::from(has_lock_param)..] {
            [name] if is_string(name) || is_wtf8_string(name) => {
                ((*name).clone(), false, name.span())
            }
            [syn::Type::Reference(r)] if r.mutability.is_none() && is_str(&r.elem) => {
                (syn::parse_quote! { String }, true, r.span())
            }
            [syn::Type::Reference(r)] if r.mutability.is_none() && is_wtf8_string(&r.elem) => {
                ((*r.elem).clone(), true, r.span())
            }
            _ => {
                return Err(syn::Error::new_spanned(
                    &sig.inputs,
                    "a #[jsg_wildcard_property] method takes `&self`, optionally \
                     `lock: &mut jsg::Lock`, and the property name as a `String`, `&str`, \
                     `jsg::Wtf8String` or `&jsg::Wtf8String`",
                ));
            }
        };

        // The callbacks check the return type with `jsg::WildcardLookup`, so an alias of
        // `Option<T>` or `Result<Option<T>, E>` is accepted.
        let return_span = match &sig.output {
            syn::ReturnType::Type(_, ty) => ty.span(),
            syn::ReturnType::Default => {
                return Err(syn::Error::new_spanned(
                    sig,
                    "a #[jsg_wildcard_property] method returns `Option<T>` or \
                     `Result<Option<T>, E>`: `None` if there is no such property",
                ));
            }
        };

        Ok(Self {
            has_lock_param,
            name_type,
            name_is_ref,
            name_span,
            return_span,
        })
    }

    /// Statements that resolve the resource from `this`, convert `name`, call the method and
    /// bind `result: Result<Option<T>, jsg::Error>` through `jsg::WildcardLookup`, or throw and
    /// return `Intercepted::Yes`.
    fn lookup(&self, fn_name: &syn::Ident) -> proc_macro2::TokenStream {
        let lock_arg = if self.has_lock_param {
            quote! { &mut *lock, }
        } else {
            quote! {}
        };
        let name_type = &self.name_type;
        // Spanned at the name's type, so that a type `WildcardName` rejects is reported there.
        let from_name = quote_spanned! {self.name_span=>
            <#name_type as jsg::WildcardName>::from_name(lock, name)
        };
        let name_arg = if self.name_is_ref {
            quote! { &name }
        } else {
            quote! { name }
        };
        // Spanned at the return type, so that a type `WildcardLookup` rejects is reported there.
        let into_lookup = quote_spanned! {self.return_span=>
            jsg::WildcardLookup::into_lookup(result)
        };
        quote! {
            // V8 calls an interceptor only on objects made from the resource's instance
            // template, so this is the resource's own wrapper; a mismatch is still a
            // TypeError rather than a panic.
            let resource = jsg::v8::resolve_receiver::<Self>(lock, this);
            let Some(resource) = resource else {
                lock.throw_exception(&jsg::Error::new_illegal_invocation());
                return jsg::Intercepted::Yes;
            };
            // V8 calls the interceptor only for string names (`kOnlyInterceptStrings`), whose
            // conversion runs no JavaScript. The name ends at its first NUL, as in C++ JSG.
            let name = match #from_name {
                Ok(name) => name,
                Err(err) => {
                    lock.throw_exception(&err);
                    return jsg::Intercepted::Yes;
                }
            };
            // SAFETY: `resource` points at the `Self` of `this`, whose wrapper keeps it alive
            // during the call, and the borrow lasts no longer than that of the local `this`.
            // Resources are only ever borrowed shared.
            let self_: &Self = unsafe { jsg::v8::borrow_receiver(resource, &this) };
            let result = self_.#fn_name(#lock_arg #name_arg);
            let result = #into_lookup;
        }
    }
}

fn is_string(ty: &syn::Type) -> bool {
    matches!(ty, syn::Type::Path(p)
        if p.qself.is_none() && p.path.segments.last().is_some_and(|s| s.ident == "String"))
}

fn is_wtf8_string(ty: &syn::Type) -> bool {
    matches!(ty, syn::Type::Path(p)
        if p.qself.is_none() && p.path.segments.last().is_some_and(|s| s.ident == "Wtf8String"))
}

fn is_str(ty: &syn::Type) -> bool {
    matches!(ty, syn::Type::Path(p) if p.qself.is_none() && p.path.is_ident("str"))
}
