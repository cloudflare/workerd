// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Background maintenance for KV `BLOB_CACHE` directories (`<root>/c/<processId>`).
//!
//! `kv.js` writes immutable blobs into `c/<processId>/<dir>-b-<hex>` using a shared process-wide
//! admission counter (`BundledProcessState::blobCacheBytes`) across `--multithreaded` worker
//! threads. The coordinator (or single-threaded server) cleans stale prior-process generations on
//! startup (retrying any directory whose cleanup failed) and periodically evicts oldest entries
//! (FIFO by mtime, not exact LRU) while reconciling the shared byte counter with on-disk usage.

use std::ffi::OsStr;
use std::path::Path;
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::SystemTime;

use crate::services::disk::is_entry_name;

/// Process-wide hard admission cap for KV `BLOB_CACHE` fills across all `BLOB_CACHE` directories.
/// Must match `BLOB_CACHE_BYTES` in `kv/kv.js`.
pub const KV_BLOB_CACHE_MAX_BYTES: u64 = 1024 * 1024 * 1024;

/// Combined steady-state byte target across all KV `BLOB_CACHE` generation directories
/// (`<root>/c/<processId>`) enforced by the periodic sweeper via FIFO-by-mtime eviction (not exact
/// LRU). Set to 75% of [`KV_BLOB_CACHE_MAX_BYTES`] (`BLOB_CACHE_BYTES` in `kv/kv.js`, 1 GiB) so
/// every sweep restores 256 MiB of admission headroom (>10x KV's 25 MiB `MAX_VALUE`) instead of
/// leaving the cache pinned near the hard admission cap.
pub const KV_BLOB_CACHE_SWEEP_TARGET_BYTES: u64 = KV_BLOB_CACHE_MAX_BYTES * 3 / 4;

const _: () = assert!(KV_BLOB_CACHE_SWEEP_TARGET_BYTES < KV_BLOB_CACHE_MAX_BYTES);

