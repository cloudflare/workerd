// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Protocol messages and placement decisions for the cluster-wide System DO
//! alarm index.
//!
//! Each Durable Object's authoritative alarm lives in its own SQLite database
//! (`_cf_METADATA`) and moves with the object. The System DO is an internal
//! replicated SQLite actor under `system/alarms/` whose table indexes each
//! armed `(namespace, actor)` and its `due_ms`, plus any non-UTF-8
//! `idFromName()` bytes and an optional owner hint.
//!
//! Because mutations carry the target actor's strictly monotonic `(epoch, seq)`
//! version pair, delayed stale clears or older-epoch writes cannot overwrite or
//! delete an existing newer row; clearing deletes the row, and if a delayed
//! older `Set` or `Opened` recreates it, the target object's own SQLite check
//! clears the stale entry on the next wake. Wakes are fire-and-forget hints to
//! a live serving node for the target namespace so the System DO never awaits
//! user DO execution and re-entrant `setAlarm()` inside `alarm()` cannot
//! deadlock.

use base64::Engine as _;
use serde::Deserialize;
use serde::Serialize;

use crate::sha256;

/// A mutation sent by a cluster node to the System DO alarm index leader.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum AlarmMutation {
    /// Set (`due_ms: Some(_)`) or clear (`due_ms: None`) an actor's indexed
    /// alarm at `(epoch, seq)`.
    Set {
        /// The namespace's 22-character base64url hash (`namespace_hash`).
        namespace: String,
        /// The root actor's hex ID.
        actor: String,
        /// Exact scheduled time in milliseconds since Unix epoch, or `None`
        /// when cleared.
        due_ms: Option<u64>,
        /// Base64-encoded `idFromName()` bytes (may be non-UTF-8, e.g. lone
        /// surrogates), omitted for unnamed actors.
        #[serde(default, skip_serializing_if = "Option::is_none")]
        name_b64: Option<String>,
        /// Leadership epoch of the target user DO.
        epoch: u64,
        /// Per-process monotonic sequence number (`>= 1`).
        seq: u64,
        /// Optional hint naming the node that currently leads the user DO.
        #[serde(default, skip_serializing_if = "Option::is_none")]
        owner_node: Option<String>,
    },
    /// Reconcile an alarm discovered in a target DO's SQLite database when it
    /// opens at `epoch`. Never moves an already-earlier alarm later within the
    /// same epoch, and never supersedes an explicit `Set` (`seq >= 1`) at the
    /// same epoch.
    Opened {
        /// The namespace's 22-character base64url hash (`namespace_hash`).
        namespace: String,
        /// The root actor's hex ID.
        actor: String,
        /// Exact scheduled time in milliseconds since Unix epoch.
        due_ms: u64,
        /// Base64-encoded `idFromName()` bytes, omitted for unnamed actors.
        #[serde(default, skip_serializing_if = "Option::is_none")]
        name_b64: Option<String>,
        /// Leadership epoch of the target user DO.
        epoch: u64,
        /// Optional hint naming the node opening the user DO.
        #[serde(default, skip_serializing_if = "Option::is_none")]
        owner_node: Option<String>,
    },
}

/// A fire-and-forget wake hint sent from the System DO leader (or forwarded
/// once by a receiving node to the target actor's current live leader).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AlarmWake {
    /// The namespace's 22-character base64url hash (`namespace_hash`).
    pub namespace: String,
    /// The root actor's hex ID.
    pub actor: String,
    /// Scheduled time in milliseconds since Unix epoch.
    pub due_ms: u64,
    /// Base64-encoded `idFromName()` bytes, omitted for unnamed actors.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub name_b64: Option<String>,
    /// Number of hops taken so far (`0` from the System DO, `1` when forwarded
    /// to the live leader). Forwarding stops once `hops >= 1`.
    #[serde(default)]
    pub hops: u8,
}

/// Maximum raw byte length of an `idFromName()` name carried inline in System DO messages.
///
/// Names longer than this are omitted from the wake hint so both local and remote transports
/// stay bounded within `MAX_ALARM_BODY` (64 KiB) while the alarm still wakes reliably by its
/// 64-hex `actor` ID.
pub const MAX_INLINE_ALARM_NAME: usize = 32 * 1024;

