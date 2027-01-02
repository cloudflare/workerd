// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Allocator callbacks for the C compression libraries (zlib, brotli and zstd), for the Rust crate to
// hand to them. A release build compiles those libraries with cfi-icall, which checks each call
// through their allocator function pointers against the CFI jump tables. Rust is compiled without
// CFI, so a Rust function isn't in those tables and the C library would reject a call to one.
// These functions are, and they call the Rust allocator directly, which cfi-icall doesn't check.

#include <cstddef>

extern "C" {

// Defined in alloc.rs.
void* workerd_compression_zalloc(void* opaque, unsigned int items, unsigned int size);
void* workerd_compression_alloc(void* opaque, size_t size);
void workerd_compression_free(void* opaque, void* ptr);

void* workerd_compression_c_zalloc(void* opaque, unsigned int items, unsigned int size) {
  return workerd_compression_zalloc(opaque, items, size);
}

void* workerd_compression_c_alloc(void* opaque, size_t size) {
  return workerd_compression_alloc(opaque, size);
}

void workerd_compression_c_free(void* opaque, void* ptr) {
  workerd_compression_free(opaque, ptr);
}

}  // extern "C"
