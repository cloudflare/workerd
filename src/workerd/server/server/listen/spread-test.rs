// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn the_next_goes_to_the_eligible_loop_with_the_fewest_ties_in_turn() {
    let spread = Spread::new(3);
    let eligible = |_| true;
    let mut slots: Vec<_> = (0..3).map(|_| spread.pick(eligible).unwrap()).collect();
    let indexes: Vec<_> = slots.iter().map(Slot::index).collect();
    assert_eq!(indexes, [0, 1, 2]);
    // Loop 1's ends: it has the fewest.
    drop(slots.remove(1));
    let fewest = spread.pick(eligible).unwrap();
    assert_eq!(fewest.index(), 1);
    slots.push(fewest);
    // A tie goes to the loop after the last pick.
    let tie = spread.pick(eligible).unwrap();
    assert_eq!(tie.index(), 2);
    slots.push(tie);
    // A loop that is not eligible gets none, and with none eligible there is no loop.
    let eligible_only = spread.pick(|index| index != 0).unwrap();
    assert_eq!(eligible_only.index(), 1);
    slots.push(eligible_only);
    assert!(spread.pick(|_| false).is_none());
    assert_eq!((0..3).map(|index| spread.active(index)).sum::<usize>(), 5);
    drop(slots);
    assert!((0..3).all(|index| spread.active(index) == 0));
}

#[test]
fn a_spread_of_no_loops_picks_none() {
    assert!(Spread::new(0).pick(|_| true).is_none());
}
