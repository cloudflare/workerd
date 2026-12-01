use static_assertions::assert_impl_all;
use static_assertions::assert_not_impl_any;

use super::SendKjFuture;

// The future of a C++ `async fn` returning `i32`. `into_send()` makes it `Send`, but not `Sync`: a
// `&SendKjFuture` would let another thread use the promise.
assert_impl_all!(SendKjFuture<'static, i32>: Send);
assert_not_impl_any!(SendKjFuture<'static, i32>: Sync);
