use std::cell::Cell;

use static_assertions::assert_impl_all;
use static_assertions::assert_not_impl_any;

use super::WeakOwner;
use super::WeakRef;

assert_impl_all!(WeakOwner<Cell<u8>>: Send);
assert_impl_all!(WeakRef<Cell<u8>>: Send);
assert_not_impl_any!(WeakOwner<u8>: Sync);
assert_not_impl_any!(WeakRef<u8>: Sync);
