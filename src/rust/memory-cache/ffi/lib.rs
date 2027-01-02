//! Generated workerd-cxx boundary for the safe memory-cache crate.

#![expect(
    clippy::needless_pass_by_value,
    clippy::struct_field_names,
    clippy::unnecessary_box_returns,
    reason = "the CXX boundary requires these ownership and transport representations"
)]

use kj_rs::KjMaybe;

#[cxx::bridge(namespace = "workerd::rust::memory_cache")]
#[expect(unsafe_code, reason = "the cxx bridge expands to unsafe FFI glue")]
mod ffi {
    struct Limits {
        max_keys: u32,
        max_value_size: u32,
        max_total_value_size: u64,
    }

    extern "Rust" {
        type Namespace;
        type Binding;

        fn namespace_new(max_total_value_size: KjMaybe<u64>) -> Box<Namespace>;
        fn bind(
            self: &Namespace,
            id: &str,
            is_private: bool,
            limits: Limits,
        ) -> Result<Box<Binding>>;
    }
}

struct Namespace {
    inner: memory_cache::Namespace,
}

pub struct Binding {
    inner: memory_cache::Binding,
}

impl Binding {
    pub fn into_inner(self) -> memory_cache::Binding {
        self.inner
    }
}

fn limits_to_core(limits: ffi::Limits) -> memory_cache::Limits {
    memory_cache::Limits {
        max_keys: limits.max_keys,
        max_value_size: limits.max_value_size,
        max_total_value_size: limits.max_total_value_size,
    }
}

fn namespace_new(max_total_value_size: KjMaybe<u64>) -> Box<Namespace> {
    Box::new(Namespace {
        inner: memory_cache::Namespace::new(max_total_value_size.into()),
    })
}

impl Namespace {
    fn bind(
        &self,
        id: &str,
        is_private: bool,
        limits: ffi::Limits,
    ) -> Result<Box<Binding>, memory_cache::CacheError> {
        Ok(Box::new(Binding {
            inner: self
                .inner
                .bind((!is_private).then_some(id), limits_to_core(limits))?,
        }))
    }
}
