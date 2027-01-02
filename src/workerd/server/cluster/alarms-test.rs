// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(clippy::unwrap_used)]

use super::*;

#[test]
fn name_roundtrip_preserves_non_utf8_bytes() {
    // WTF-8 encoded lone surrogate (0xED 0xA0 0x80) plus ASCII prefix.
    let raw = b"orphan\xed\xa0\x80";
    let encoded = encode_alarm_name(Some(raw)).unwrap();
    assert_eq!(
        decode_alarm_name(Some(&encoded)).unwrap().as_deref(),
        Some(raw.as_slice())
    );
    assert_eq!(encode_alarm_name(Some(b"")).as_deref(), Some(""));
    assert_eq!(
        decode_alarm_name(Some("")).unwrap().as_deref(),
        Some(&b""[..])
    );
    assert_eq!(encode_alarm_name(None), None);
    assert_eq!(decode_alarm_name(None).unwrap(), None);

    // Names at the inline cap round-trip; oversized names are omitted so wire
    // payloads stay bounded and cross-node wakes still succeed by actor ID.
    let at_limit = vec![b'a'; MAX_INLINE_ALARM_NAME];
    let encoded_limit = encode_alarm_name(Some(&at_limit)).unwrap();
    assert_eq!(
        decode_alarm_name(Some(&encoded_limit)).unwrap().as_deref(),
        Some(at_limit.as_slice())
    );
    let over_limit = vec![b'b'; MAX_INLINE_ALARM_NAME + 1];
    assert_eq!(encode_alarm_name(Some(&over_limit)), None);
}

#[test]
fn alarm_mutation_and_wake_json_roundtrip() {
    let set = AlarmMutation::Set {
        namespace: "ns-hash".into(),
        actor: "0123456789abcdef".into(),
        due_ms: Some(1_700_000_000_123),
        name_b64: encode_alarm_name(Some(b"named\xed\xa0\x80")),
        epoch: 4,
        seq: 9,
        owner_node: Some("node-a".into()),
    };
    let json = serde_json::to_vec(&set).unwrap();
    let decoded: AlarmMutation = serde_json::from_slice(&json).unwrap();
    assert_eq!(decoded, set);

    let clear = AlarmMutation::Set {
        namespace: "ns-hash".into(),
        actor: "0123456789abcdef".into(),
        due_ms: None,
        name_b64: None,
        epoch: 4,
        seq: 10,
        owner_node: None,
    };
    let decoded: AlarmMutation =
        serde_json::from_slice(&serde_json::to_vec(&clear).unwrap()).unwrap();
    assert_eq!(decoded, clear);

    let opened = AlarmMutation::Opened {
        namespace: "ns-hash".into(),
        actor: "0123456789abcdef".into(),
        due_ms: 42,
        name_b64: None,
        epoch: 5,
        owner_node: Some("node-b".into()),
    };
    let decoded: AlarmMutation =
        serde_json::from_slice(&serde_json::to_vec(&opened).unwrap()).unwrap();
    assert_eq!(decoded, opened);

    let wake = AlarmWake {
        namespace: "ns-hash".into(),
        actor: "0123456789abcdef".into(),
        due_ms: 42,
        name_b64: encode_alarm_name(Some(b"hello")),
        hops: 1,
    };
    let decoded: AlarmWake = serde_json::from_slice(&serde_json::to_vec(&wake).unwrap()).unwrap();
    assert_eq!(decoded, wake);
}

#[test]
fn preferred_owner_is_order_independent() {
    assert_eq!(preferred_owner(&[]), None);
    let a = vec!["node-a".into(), "node-b".into(), "node-c".into()];
    let b = vec!["node-c".into(), "node-a".into(), "node-b".into()];
    let pick_a = preferred_owner(&a);
    let pick_b = preferred_owner(&b);
    assert!(pick_a.is_some());
    assert_eq!(pick_a, pick_b);
}

#[test]
fn should_claim_unowned_picks_preferred_first_then_fallback() {
    let nodes = vec!["node-a".into(), "node-b".into(), "node-c".into()];
    let pref = preferred_owner(&nodes).unwrap();
    let other = nodes.iter().find(|n| n.as_str() != pref).unwrap();

    assert!(!should_claim_unowned(pref, &nodes, 0));
    assert!(should_claim_unowned(pref, &nodes, 1));
    assert!(!should_claim_unowned(other, &nodes, 1));
    assert!(should_claim_unowned(other, &nodes, 2));
    // Even if serving is empty (before first list_loop completes), fallback engages on tick 2.
    assert!(!should_claim_unowned("node-a", &[], 1));
    assert!(should_claim_unowned("node-a", &[], 2));
}

#[test]
fn wake_target_prefers_live_owner_hint_else_rendezvous_and_rotates_on_retry() {
    assert_eq!(wake_target(&[], "ns", "actor", Some("node-a"), 0), None);

    let serving = vec!["node-a".into(), "node-b".into(), "node-c".into()];
    // Live owner hint wins directly on attempt 0.
    assert_eq!(
        wake_target(&serving, "ns", "actor", Some("node-b"), 0),
        Some("node-b")
    );
    // Retries rotate across all remaining serving peers before retrying owner_hint.
    let retry1 = wake_target(&serving, "ns", "actor", Some("node-b"), 1).unwrap();
    let retry2 = wake_target(&serving, "ns", "actor", Some("node-b"), 2).unwrap();
    let retry3 = wake_target(&serving, "ns", "actor", Some("node-b"), 3).unwrap();
    assert_ne!(retry1, "node-b");
    assert_ne!(retry2, "node-b");
    assert_ne!(retry1, retry2);
    assert_eq!(retry3, "node-b");

    // Dead/absent owner hint falls back to deterministic order-independent rendezvous hash
    // and rotates across all serving peers on retries.
    let pick0 = wake_target(&serving, "ns", "actor", Some("node-dead"), 0).unwrap();
    let reversed = vec!["node-c".into(), "node-b".into(), "node-a".into()];
    assert_eq!(Some(pick0), wake_target(&reversed, "ns", "actor", None, 0));
    let pick1 = wake_target(&serving, "ns", "actor", None, 1).unwrap();
    let pick2 = wake_target(&serving, "ns", "actor", None, 2).unwrap();
    let pick3 = wake_target(&serving, "ns", "actor", None, 3).unwrap();
    assert_ne!(pick0, pick1);
    assert_ne!(pick1, pick2);
    assert_ne!(pick0, pick2);
    assert_eq!(pick3, pick0);
}

#[test]
fn wake_backoff_is_bounded() {
    assert_eq!(wake_backoff_ms(0, 2_000), 2_000);
    assert_eq!(wake_backoff_ms(1, 2_000), 4_000);
    assert_eq!(wake_backoff_ms(2, 2_000), 8_000);
    assert_eq!(wake_backoff_ms(3, 2_000), 12_000);
    assert_eq!(wake_backoff_ms(20, 2_000), 12_000);
    assert_eq!(wake_backoff_ms(3, u64::MAX), u64::MAX);
}
