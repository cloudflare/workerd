// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

mod argument_errors;
mod arrays;
mod async_context;
mod boolean;
mod buffer_source;
mod buffer_types;
mod builtin_module;
mod bytes;
mod callable;
mod cell;
mod coercion_safety;
mod collections_gc;
mod cpp_interop;
mod date_bigint;
mod dict;
mod dispose;
mod dom_exception;
mod eval;
mod exception_helpers;
mod exception_to_kj;
mod external_memory;
mod fast_api;
mod from_js_parent;
mod function;
mod function_new;
mod gc;
mod global;
mod handle_scope;
mod harness;
mod integer;
mod internal_error;
mod isolates;
mod iterator;
mod js_string;
mod jsg_oneof;
mod jsg_oneof_variants;
mod jsg_struct;
mod json;
mod kj_io_objects;
mod local_cast;
mod local_handle;
mod local_value;
mod lock_errors;
mod memory_info;
mod name;
mod nested_type;
mod non_coercible;
mod null_or_undefined;
mod nullable;
mod number;
mod option;
mod parity;
mod pending_exception;
mod promise;
mod registered_types;
mod resource_callback;
mod resource_conversion;
mod resource_from_cpp;
mod resource_lazy_properties;
mod resource_properties;
mod resource_prototype_chain;
mod resource_template;
mod resource_this;
mod rest_arguments;
mod script;
mod serialization;
mod set_prototype;
mod set_read_only;
mod signature_callback;
mod startup_snapshot;
mod string;
mod struct_field_errors;
mod symbol;
mod termination;
mod to_js_creator;
mod to_js_errors;
mod trace_panic;
mod traceable_gc;
mod traced_global_lifetime;
mod tunneled_exception;
mod typed_function;
mod typed_promise;
mod unwrap;
mod wasm_module_object;
mod weak_condemned;
mod wildcard_property;
mod wtf8_string;

pub use serialization::register_deserializables;

/// The message of a panic caught with `std::panic::catch_unwind`.
fn panic_message(payload: &(dyn std::any::Any + Send)) -> &str {
    payload
        .downcast_ref::<&str>()
        .copied()
        .or_else(|| payload.downcast_ref::<String>().map(String::as_str))
        .unwrap_or("<non-string panic payload>")
}
