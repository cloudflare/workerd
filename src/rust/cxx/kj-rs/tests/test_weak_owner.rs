//! Helpers for the `WeakOwner` tests in `weak-owner-test.c++`.

use std::sync::Arc;
use std::sync::Mutex;
use std::sync::PoisonError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;

use kj_rs::WeakOwner;
use kj_rs::WeakRef;

use crate::Error;
use crate::Result;

static DROPS: AtomicUsize = AtomicUsize::new(0);
static DROP_SEEN_EXPIRED: AtomicBool = AtomicBool::new(false);

/// A value that counts its drops, and holds a weak handle to itself, which its destructor tries.
struct Probe {
    value: u32,
    own_weak: Arc<Mutex<Option<WeakRef<Self>>>>,
}

impl Drop for Probe {
    fn drop(&mut self) {
        let weak = self
            .own_weak
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .take();
        let expired = weak.is_some_and(|weak| {
            weak.try_get(|probe| probe.value)
                .is_ok_and(|value| value.is_none())
        });
        DROP_SEEN_EXPIRED.store(expired, Ordering::SeqCst);
        DROPS.fetch_add(1, Ordering::SeqCst);
    }
}

pub struct WeakOwnerSlot(WeakOwner<Probe>);
pub struct WeakRefSlot(WeakRef<Probe>);

fn io_error(exception: &cxx::KjException) -> Error {
    Error::other(exception.what().to_owned())
}

#[expect(
    clippy::unnecessary_box_returns,
    reason = "cxx passes an opaque Rust type to C++ in a Box"
)]
pub fn new_weak_owner(value: u32) -> Box<WeakOwnerSlot> {
    let own_weak = Arc::new(Mutex::new(None));
    let owner = WeakOwner::new(Probe {
        value,
        own_weak: Arc::clone(&own_weak),
    });
    let weak = owner.add_weak().expect("on the owner's event loop");
    *own_weak.lock().unwrap_or_else(PoisonError::into_inner) = Some(weak);
    Box::new(WeakOwnerSlot(owner))
}

pub fn weak_owner_get(owner: &WeakOwnerSlot) -> Result<u32> {
    owner.0.get(|probe| probe.value).map_err(|e| io_error(&e))
}

pub fn weak_owner_add_weak(owner: &WeakOwnerSlot) -> Result<Box<WeakRefSlot>> {
    let weak = owner.0.add_weak().map_err(|e| io_error(&e))?;
    Ok(Box::new(WeakRefSlot(weak)))
}

pub fn weak_ref_try_get(weak: &WeakRefSlot) -> Result<i64> {
    let value = weak
        .0
        .try_get(|probe| probe.value)
        .map_err(|e| io_error(&e))?;
    Ok(value.map_or(-1, i64::from))
}

/// From the closure of a `try_get()` on `weak`, drops `owner`, then tries `weak` again and returns
/// what that finds, or -1 if nothing. The value stays alive until the closure returns, which this
/// checks, but the owner is gone, so the second try should find nothing.
pub fn weak_owner_drop_inside_try_get(
    owner: Box<WeakOwnerSlot>,
    weak: &WeakRefSlot,
) -> Result<i64> {
    let drops = DROPS.load(Ordering::SeqCst);
    let inner = weak
        .0
        .try_get(move |_probe| {
            drop(owner);
            assert_eq!(
                DROPS.load(Ordering::SeqCst),
                drops,
                "the value outlives the closure"
            );
            weak.0.try_get(|probe| probe.value)
        })
        .map_err(|e| io_error(&e))?
        .expect("the owner was alive when the outer try_get() started")
        .map_err(|e| io_error(&e))?;
    Ok(inner.map_or(-1, i64::from))
}

pub fn weak_owner_drops() -> usize {
    DROPS.load(Ordering::SeqCst)
}

pub fn weak_owner_drop_seen_expired() -> bool {
    DROP_SEEN_EXPIRED.load(Ordering::SeqCst)
}
