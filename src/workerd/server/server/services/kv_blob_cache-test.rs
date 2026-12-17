// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::io::Write;
use std::sync::atomic::AtomicU64;

use super::*;
use crate::services::disk::Temporary;

struct TempDir(PathBuf);

impl TempDir {
    fn new(name: &str) -> Self {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let dir = PathBuf::from(
            std::env::var_os("TEST_TMPDIR").unwrap_or_else(|| std::env::temp_dir().into()),
        )
        .join(format!(
            "kv-blob-cache-test-{name}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("creating test dir");
        Self(dir)
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

fn write_with_age(path: &Path, bytes: &[u8], age: Duration) {
    let mut file = std::fs::File::create(path).expect("creating file");
    file.write_all(bytes).expect("writing file");
    let modified = SystemTime::now()
        .checked_sub(age)
        .expect("timestamp in range");
    file.set_modified(modified).expect("setting mtime");
}

fn kv_blob_name(tag: u8) -> String {
    format!("{:064x}-b-{:064x}", u64::from(tag), u64::from(tag) + 1)
}

const CURRENT_GEN: &str = "11111111-2222-4333-8444-555555555555";
const OLD_GEN: &str = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";

fn sweep_blob_cache(
    cache_dir: &Path,
    current_gen: &str,
    target_bytes: u64,
    tmp_max_age: Duration,
    cancelled: &AtomicBool,
) -> Option<u64> {
    sweep_blob_cache_dirs(
        std::slice::from_ref(&cache_dir),
        current_gen,
        target_bytes,
        tmp_max_age,
        cancelled,
    )
}

#[test]
fn kv_cache_name_matchers_reject_unrelated_entries() {
    let valid_blob = kv_blob_name(1);
    assert!(is_kv_blob_name(&valid_blob));
    assert!(!is_kv_blob_name("plain-file"));
    assert!(!is_kv_blob_name(&format!("{}-b-short", "a".repeat(64))));
    assert!(!is_kv_blob_name(&format!(
        "{}-b-{}",
        "A".repeat(64),
        "b".repeat(64)
    )));

    assert!(is_kv_blob_temp_file(&format!(".{valid_blob}.42.7.tmp")));
    assert!(!is_kv_blob_temp_file(".unrelated.42.7.tmp"));
    assert!(!is_kv_blob_temp_file(".42.0.tmp"));
    assert!(!is_kv_blob_temp_file(&format!("{valid_blob}.42.0.tmp")));
    assert!(!is_kv_blob_temp_file(&format!(
        ".{valid_blob}.notpid.0.tmp"
    )));
    assert!(!is_kv_blob_temp_file(&format!(
        ".{valid_blob}.42.notnonce.tmp"
    )));
    assert!(!is_kv_blob_temp_file(&format!(".{valid_blob}.42.0")));
}

#[test]
fn temporary_beside_matches_kv_blob_temp_file() {
    let tmp = TempDir::new("temp-roundtrip");
    let gen_dir = tmp.path().join("c").join(CURRENT_GEN);

    let blob_path = gen_dir.join(kv_blob_name(1));
    let (blob_temp, _blob_file) = Temporary::beside(&blob_path).expect("creating blob temp file");
    let blob_temp_name = blob_temp
        .path()
        .file_name()
        .expect("temp file name")
        .to_string_lossy();
    assert!(
        is_kv_blob_temp_file(&blob_temp_name),
        "Temporary::beside filename {blob_temp_name:?} must match is_kv_blob_temp_file"
    );

    let unrelated_path = gen_dir.join("unrelated.bin");
    let (other_temp, _other_file) =
        Temporary::beside(&unrelated_path).expect("creating unrelated temp file");
    let other_temp_name = other_temp
        .path()
        .file_name()
        .expect("temp file name")
        .to_string_lossy();
    assert!(
        !is_kv_blob_temp_file(&other_temp_name),
        "unrelated Temporary::beside filename {other_temp_name:?} must not match"
    );
}

#[test]
fn clean_stale_blob_cache_generations_removes_old_and_preserves_current() {
    let tmp = TempDir::new("clean-stale-gens");
    let cache = tmp.path().join("c");
    let current_dir = cache.join(CURRENT_GEN);
    let old_dir = cache.join(OLD_GEN);
    let nested = old_dir.join("deep/nested/subdir");
    let legacy_dir = cache.join("0123456789abcdef/ns/b");

    std::fs::create_dir_all(&current_dir).expect("creating current gen dir");
    std::fs::create_dir_all(&nested).expect("creating nested old gen dir");
    std::fs::create_dir_all(&legacy_dir).expect("creating legacy dir");

    let current_blob = current_dir.join(kv_blob_name(1));
    std::fs::write(&current_blob, b"active-blob").expect("writing current blob");
    std::fs::write(old_dir.join(kv_blob_name(2)), b"old-blob").expect("writing old blob");
    std::fs::write(nested.join("leaf"), b"nested-leaf").expect("writing nested leaf");
    std::fs::write(legacy_dir.join("legacy-blob"), b"legacy").expect("writing legacy blob");
    let flat_blob = cache.join(kv_blob_name(3));
    std::fs::write(&flat_blob, b"flat-blob").expect("writing flat blob");
    let orphan_tmp = cache.join(format!(".{}.9999.0.tmp", kv_blob_name(4)));
    std::fs::write(&orphan_tmp, b"tmp").expect("writing orphan tmp");

    // Sibling DO storage under `<root>` must stay untouched.
    let sibling = tmp.path().join("KVNamespace");
    std::fs::create_dir_all(&sibling).expect("creating sibling dir");
    std::fs::write(sibling.join("metadata.sqlite"), b"sqlite").expect("writing sibling");

    let cancelled = AtomicBool::new(false);
    assert!(clean_stale_blob_cache_generations(
        &cache,
        CURRENT_GEN,
        &cancelled
    ));

    assert!(current_blob.exists());
    assert_eq!(
        std::fs::read(&current_blob).expect("reading active blob"),
        b"active-blob"
    );
    assert!(!old_dir.exists());
    assert!(!cache.join("0123456789abcdef").exists());
    assert!(!flat_blob.exists());
    assert!(!orphan_tmp.exists());
    assert!(sibling.join("metadata.sqlite").exists());
}

#[test]
fn clean_stale_blob_cache_generations_handles_missing_and_non_dir() {
    let tmp = TempDir::new("clean-missing");
    let missing = tmp.path().join("c");
    let cancelled = AtomicBool::new(false);
    assert!(clean_stale_blob_cache_generations(
        &missing,
        CURRENT_GEN,
        &cancelled
    ));
    assert!(!missing.exists());

    std::fs::write(&missing, b"regular-file").expect("writing regular file at c");
    assert!(!clean_stale_blob_cache_generations(
        &missing,
        CURRENT_GEN,
        &cancelled
    ));
    assert_eq!(
        std::fs::read(&missing).expect("reading untouched file"),
        b"regular-file"
    );
}

#[cfg(unix)]
#[test]
fn clean_stale_blob_cache_generations_refuses_symlinked_cache_and_unlinks_inner_symlinks() {
    let tmp = TempDir::new("clean-symlinks");
    let ext_dir = tmp.path().join("external-dir");
    let ext_file = tmp.path().join("external-file.bin");
    std::fs::create_dir_all(&ext_dir).expect("creating external dir");
    std::fs::write(ext_dir.join("keep.txt"), b"dir-keep").expect("writing external dir file");
    std::fs::write(&ext_file, b"file-keep").expect("writing external file");

    // 1. Symlinked `<root>/c` is refused without touching the link or target.
    let linked_cache = tmp.path().join("c-link");
    std::os::unix::fs::symlink(&ext_dir, &linked_cache).expect("symlinking cache");
    let cancelled = AtomicBool::new(false);
    assert!(!clean_stale_blob_cache_generations(
        &linked_cache,
        CURRENT_GEN,
        &cancelled
    ));
    assert!(linked_cache.symlink_metadata().is_ok());
    assert_eq!(
        std::fs::read(ext_dir.join("keep.txt")).expect("reading external dir"),
        b"dir-keep"
    );

    // 2. Symlinks inside `<root>/c` and inside stale generations are unlinked without touching
    //    their external targets.
    let cache = tmp.path().join("c");
    let current_dir = cache.join(CURRENT_GEN);
    let old_dir = cache.join(OLD_GEN).join("nested");
    std::fs::create_dir_all(&current_dir).expect("creating current dir");
    std::fs::create_dir_all(&old_dir).expect("creating old nested dir");
    std::fs::write(current_dir.join(kv_blob_name(1)), b"keep-current").expect("writing current");

    let top_dir_link = cache.join("stale-dir-link");
    let top_file_link = cache.join("stale-file-link");
    let inner_dir_link = old_dir.join("inner-dir-link");
    let inner_file_link = old_dir.join("inner-file-link");
    std::os::unix::fs::symlink(&ext_dir, &top_dir_link).expect("symlinking top dir");
    std::os::unix::fs::symlink(&ext_file, &top_file_link).expect("symlinking top file");
    std::os::unix::fs::symlink(&ext_dir, &inner_dir_link).expect("symlinking inner dir");
    std::os::unix::fs::symlink(&ext_file, &inner_file_link).expect("symlinking inner file");

    assert!(clean_stale_blob_cache_generations(
        &cache,
        CURRENT_GEN,
        &cancelled
    ));

    assert!(top_dir_link.symlink_metadata().is_err());
    assert!(top_file_link.symlink_metadata().is_err());
    assert!(!cache.join(OLD_GEN).exists());
    assert!(current_dir.join(kv_blob_name(1)).exists());
    assert_eq!(
        std::fs::read(ext_dir.join("keep.txt")).expect("reading external dir"),
        b"dir-keep"
    );
    assert_eq!(
        std::fs::read(&ext_file).expect("reading external file"),
        b"file-keep"
    );
}

#[cfg(unix)]
#[test]
fn clean_stale_blob_cache_generations_returns_false_on_removal_failure_and_succeeds_on_retry() {
    use std::os::unix::fs::PermissionsExt;

    struct RestoreMode(PathBuf);
    impl Drop for RestoreMode {
        fn drop(&mut self) {
            let _ = std::fs::set_permissions(&self.0, std::fs::Permissions::from_mode(0o755));
        }
    }

    let tmp = TempDir::new("clean-perm-error");
    let cache = tmp.path().join("c");
    let old_dir = cache.join(OLD_GEN);
    std::fs::create_dir_all(&old_dir).expect("creating old gen dir");
    std::fs::write(old_dir.join("stale"), b"stale").expect("writing stale blob");

    std::fs::set_permissions(&cache, std::fs::Permissions::from_mode(0o555))
        .expect("chmod cache dir");
    let _restore_cache = RestoreMode(cache.clone());
    // Skip the permission-denied assertion when running as root (where 0o555 does not block writes).
    if std::fs::File::create(cache.join("root-probe")).is_ok() {
        return;
    }

    let cancelled = AtomicBool::new(false);
    assert!(!clean_stale_blob_cache_generations(
        &cache,
        CURRENT_GEN,
        &cancelled
    ));
    assert!(old_dir.exists());

    std::fs::set_permissions(&cache, std::fs::Permissions::from_mode(0o755))
        .expect("restoring cache dir mode");
    assert!(clean_stale_blob_cache_generations(
        &cache,
        CURRENT_GEN,
        &cancelled
    ));
    assert!(!old_dir.exists());
}

#[test]
fn clean_stale_blob_cache_generations_respects_cancellation() {
    let tmp = TempDir::new("clean-cancelled");
    let cache = tmp.path().join("c");
    let old_dir = cache.join(OLD_GEN);
    std::fs::create_dir_all(&old_dir).expect("creating old gen dir");
    std::fs::write(old_dir.join("keep"), b"keep").expect("writing file");

    let cancelled = AtomicBool::new(true);
    assert!(!clean_stale_blob_cache_generations(
        &cache,
        CURRENT_GEN,
        &cancelled
    ));

    assert!(old_dir.join("keep").exists());
}

#[test]
fn sweep_blob_cache_handles_missing_cache_and_missing_generation() {
    let tmp = TempDir::new("missing-dir");
    let cache = tmp.path().join("c");
    let cancelled = AtomicBool::new(false);
    assert_eq!(
        sweep_blob_cache(
            &cache,
            CURRENT_GEN,
            1024,
            Duration::from_secs(60),
            &cancelled,
        ),
        Some(0)
    );
    assert!(!cache.exists());

    // Existing `c/` where `c/<current_gen>` has not been created yet returns `Some(0)` and leaves
    // sibling entries untouched.
    let sibling = cache.join(OLD_GEN);
    std::fs::create_dir_all(&sibling).expect("creating sibling gen");
    std::fs::write(sibling.join(kv_blob_name(1)), b"other-gen").expect("writing sibling blob");
    assert_eq!(
        sweep_blob_cache(&cache, CURRENT_GEN, 0, Duration::ZERO, &cancelled),
        Some(0)
    );
    assert!(sibling.join(kv_blob_name(1)).exists());

    // Invalid generation names that could escape `c/` fail closed (`None`) without touching `c/`.
    for bad_gen in ["", ".", "..", "a/b"] {
        assert_eq!(
            sweep_blob_cache(&cache, bad_gen, 0, Duration::ZERO, &cancelled),
            None
        );
    }
    assert!(sibling.join(kv_blob_name(1)).exists());
}

#[test]
fn sweep_blob_cache_leaves_files_when_under_budget() {
    let tmp = TempDir::new("under-budget");
    let cache = tmp.path().join("c");
    let gen_dir = cache.join(CURRENT_GEN);
    std::fs::create_dir_all(&gen_dir).expect("creating gen dir");
    let a = kv_blob_name(1);
    let b = kv_blob_name(2);
    write_with_age(&gen_dir.join(&a), &[b'a'; 100], Duration::from_secs(30));
    write_with_age(&gen_dir.join(&b), &[b'b'; 100], Duration::from_secs(10));

    let cancelled = AtomicBool::new(false);
    assert_eq!(
        sweep_blob_cache(
            &cache,
            CURRENT_GEN,
            200,
            Duration::from_secs(60),
            &cancelled,
        ),
        Some(200)
    );

    assert!(gen_dir.join(&a).exists());
    assert!(gen_dir.join(&b).exists());
}

#[test]
fn sweep_blob_cache_evicts_oldest_in_current_gen_only() {
    let tmp = TempDir::new("evict-oldest");
    let cache = tmp.path().join("c");
    let gen_dir = cache.join(CURRENT_GEN);
    let other_gen = cache.join(OLD_GEN);
    std::fs::create_dir_all(&gen_dir).expect("creating current gen dir");
    std::fs::create_dir_all(&other_gen).expect("creating sibling gen dir");

    let f1 = kv_blob_name(1);
    let f2 = kv_blob_name(2);
    let f3 = kv_blob_name(3);
    let f4 = kv_blob_name(4);
    write_with_age(&gen_dir.join(&f1), &[1u8; 100], Duration::from_secs(40));
    write_with_age(&gen_dir.join(&f2), &[2u8; 100], Duration::from_secs(30));
    write_with_age(&gen_dir.join(&f3), &[3u8; 100], Duration::from_secs(20));
    write_with_age(&gen_dir.join(&f4), &[4u8; 100], Duration::from_secs(10));
    // An unrelated file is neither counted toward the KV budget nor evicted.
    write_with_age(
        &gen_dir.join("unrelated.bin"),
        &[9u8; 500],
        Duration::from_secs(100),
    );
    // A sibling generation is untouched by `sweep_blob_cache`.
    let sibling_blob = other_gen.join(kv_blob_name(5));
    write_with_age(&sibling_blob, &[5u8; 500], Duration::from_secs(200));

    let cancelled = AtomicBool::new(false);
    assert_eq!(
        sweep_blob_cache(
            &cache,
            CURRENT_GEN,
            200,
            Duration::from_secs(60),
            &cancelled,
        ),
        Some(200)
    );

    assert!(!gen_dir.join(&f1).exists());
    assert!(!gen_dir.join(&f2).exists());
    assert!(gen_dir.join(&f3).exists());
    assert!(gen_dir.join(&f4).exists());
    assert!(gen_dir.join("unrelated.bin").exists());
    assert!(sibling_blob.exists());
}

#[test]
fn sweep_blob_cache_cleans_stale_tmps_and_preserves_fresh_and_future() {
    let tmp = TempDir::new("tmp-cleanup");
    let cache = tmp.path().join("c");
    let gen_dir = cache.join(CURRENT_GEN);
    std::fs::create_dir_all(&gen_dir).expect("creating gen dir");
    let my_pid = std::process::id();

    let fresh_tmp = gen_dir.join(format!(".{}.{my_pid}.0.tmp", kv_blob_name(1)));
    let stale_tmp = gen_dir.join(format!(".{}.{my_pid}.1.tmp", kv_blob_name(2)));
    let future_tmp = gen_dir.join(format!(".{}.{my_pid}.2.tmp", kv_blob_name(3)));
    let unrelated_tmp = gen_dir.join(format!(".unrelated.{my_pid}.3.tmp"));
    let unrelated_dotfile = gen_dir.join(".keep");

    write_with_age(&fresh_tmp, b"fresh", Duration::from_secs(0));
    write_with_age(&stale_tmp, b"stale", Duration::from_secs(600));
    {
        let mut file = std::fs::File::create(&future_tmp).expect("creating future tmp");
        file.write_all(b"future").expect("writing future tmp");
        file.set_modified(SystemTime::now() + Duration::from_secs(3600))
            .expect("setting future mtime");
    }
    write_with_age(&unrelated_tmp, b"other", Duration::from_secs(600));
    write_with_age(&unrelated_dotfile, b"keep", Duration::from_secs(600));

    let cancelled = AtomicBool::new(false);
    assert_eq!(
        sweep_blob_cache(
            &cache,
            CURRENT_GEN,
            1024,
            Duration::from_secs(60),
            &cancelled,
        ),
        Some(0)
    );

    assert!(fresh_tmp.exists());
    assert!(!stale_tmp.exists());
    assert!(future_tmp.exists());
    assert!(unrelated_tmp.exists());
    assert!(unrelated_dotfile.exists());
}

#[cfg(unix)]
#[test]
fn sweep_blob_cache_refuses_symlinks() {
    let tmp = TempDir::new("sweep-symlinks");
    let ext_cache = tmp.path().join("external-cache");
    let ext_gen = ext_cache.join(CURRENT_GEN);
    let ext_file = tmp.path().join("external-file.bin");
    std::fs::create_dir_all(&ext_gen).expect("creating external gen dir");
    let blob = kv_blob_name(7);
    std::fs::write(ext_gen.join(&blob), b"do-not-delete").expect("writing external blob");
    std::fs::write(&ext_file, b"file-keep").expect("writing external file");

    let cancelled = AtomicBool::new(false);

    // 1. Symlinked `<root>/c` is refused and fails closed (`None`).
    let cache_link = tmp.path().join("c-link");
    std::os::unix::fs::symlink(&ext_cache, &cache_link).expect("symlinking cache");
    assert_eq!(
        sweep_blob_cache(&cache_link, CURRENT_GEN, 0, Duration::ZERO, &cancelled),
        None
    );
    assert!(cache_link.symlink_metadata().is_ok());
    assert_eq!(
        std::fs::read(ext_gen.join(&blob)).expect("reading external blob"),
        b"do-not-delete"
    );

    // 2. Symlinked `<root>/c/<current_gen>` is refused and fails closed (`None`).
    let cache = tmp.path().join("c");
    std::fs::create_dir_all(&cache).expect("creating cache dir");
    let gen_link = cache.join(CURRENT_GEN);
    std::os::unix::fs::symlink(&ext_gen, &gen_link).expect("symlinking gen dir");
    assert_eq!(
        sweep_blob_cache(&cache, CURRENT_GEN, 0, Duration::ZERO, &cancelled),
        None
    );
    assert!(gen_link.symlink_metadata().is_ok());
    assert_eq!(
        std::fs::read(ext_gen.join(&blob)).expect("reading external blob"),
        b"do-not-delete"
    );

    // 3. Symlinked blob entry inside real `<root>/c/<current_gen>` is ignored.
    let real_cache = tmp.path().join("real-c");
    let real_gen = real_cache.join(CURRENT_GEN);
    std::fs::create_dir_all(&real_gen).expect("creating real gen dir");
    let file_link = real_gen.join(&blob);
    std::os::unix::fs::symlink(&ext_file, &file_link).expect("symlinking blob file");
    assert_eq!(
        sweep_blob_cache(&real_cache, CURRENT_GEN, 0, Duration::ZERO, &cancelled),
        Some(0)
    );
    assert!(file_link.symlink_metadata().is_ok());
    assert_eq!(
        std::fs::read(&ext_file).expect("reading external file"),
        b"file-keep"
    );

    // 4. Multi-root sweep with one healthy root and one symlinked root fails closed (`None`).
    let real_blob = real_gen.join(kv_blob_name(8));
    std::fs::write(&real_blob, b"healthy-blob").expect("writing healthy blob");
    assert_eq!(
        sweep_blob_cache_dirs(
            &[real_cache.clone(), cache_link.clone()],
            CURRENT_GEN,
            0,
            Duration::ZERO,
            &cancelled,
        ),
        None
    );
    assert_eq!(
        sweep_blob_cache_dirs(
            &[cache_link, real_cache],
            CURRENT_GEN,
            0,
            Duration::ZERO,
            &cancelled,
        ),
        None
    );
    assert!(real_blob.exists());
}

#[test]
fn sweep_blob_cache_respects_cancellation() {
    let tmp = TempDir::new("cancelled");
    let cache = tmp.path().join("c");
    let gen_dir = cache.join(CURRENT_GEN);
    std::fs::create_dir_all(&gen_dir).expect("creating gen dir");
    let blob = gen_dir.join(kv_blob_name(1));
    let stale_tmp = gen_dir.join(format!(".{}.42.0.tmp", kv_blob_name(2)));
    std::fs::write(&blob, b"keep-on-cancel").expect("writing blob");
    write_with_age(&stale_tmp, b"keep-tmp", Duration::from_secs(600));

    let cancelled = AtomicBool::new(true);
    assert_eq!(
        sweep_blob_cache(&cache, CURRENT_GEN, 0, Duration::ZERO, &cancelled),
        None
    );

    assert!(blob.exists());
    assert!(stale_tmp.exists());
}

#[test]
fn sweep_blob_cache_fails_closed_on_non_dir_and_invalid_multi_root() {
    let tmp = TempDir::new("non-dir-fail-closed");
    let cancelled = AtomicBool::new(false);

    // 1. Regular file at `<root>/c` returns `None`.
    let file_cache = tmp.path().join("file-c");
    std::fs::write(&file_cache, b"not-a-dir").expect("writing regular file at c");
    assert_eq!(
        sweep_blob_cache(&file_cache, CURRENT_GEN, 1024, Duration::ZERO, &cancelled),
        None
    );

    // 2. Regular file at `<root>/c/<current_gen>` returns `None`.
    let cache_with_file_gen = tmp.path().join("dir-c");
    std::fs::create_dir_all(&cache_with_file_gen).expect("creating cache dir");
    std::fs::write(cache_with_file_gen.join(CURRENT_GEN), b"not-a-dir")
        .expect("writing regular file at gen");
    assert_eq!(
        sweep_blob_cache(
            &cache_with_file_gen,
            CURRENT_GEN,
            1024,
            Duration::ZERO,
            &cancelled
        ),
        None
    );

    // 3. Multi-root sweep returns `None` when any root is invalid regardless of order, without
    //    evicting blobs from the healthy root.
    let good_cache = tmp.path().join("good-c");
    let good_gen = good_cache.join(CURRENT_GEN);
    std::fs::create_dir_all(&good_gen).expect("creating good gen dir");
    let good_blob = good_gen.join(kv_blob_name(1));
    write_with_age(&good_blob, &[1u8; 200], Duration::from_secs(30));

    assert_eq!(
        sweep_blob_cache_dirs(
            &[good_cache.clone(), file_cache.clone()],
            CURRENT_GEN,
            0,
            Duration::from_secs(60),
            &cancelled,
        ),
        None
    );
    assert_eq!(
        sweep_blob_cache_dirs(
            &[file_cache, good_cache.clone()],
            CURRENT_GEN,
            0,
            Duration::from_secs(60),
            &cancelled,
        ),
        None
    );
    assert!(good_blob.exists());

    // 4. Multi-root sweep with an unreadable directory fails closed (`None`).
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;

        struct RestoreMode(PathBuf);
        impl Drop for RestoreMode {
            fn drop(&mut self) {
                let _ = std::fs::set_permissions(&self.0, std::fs::Permissions::from_mode(0o755));
            }
        }

        let unreadable_cache = tmp.path().join("unreadable-c");
        let unreadable_gen = unreadable_cache.join(CURRENT_GEN);
        std::fs::create_dir_all(&unreadable_gen).expect("creating unreadable gen dir");
        std::fs::set_permissions(&unreadable_gen, std::fs::Permissions::from_mode(0o000))
            .expect("chmod unreadable gen dir");
        let _restore = RestoreMode(unreadable_gen.clone());
        // Skip the permission-denied assertion when running as root (where 0o000 still reads).
        if std::fs::read_dir(&unreadable_gen).is_err() {
            assert_eq!(
                sweep_blob_cache(
                    &unreadable_cache,
                    CURRENT_GEN,
                    1024,
                    Duration::ZERO,
                    &cancelled,
                ),
                None
            );
            assert_eq!(
                sweep_blob_cache_dirs(
                    &[good_cache, unreadable_cache],
                    CURRENT_GEN,
                    0,
                    Duration::from_secs(60),
                    &cancelled,
                ),
                None
            );
            assert!(good_blob.exists());
        }
    }
}

#[test]
fn sweep_blob_cache_target_restores_admission_headroom() {
    // Production constants must leave substantial admission headroom below the hard cap
    // (>= 10x KV's 25 MiB max value size).
    const KV_MAX_VALUE: u64 = 25 * 1024 * 1024;
    // Mirror `SharedBlobCacheBytes::tryReserve` at test scale with the same 3/4 target ratio.
    fn try_reserve(counter: &AtomicU64, size: u64, cap: u64) -> bool {
        let mut current = counter.load(Ordering::Relaxed);
        loop {
            let Some(next) = current.checked_add(size) else {
                return false;
            };
            if next > cap {
                return false;
            }
            match counter.compare_exchange_weak(current, next, Ordering::Relaxed, Ordering::Relaxed)
            {
                Ok(_) => return true,
                Err(actual) => current = actual,
            }
        }
    }

    const {
        assert!(KV_BLOB_CACHE_MAX_BYTES == 1024 * 1024 * 1024);
        assert!(KV_BLOB_CACHE_SWEEP_TARGET_BYTES == 768 * 1024 * 1024);
        assert!(KV_BLOB_CACHE_MAX_BYTES - KV_BLOB_CACHE_SWEEP_TARGET_BYTES >= 10 * KV_MAX_VALUE);
    }

    let admission_cap: u64 = 1024;
    let sweep_target: u64 = admission_cap * 3 / 4; // 768
    let counter = AtomicU64::new(0);

    let tmp = TempDir::new("target-headroom");
    let cache = tmp.path().join("c");
    let gen_dir = cache.join(CURRENT_GEN);
    std::fs::create_dir_all(&gen_dir).expect("creating gen dir");

    // Fill the cache near `admission_cap` (980 bytes: between `sweep_target` and `admission_cap`).
    let sizes_and_ages = [
        (1u8, 200usize, 50u64),
        (2, 200, 40),
        (3, 200, 30),
        (4, 200, 20),
        (5, 180, 10),
    ];
    for (tag, size, age) in sizes_and_ages {
        assert!(try_reserve(&counter, size as u64, admission_cap));
        write_with_age(
            &gen_dir.join(kv_blob_name(tag)),
            &vec![tag; size],
            Duration::from_secs(age),
        );
    }
    assert_eq!(counter.load(Ordering::Relaxed), 980);

    // Before sweeping, a new 200-byte blob cannot be admitted (980 + 200 > 1024).
    assert!(!try_reserve(&counter, 200, admission_cap));

    // Sweeping trims below `sweep_target` (768) even though usage is below `admission_cap` (1024).
    let cancelled = AtomicBool::new(false);
    let remaining = sweep_blob_cache(
        &cache,
        CURRENT_GEN,
        sweep_target,
        Duration::from_secs(60),
        &cancelled,
    )
    .expect("sweep should succeed");
    assert!(
        remaining <= sweep_target,
        "remaining {remaining} should be <= sweep target {sweep_target}"
    );
    assert_eq!(remaining, 580);
    assert!(!gen_dir.join(kv_blob_name(1)).exists());
    assert!(!gen_dir.join(kv_blob_name(2)).exists());
    assert!(gen_dir.join(kv_blob_name(3)).exists());
    assert!(gen_dir.join(kv_blob_name(4)).exists());
    assert!(gen_dir.join(kv_blob_name(5)).exists());

    // After reconciling the shared counter, the new 200-byte blob is admitted.
    counter.store(remaining, Ordering::Relaxed);
    assert!(try_reserve(&counter, 200, admission_cap));
    assert_eq!(counter.load(Ordering::Relaxed), 780);
}

#[test]
fn sweep_blob_cache_dirs_enforces_combined_budget_across_roots() {
    let tmp = TempDir::new("combined-budget");
    let cache_a = tmp.path().join("root-a").join("c");
    let cache_b = tmp.path().join("root-b").join("c");
    let cache_missing = tmp.path().join("root-missing").join("c");
    let gen_a = cache_a.join(CURRENT_GEN);
    let gen_b = cache_b.join(CURRENT_GEN);
    std::fs::create_dir_all(&gen_a).expect("creating gen_a");
    std::fs::create_dir_all(&gen_b).expect("creating gen_b");

    // Each root holds 600 bytes (< 768 individually), but 1200 bytes combined (> 768).
    let a1 = kv_blob_name(1);
    let a2 = kv_blob_name(2);
    let a3 = kv_blob_name(3);
    let b1 = kv_blob_name(4);
    let b2 = kv_blob_name(5);
    let b3 = kv_blob_name(6);
    write_with_age(&gen_a.join(&a1), &[1u8; 200], Duration::from_secs(60));
    write_with_age(&gen_b.join(&b1), &[4u8; 200], Duration::from_secs(50));
    write_with_age(&gen_a.join(&a2), &[2u8; 200], Duration::from_secs(40));
    write_with_age(&gen_b.join(&b2), &[5u8; 200], Duration::from_secs(30));
    write_with_age(&gen_a.join(&a3), &[3u8; 200], Duration::from_secs(20));
    write_with_age(&gen_b.join(&b3), &[6u8; 200], Duration::from_secs(10));

    let pid = std::process::id();
    let stale_tmp_a = gen_a.join(format!(".{}.{pid}.1.tmp", kv_blob_name(7)));
    let stale_tmp_b = gen_b.join(format!(".{}.{pid}.2.tmp", kv_blob_name(8)));
    write_with_age(&stale_tmp_a, b"stale-a", Duration::from_secs(600));
    write_with_age(&stale_tmp_b, b"stale-b", Duration::from_secs(600));

    let cancelled = AtomicBool::new(false);
    let remaining = sweep_blob_cache_dirs(
        &[cache_a, cache_missing, cache_b],
        CURRENT_GEN,
        768,
        Duration::from_secs(60),
        &cancelled,
    );
    // Global oldest-first eviction removes a1 (60s), b1 (50s), a2 (40s) -> 600 bytes remaining.
    assert_eq!(remaining, Some(600));
    assert!(!gen_a.join(&a1).exists());
    assert!(!gen_b.join(&b1).exists());
    assert!(!gen_a.join(&a2).exists());
    assert!(gen_b.join(&b2).exists());
    assert!(gen_a.join(&a3).exists());
    assert!(gen_b.join(&b3).exists());
    assert!(!stale_tmp_a.exists());
    assert!(!stale_tmp_b.exists());
}
