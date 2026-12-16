#pragma once

#include <kj/async.h>

namespace kj_rs {

// kj::yield(), for Rust's `kj_rs::yield_now()`.
inline kj::Promise<void> yield_now() {
  return kj::yield();
}

}  // namespace kj_rs
