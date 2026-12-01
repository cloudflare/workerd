// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Tests of the token slot's lending, on the thread that lent the token and on others.

use std::sync::mpsc;

use super::Lendable;
use super::Shorten;
use super::TokenSlot;

/// A token type with no lifetimes.
struct Token(u32);

// SAFETY: `Token` has no lifetime parameters, so it is its own `'static` form.
unsafe impl Lendable for Token {
    type Static = Self;
}

// SAFETY: as above.
unsafe impl Shorten for Token {
    type Short<'a> = Self;
}

#[test]
fn a_slot_lends_its_token_only_while_lent() {
    let slot = TokenSlot::<Token>::empty();
    assert_eq!(slot.with(|token| token.0), None);
    let mut token = Token(1);
    assert_eq!(
        slot.lend(&mut token, || slot.with(|token| token.0)),
        Some(1)
    );
    assert_eq!(slot.with(|token| token.0), None);
}

#[test]
fn a_nested_use_gets_nothing() {
    let slot = TokenSlot::<Token>::empty();
    let mut token = Token(1);
    let nested = slot.lend(&mut token, || slot.with(|_| slot.with(|token| token.0)));
    assert_eq!(nested, Some(None));
}

// lol-html's tokens aren't `Send`, so a token is used only on the thread that lent it, even while
// that thread waits: an async handler's continuation that runs on another thread finds its token
// invalid, unlike with C++ HTMLRewriter (see the module documentation).
#[test]
fn another_thread_gets_nothing_while_the_token_is_lent() {
    let slot = TokenSlot::<Token>::empty();
    let mut token = Token(1);
    let (lent, lent_rx) = mpsc::channel();
    let (used, used_rx) = mpsc::channel();
    std::thread::scope(|scope| {
        let other = slot.clone();
        scope.spawn(move || {
            lent_rx.recv().unwrap();
            used.send(other.with(|token| token.0)).unwrap();
        });
        slot.lend(&mut token, || {
            lent.send(()).unwrap();
            assert_eq!(used_rx.recv().unwrap(), None);
            // The lending thread still reaches it.
            assert_eq!(slot.with(|token| token.0), Some(1));
        });
    });
}
