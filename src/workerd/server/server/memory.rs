// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Warn when the Linux memory cgroup approaches its limit.

use std::collections::BTreeMap;
use std::collections::btree_map::Entry;
use std::path::Path;
use std::path::PathBuf;
use std::time::Duration;
use std::time::Instant;

const MIB: u64 = 1024 * 1024;
const CGROUP_UNLIMITED_FLOOR: u64 = 1 << 50;

#[derive(Debug, PartialEq, Eq)]
enum BudgetSource {
    CgroupV2(PathBuf),
    CgroupV1(PathBuf),
}

struct Budget {
    bytes: u64,
    source: BudgetSource,
}

/// Tightest finite cgroup memory limit visible to this process, in bytes.
#[must_use]
pub fn limit_bytes() -> Option<u64> {
    cgroup_budgets()?.iter().map(|budget| budget.bytes).min()
}

pub async fn watch() {
    let Some(budgets) = cgroup_budgets() else {
        return;
    };
    let Some(budget) = budgets.iter().min_by_key(|budget| budget.bytes) else {
        return;
    };
    let limit_mb = budget.bytes / MIB;
    tracing::info!("cgroup memory limit: {limit_mb} MiB ({:?})", budget.source);
    let mut last_warning: Option<Instant> = None;
    loop {
        if let Some((budget, used)) = pressure(&budgets, last_warning.map(|last| last.elapsed())) {
            tracing::warn!(
                "cgroup working set is at least 90% of the memory limit ({} of {} MiB) ({:?})",
                used / MIB,
                budget.bytes / MIB,
                budget.source
            );
            last_warning = Some(Instant::now());
        }
        tokio::time::sleep(Duration::from_secs(1)).await;
    }
}

fn pressure(budgets: &[Budget], elapsed: Option<Duration>) -> Option<(&Budget, u64)> {
    budgets.iter().find_map(|budget| {
        let used = sample(budget)?;
        should_warn(used, budget.bytes, elapsed).then_some((budget, used))
    })
}

fn should_warn(used: u64, limit: u64, elapsed: Option<Duration>) -> bool {
    used >= limit - limit / 10 && elapsed.is_none_or(|elapsed| elapsed >= Duration::from_secs(60))
}

fn sample(budget: &Budget) -> Option<u64> {
    let (dir, usage, inactive) = match &budget.source {
        BudgetSource::CgroupV2(dir) => (dir, "memory.current", "inactive_file"),
        BudgetSource::CgroupV1(dir) => (dir, "memory.usage_in_bytes", "total_inactive_file"),
    };
    let current = std::fs::read_to_string(dir.join(usage)).ok()?;
    let stat = std::fs::read_to_string(dir.join("memory.stat")).unwrap_or_default();
    parse_cgroup_working_set(&current, &stat, inactive)
}

fn cgroup_budgets() -> Option<Vec<Budget>> {
    let cgroup = std::fs::read_to_string("/proc/self/cgroup").ok()?;
    let mountinfo = std::fs::read_to_string("/proc/self/mountinfo").ok()?;
    Some(resolve_cgroup_budgets(&cgroup, &mountinfo))
}

fn resolve_cgroup_budgets(cgroup_raw: &str, mountinfo_raw: &str) -> Vec<Budget> {
    // Prefer cgroup v2 when the unified mount has memory accounting active.
    if let Some(rel) = parse_proc_cgroup_v2(cgroup_raw) {
        let budgets = visible_budgets(
            &parse_mountinfo_v2(mountinfo_raw, rel),
            "memory.max",
            "memory.current",
            BudgetSource::CgroupV2,
        );
        if !budgets.is_empty() {
            return budgets.into_values().collect();
        }
    }

    // Fall back to cgroup v1 memory controller (explicitly matching fs_type == "cgroup"
    // with the "memory" super-option, never a tmpfs mount at /sys/fs/cgroup).
    if let Some(rel) = parse_proc_cgroup_v1_memory(cgroup_raw) {
        let mounts = parse_mountinfo_v1_memory(mountinfo_raw, rel);
        let mut budgets = visible_budgets(
            &mounts,
            "memory.limit_in_bytes",
            "memory.usage_in_bytes",
            BudgetSource::CgroupV1,
        );
        for (_, dir) in mounts {
            if let Ok(stat) = std::fs::read_to_string(dir.join("memory.stat"))
                && let Some(bytes) = memory_stat_value(&stat, "hierarchical_memory_limit")
                && (1..CGROUP_UNLIMITED_FLOOR).contains(&bytes)
                && budgets.values().all(|budget| bytes < budget.bytes)
            {
                let source = BudgetSource::CgroupV1(dir);
                budgets.insert(0, Budget { bytes, source });
            }
        }
        return budgets.into_values().collect();
    }

    Vec::new()
}