fn is_lower_hex(s: &str, len: usize) -> bool {
    s.len() == len && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

/// Flat KV blob cache entry name: `<64-hex-do-id>-b-<64-hex-blob-id>`.
fn is_kv_blob_name(name: &str) -> bool {
    let Some((dir, rest)) = name.split_once("-b-") else {
        return false;
    };
    is_lower_hex(dir, 64) && is_lower_hex(rest, 64)
}

/// Whether `name` is a [`crate::services::disk::Temporary::beside`] filename created for a KV blob
/// cache entry (`.<kv-blob-name>.<pid>.<nonce>.tmp`).
fn is_kv_blob_temp_file(name: &str) -> bool {
    let Some(stem) = name.strip_prefix('.').and_then(|s| s.strip_suffix(".tmp")) else {
        return false;
    };
    let Some((rest, nonce)) = stem.rsplit_once('.') else {
        return false;
    };
    if nonce.parse::<u64>().is_err() {
        return false;
    }
    let Some((orig, pid)) = rest.rsplit_once('.') else {
        return false;
    };
    is_kv_blob_name(orig) && pid.parse::<u32>().is_ok()
}

/// Whether an I/O error reflects a concurrent disappearance of the target path during background
/// cache cleanup (`clean_stale_blob_cache_generations` / `sweep_blob_cache_dirs`).
///
/// On Windows, unlinking a file that is already delete-pending (unlinked while another handle is
/// open) reports Win32 `ERROR_ACCESS_DENIED`, which Rust maps to `ErrorKind::PermissionDenied`.
/// HTTP request handlers in `services::disk` use `is_open_missing_race` and
/// `is_remove_missing_race` instead so real ACL denials on existing files propagate.
fn is_sweep_missing_race(error: &std::io::Error) -> bool {
    error.kind() == std::io::ErrorKind::NotFound
        || (cfg!(windows) && error.kind() == std::io::ErrorKind::PermissionDenied)
}

/// Accumulates non-missing-race removal errors across a cleanup or sweep pass so a single summary
/// warning can be logged at the end.
#[derive(Default)]
struct RemoveErrors {
    count: u64,
    first: Option<std::io::Error>,
}

impl RemoveErrors {
    fn record(&mut self, error: std::io::Error) {
        if !is_sweep_missing_race(&error) {
            self.count += 1;
            if self.first.is_none() {
                self.first = Some(error);
            }
        }
    }

    const fn count(&self) -> u64 {
        self.count
    }

    const fn first(&self) -> Option<&std::io::Error> {
        self.first.as_ref()
    }

    const fn has_errors(&self) -> bool {
        self.count > 0
    }
}

enum DirState {
    Real,
    Missing,
    Invalid,
}

/// Verifies via `symlink_metadata` that `dir` is a real directory (not a symlink or non-directory).
/// Returns [`DirState::Missing`] silently when `dir` does not exist; logs a warning and returns
/// [`DirState::Invalid`] on a symlink, non-directory, or metadata error.
fn verify_real_dir(dir: &Path, context: &str) -> DirState {
    match std::fs::symlink_metadata(dir) {
        Ok(meta) if meta.file_type().is_symlink() => {
            tracing::warn!(
                "KV blob cache {} is a symlink; refusing to {context} it",
                dir.display()
            );
            DirState::Invalid
        }
        Ok(meta) if !meta.is_dir() => {
            tracing::warn!(
                "KV blob cache {} is not a directory; refusing to {context} it",
                dir.display()
            );
            DirState::Invalid
        }
        Ok(_) => DirState::Real,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => DirState::Missing,
        Err(e) => {
            tracing::warn!("failed to inspect KV blob cache {}: {e}", dir.display());
            DirState::Invalid
        }
    }
}

enum OpenCacheDir {
    Opened(std::fs::ReadDir),
    Missing,
    Failed,
}

/// Opens `dir` after verifying via `symlink_metadata` that it is a real directory (not a symlink
/// or non-directory).
fn open_blob_cache_dir(dir: &Path, context: &str) -> OpenCacheDir {
    match verify_real_dir(dir, context) {
        DirState::Missing => return OpenCacheDir::Missing,
        DirState::Invalid => return OpenCacheDir::Failed,
        DirState::Real => {}
    }
    match std::fs::read_dir(dir) {
        Ok(entries) => OpenCacheDir::Opened(entries),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => OpenCacheDir::Missing,
        Err(e) => {
            tracing::warn!("failed to read KV blob cache {}: {e}", dir.display());
            OpenCacheDir::Failed
        }
    }
}

#[cfg(windows)]
fn remove_non_dir(path: &Path, is_symlink: bool) -> std::io::Result<()> {
    match std::fs::remove_file(path) {
        Ok(()) => Ok(()),
        Err(first) if is_symlink => match std::fs::remove_dir(path) {
            Ok(()) => Ok(()),
            Err(e) if e.kind() == std::io::ErrorKind::NotADirectory => Err(first),
            Err(e) => Err(e),
        },
        Err(e) => Err(e),
    }
}

#[cfg(not(windows))]
fn remove_non_dir(path: &Path, _is_symlink: bool) -> std::io::Result<()> {
    std::fs::remove_file(path)
}

/// Removes stale generation directories and leftover entries under `cache_dir` (`<root>/c`),
/// keeping only the active `current_gen` directory.
///
/// Checks via [`verify_real_dir`] that `cache_dir` is a real directory (not a symlink or
/// non-directory), removes stale subdirectories via [`std::fs::remove_dir_all`] (which unlinks
/// symlinks without following them), aggregates non-missing removal errors into one warning, and
/// checks `cancelled` between top-level entries.
///
/// Returns `true` if cleanup completed cleanly (`cache_dir` is absent or every non-`current_gen`
/// entry was removed with no non-missing errors and without cancellation), and `false` if
/// cancelled, refused, unreadable, or any removal failed so callers can retry later.
pub fn clean_stale_blob_cache_generations(
    cache_dir: &Path,
    current_gen: &str,
    cancelled: &AtomicBool,
) -> bool {
    if cancelled.load(Ordering::Relaxed) {
        return false;
    }
    let entries = match open_blob_cache_dir(cache_dir, "clean") {
        OpenCacheDir::Opened(entries) => entries,
        OpenCacheDir::Missing => return true,
        OpenCacheDir::Failed => return false,
    };
    let current = OsStr::new(current_gen);
    let mut errors = RemoveErrors::default();

    for entry in entries {
        if cancelled.load(Ordering::Relaxed) {
            return false;
        }
        let entry = match entry {
            Ok(entry) => entry,
            Err(e) => {
                errors.record(e);
                continue;
            }
        };
        if entry.file_name() == current {
            continue;
        }
        let file_type = match entry.file_type() {
            Ok(file_type) => file_type,
            Err(e) => {
                errors.record(e);
                continue;
            }
        };
        let path = entry.path();
        // `DirEntry::file_type()` never follows symlinks, so `is_dir()` is false for symlinks.
        let removed = if file_type.is_dir() {
            std::fs::remove_dir_all(&path)
        } else {
            remove_non_dir(&path, file_type.is_symlink())
        };
        if let Err(e) = removed {
            errors.record(e);
        }
    }

    if let Some(error) = errors.first() {
        tracing::warn!(
            "cleaning stale KV blob cache generations in {}: {} removal(s) failed (first: {error})",
            cache_dir.display(),
            errors.count()
        );
    }
    !errors.has_errors()
}

/// Evicts the oldest KV blob files (by mtime, with path tie-breaker) until `total <= max_bytes`,
/// returning the remaining total size.
fn evict_oldest_blobs(
    mut files: Vec<(SystemTime, PathBuf, u64)>,
    mut total: u64,
    max_bytes: u64,
    cancelled: &AtomicBool,
    errors: &mut RemoveErrors,
) -> u64 {
    files.sort_unstable_by(|a, b| a.0.cmp(&b.0).then_with(|| a.1.cmp(&b.1)));
    for (_, path, len) in files {
        if cancelled.load(Ordering::Relaxed) || total <= max_bytes {
            break;
        }
        match std::fs::remove_file(&path) {
            Ok(()) => total = total.saturating_sub(len),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
                total = total.saturating_sub(len);
            }
            Err(e) => {
                // Leave unremoved files (such as open files returning `PermissionDenied` on
                // Windows) accounted in `total` so the sweep tries other candidates and retries
                // them on the next pass.
                errors.record(e);
            }
        }
    }
    total
}

