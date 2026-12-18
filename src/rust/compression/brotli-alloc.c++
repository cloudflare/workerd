// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// brotli's allocator callbacks, for the Rust crate to hand to brotli. A release build compiles
// brotli with cfi-icall, which checks each call through brotli's allocator pointers against the
// CFI jump tables. Rust is compiled without CFI, so a Rust function isn't in those tables and
// brotli would reject a call to one. These functions are, and they call the Rust allocator
// directly, which cfi-icall doesn't check.

#include <cstddef>

extern "C" {

// Defined in alloc.rs.
void* workerd_compression_alloc(void* opaque, size_t size);
void workerd_compression_free(void* opaque, void* ptr);

void* workerd_compression_brotli_alloc(void* opaque, size_t size) {
  return workerd_compression_alloc(opaque, size);
}

void workerd_compression_brotli_free(void* opaque, void* ptr) {
  workerd_compression_free(opaque, ptr);
}

}  // extern "C"