fn visible_budgets(
    mounts: &[(PathBuf, PathBuf)],
    limit_file: &str,
    usage_file: &str,
    source: fn(PathBuf) -> BudgetSource,
) -> BTreeMap<usize, Budget> {
    let mut budgets = BTreeMap::new();
    for (mount, dir) in mounts {
        let ancestors = dir.ancestors().take_while(|path| path.starts_with(mount));
        for (depth, path) in ancestors.enumerate() {
            if let Entry::Vacant(entry) = budgets.entry(depth)
                && path.join(usage_file).is_file()
                && let Ok(raw) = std::fs::read_to_string(path.join(limit_file))
                && let Some(bytes) = parse_cgroup_limit(&raw)
            {
                let source = source(path.to_path_buf());
                entry.insert(Budget { bytes, source });
            }
        }
    }
    budgets
}

fn parse_proc_cgroup_v2(raw: &str) -> Option<&str> {
    raw.lines().find_map(|line| {
        let mut parts = line.splitn(3, ':');
        let id = parts.next()?;
        let controllers = parts.next()?;
        let path = parts.next()?;
        (id == "0" && controllers.is_empty()).then_some(path)
    })
}

/// Parses `/proc/self/cgroup` for the cgroup v1 `memory` controller path.
fn parse_proc_cgroup_v1_memory(raw: &str) -> Option<&str> {
    raw.lines().find_map(|line| {
        let mut parts = line.splitn(3, ':');
        let _id = parts.next()?;
        let controllers = parts.next()?;
        let path = parts.next()?;
        controllers
            .split(',')
            .any(|c| c == "memory")
            .then_some(path)
    })
}

fn parse_mountinfo_v2(raw: &str, cgroup: &str) -> Vec<(PathBuf, PathBuf)> {
    parse_mountinfo(raw, cgroup, |fs_type, _| fs_type == "cgroup2")
}

fn parse_mountinfo_v1_memory(raw: &str, cgroup: &str) -> Vec<(PathBuf, PathBuf)> {
    parse_mountinfo(raw, cgroup, |fs_type, super_opts| {
        fs_type == "cgroup" && super_opts.split(',').any(|opt| opt == "memory")
    })
}

fn parse_mountinfo(
    raw: &str,
    cgroup: &str,
    matches: impl Fn(&str, &str) -> bool,
) -> Vec<(PathBuf, PathBuf)> {
    raw.lines()
        .filter_map(|line| {
            let (left, right) = line.split_once(" - ")?;
            let mut fields = right.split_whitespace();
            if !matches(fields.next()?, fields.nth(1)?) {
                return None;
            }
            let mut fields = left.split_whitespace();
            let root = unescape_mountinfo(fields.nth(3)?);
            let mount = PathBuf::from(unescape_mountinfo(fields.next()?));
            let dir = join_cgroup_path(&mount, &root, cgroup)?;
            Some((mount, dir))
        })
        .collect()
}

/// Decodes octal escapes (`\040`, `\011`, `\012`, `\134`) in mountinfo paths.
fn unescape_mountinfo(raw: &str) -> String {
    let mut rest = raw.as_bytes();
    let mut out = Vec::with_capacity(rest.len());
    while let Some((&byte, tail)) = rest.split_first() {
        if byte == b'\\'
            && let Some((octal_bytes, after)) = tail.split_at_checked(3)
            && let Some(octal) = std::str::from_utf8(octal_bytes)
                .ok()
                .and_then(|s| u8::from_str_radix(s, 8).ok())
        {
            out.push(octal);
            rest = after;
            continue;
        }
        out.push(byte);
        rest = tail;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn join_cgroup_path(mount_point: &Path, mount_root: &str, cgroup_path: &str) -> Option<PathBuf> {
    let rel = Path::new(cgroup_path).strip_prefix(mount_root).ok()?;
    Some(mount_point.join(rel))
}

fn parse_cgroup_limit(raw: &str) -> Option<u64> {
    let limit = raw.trim().parse::<u64>().ok()?;
    (limit > 0 && limit < CGROUP_UNLIMITED_FLOOR).then_some(limit)
}

fn memory_stat_value(stat: &str, key: &str) -> Option<u64> {
    stat.lines().find_map(|line| {
        let mut fields = line.split_whitespace();
        (fields.next()? == key)
            .then(|| fields.next()?.parse::<u64>().ok())
            .flatten()
    })
}

fn parse_cgroup_working_set(current_raw: &str, stat: &str, inactive_key: &str) -> Option<u64> {
    let current_bytes = current_raw.trim().parse::<u64>().ok()?;
    let inactive_file = memory_stat_value(stat, inactive_key)
        .or_else(|| {
            (inactive_key == "total_inactive_file")
                .then(|| memory_stat_value(stat, "inactive_file"))
                .flatten()
        })
        .unwrap_or_default();
    // Separate kernel snapshots; keep current_bytes if inactive_file races ahead.
    Some(
        current_bytes
            .checked_sub(inactive_file)
            .unwrap_or(current_bytes),
    )
}

#[cfg(test)]
#[path = "memory-test.rs"]
mod tests;