/// Accumulated blob candidates, byte total, and non-missing removal errors across one multi-root
/// sweep pass.
#[derive(Default)]
struct SweepScan {
    files: Vec<(SystemTime, PathBuf, u64)>,
    total: u64,
    errors: RemoveErrors,
}

impl SweepScan {
    /// Scans one active KV `BLOB_CACHE` generation directory (`<cache_dir>/<current_gen>`),
    /// removing stale `.tmp` files and appending valid blob entries to `self`.
    ///
    /// Returns `true` when the directory was scanned cleanly (including when `cache_dir` or
    /// `cache_dir/<current_gen>` does not exist yet), and `false` if cancelled, invalid (symlink
    /// or non-directory), or unreadable so callers stay fail-closed.
    fn scan_dir(
        &mut self,
        cache_dir: &Path,
        current_gen: &str,
        now: SystemTime,
        tmp_max_age: Duration,
        cancelled: &AtomicBool,
    ) -> bool {
        if cancelled.load(Ordering::Relaxed) {
            return false;
        }
        match verify_real_dir(cache_dir, "sweep") {
            DirState::Real => {}
            DirState::Missing => return true,
            DirState::Invalid => return false,
        }
        let gen_dir = cache_dir.join(current_gen);
        let entries = match open_blob_cache_dir(&gen_dir, "sweep") {
            OpenCacheDir::Opened(entries) => entries,
            OpenCacheDir::Missing => return true,
            OpenCacheDir::Failed => return false,
        };

        for entry in entries {
            if cancelled.load(Ordering::Relaxed) {
                return false;
            }
            let entry = match entry {
                Ok(entry) => entry,
                Err(e) => {
                    tracing::warn!("failed to read KV blob cache {}: {e}", gen_dir.display());
                    return false;
                }
            };
            let file_type = match entry.file_type() {
                Ok(file_type) => file_type,
                Err(e) if is_sweep_missing_race(&e) => continue,
                Err(e) => {
                    tracing::warn!(
                        "failed to inspect KV blob cache entry in {}: {e}",
                        gen_dir.display()
                    );
                    return false;
                }
            };
            if !file_type.is_file() {
                continue;
            }
            let path = entry.path();
            let name = entry.file_name();
            let name = name.to_string_lossy();
            if is_kv_blob_temp_file(&name) {
                // A future mtime (`duration_since` error after a backward clock step) is treated as
                // non-stale so an in-flight write is not unlinked prematurely.
                let is_stale = entry
                    .metadata()
                    .ok()
                    .and_then(|meta| meta.modified().ok())
                    .and_then(|modified| now.duration_since(modified).ok())
                    .is_some_and(|age| age >= tmp_max_age);
                if is_stale && let Err(e) = std::fs::remove_file(&path) {
                    self.errors.record(e);
                }
                continue;
            }
            if !is_kv_blob_name(&name) {
                continue;
            }
            let metadata = match entry.metadata() {
                Ok(metadata) => metadata,
                Err(e) if is_sweep_missing_race(&e) => continue,
                Err(e) => {
                    tracing::warn!("failed to stat KV blob {}: {e}", path.display());
                    return false;
                }
            };
            let len = metadata.len();
            let modified = metadata.modified().unwrap_or(SystemTime::UNIX_EPOCH);
            self.total = self.total.saturating_add(len);
            self.files.push((modified, path, len));
        }

        true
    }
}