/// Encodes raw `idFromName()` bytes for JSON transport.
///
/// Preserves non-UTF-8 lone surrogates and empty `idFromName("")` names, while omitting names
/// longer than [`MAX_INLINE_ALARM_NAME`] so payloads stay bounded and deliverable across peers.
#[must_use]
pub fn encode_alarm_name(name: Option<&[u8]>) -> Option<String> {
    name.filter(|bytes| bytes.len() <= MAX_INLINE_ALARM_NAME)
        .map(|bytes| base64::engine::general_purpose::STANDARD.encode(bytes))
}

/// Decodes an optional base64-encoded `idFromName()` field, preserving
/// `Some("")` as `Some(vec![])` so `idFromName("")` stays distinct from `None`.
pub fn decode_alarm_name(
    name_b64: Option<&str>,
) -> std::result::Result<Option<Vec<u8>>, base64::DecodeError> {
    name_b64
        .map(|encoded| base64::engine::general_purpose::STANDARD.decode(encoded))
        .transpose()
}

/// Deterministic preferred owner of the System DO among live non-draining `serving` nodes.
///
/// Used only when the System DO currently has no live leader so one survivor claims it promptly
/// without a thundering herd.
#[must_use]
pub fn preferred_owner(serving: &[String]) -> Option<&str> {
    serving
        .iter()
        .max_by_key(|node| {
            let data = format!("{node}\0workerd:system:alarms");
            (sha256(data.as_bytes()), node.as_str())
        })
        .map(String::as_str)
}

/// Whether node `me` should claim an unowned System DO on the current
/// `alarms_loop` tick.
///
/// The deterministic [`preferred_owner`] claims immediately on the first
/// unowned tick (`unowned_ticks >= 1`); any other live non-draining node falls
/// back to claiming once `unowned_ticks >= 2` so a stalled preferred owner
/// cannot strand the System DO.
#[must_use]
pub fn should_claim_unowned(me: &str, serving: &[String], unowned_ticks: u32) -> bool {
    if unowned_ticks == 0 {
        return false;
    }
    if preferred_owner(serving) == Some(me) {
        return true;
    }
    unowned_ticks >= 2
}

/// Picks which live non-draining node serving `namespace` receives a wake hint
/// for `(namespace, actor)` on retry `attempt` (0-indexed).
///
/// On `attempt == 0`, prefers `owner_hint` when it is in `serving` (hitting
/// the warm leader directly in the common case), and otherwise selects the top
/// rendezvous-hashed node. On retries (`attempt > 0`), rotates deterministically
/// across the rendezvous-ranked serving nodes (moving an already-tried
/// `owner_hint` to the end) so one unreachable peer with a live lease cannot
/// strand wakes.
#[must_use]
pub fn wake_target<'a>(
    serving: &'a [String],
    namespace: &str,
    actor: &str,
    owner_hint: Option<&str>,
    attempt: u32,
) -> Option<&'a str> {
    if serving.is_empty() {
        return None;
    }
    let owner_in_serving = owner_hint.and_then(|owner| {
        serving
            .iter()
            .find(|n| n.as_str() == owner)
            .map(String::as_str)
    });
    if attempt == 0
        && let Some(owner) = owner_in_serving
    {
        return Some(owner);
    }
    let mut ranked: Vec<(Vec<u8>, &str)> = serving
        .iter()
        .map(|node| {
            let data = format!("{node}\0{namespace}\0{actor}");
            (sha256(data.as_bytes()), node.as_str())
        })
        .collect();
    ranked.sort_by(|a, b| b.cmp(a));
    if let Some(owner) = owner_in_serving
        && ranked.len() > 1
        && let Some(pos) = ranked.iter().position(|(_, n)| *n == owner)
    {
        let item = ranked.remove(pos);
        ranked.push(item);
    }
    let step = if owner_in_serving.is_some() {
        attempt.saturating_sub(1)
    } else {
        attempt
    };
    let idx = usize::try_from(step).unwrap_or(0) % ranked.len();
    Some(ranked[idx].1)
}

/// Bounded exponential retry backoff in milliseconds for repeated wake
/// attempts on the same due alarm (`attempt` is 0-indexed: `base`, `2*base`,
/// `4*base`, capped at `6*base`).
#[must_use]
pub fn wake_backoff_ms(attempt: u32, base_ms: u64) -> u64 {
    let mult = match attempt {
        0 => 1,
        1 => 2,
        2 => 4,
        _ => 6,
    };
    base_ms.saturating_mul(mult)
}

#[cfg(test)]
#[path = "alarms-test.rs"]
mod tests;