/// Enforces one combined `target_bytes` budget across all active KV `BLOB_CACHE` generation
/// directories (`<cache_dir>/<current_gen>` for each `cache_dir` in `cache_dirs`) using periodic
/// FIFO-by-mtime eviction (not exact LRU).
///
/// For each directory, verifies via [`verify_real_dir`] that `cache_dir` and
/// `cache_dir/<current_gen>` are real directories (not symlinks or non-directories), removes
/// orphaned [`crate::services::disk::Temporary::beside`] `.tmp` files for KV blobs older than
/// `tmp_max_age`, and collects `<64-hex>-b-<64-hex>` blob files across all directories. Oldest
/// blobs across all directories are then evicted together by mtime until combined size is at most
/// `target_bytes`.
///
/// Returns `Some(remaining_bytes)` across all directories after eviction (`Missing` directories
/// contribute `0`), or `None` if cancelled, `current_gen` is invalid, or any directory is a
/// symlink, non-directory, or unreadable (`Invalid` / `Failed` / `read_dir` error) so callers stay
/// fail-closed and do not reset the shared admission counter to a partial or zero count.
pub fn sweep_blob_cache_dirs(
    cache_dirs: &[impl AsRef<Path>],
    current_gen: &str,
    target_bytes: u64,
    tmp_max_age: Duration,
    cancelled: &AtomicBool,
) -> Option<u64> {
    if cancelled.load(Ordering::Relaxed) || !is_entry_name(current_gen) {
        return None;
    }

    let now = SystemTime::now();
    let mut scan = SweepScan::default();
    let mut ok = true;

    for cache_dir in cache_dirs {
        if !scan.scan_dir(cache_dir.as_ref(), current_gen, now, tmp_max_age, cancelled) {
            ok = false;
            break;
        }
    }

    if ok && scan.total > target_bytes {
        scan.total = evict_oldest_blobs(
            scan.files,
            scan.total,
            target_bytes,
            cancelled,
            &mut scan.errors,
        );
    }

    if let Some(error) = scan.errors.first() {
        tracing::warn!(
            "sweeping KV blob cache ({} dir(s)): {} removal(s) failed (first: {error})",
            cache_dirs.len(),
            scan.errors.count()
        );
    }

    if !ok || cancelled.load(Ordering::Relaxed) {
        return None;
    }
    Some(scan.total)
}

#[cfg(test)]
#[path = "kv_blob_cache-test.rs"]
mod tests;
