use super::*;

#[test]
fn parses_cgroup_limits_and_working_set() {
    assert_eq!(parse_cgroup_limit("536870912\n"), Some(512 * MIB));
    assert_eq!(parse_cgroup_limit("max\n"), None);
    assert_eq!(parse_cgroup_limit("0\n"), None);
    assert_eq!(parse_cgroup_limit("9223372036854771712\n"), None);
    assert_eq!(parse_cgroup_limit("not-a-number"), None);

    assert_eq!(
        parse_cgroup_working_set(
            "400000000\n",
            "anon 250000000\ninactive_file 100000000\n",
            "inactive_file",
        ),
        Some(300_000_000)
    );
    assert_eq!(
        parse_cgroup_working_set(
            "400000000\n",
            "total_inactive_file 50000000\ninactive_file 10000000\n",
            "total_inactive_file",
        ),
        Some(350_000_000)
    );
    assert_eq!(
        parse_cgroup_working_set(
            "400000000\n",
            "inactive_file 10000000\n",
            "total_inactive_file",
        ),
        Some(390_000_000)
    );
    // Separate snapshot race: inactive_file > current_bytes does not underflow to zero.
    assert_eq!(
        parse_cgroup_working_set("100\n", "inactive_file 200\n", "inactive_file"),
        Some(100)
    );
}

#[test]
fn parses_proc_cgroup_and_mountinfo_ignoring_tmpfs() {
    let cgroup_v2 = "0::/system.slice/workerd.service\n";
    assert_eq!(
        parse_proc_cgroup_v2(cgroup_v2),
        Some("/system.slice/workerd.service")
    );
    assert_eq!(parse_proc_cgroup_v1_memory(cgroup_v2), None);

    let mountinfo_v2 = "\
28 22 0:25 /docker/abc /other rw - cgroup2 cgroup2 rw,nsdelegate\n\
29 22 0:25 / /sys/fs/cgroup rw,nosuid,nodev,noexec,relatime shared:4 - cgroup2 cgroup2 rw,nsdelegate\n";
    let mount = PathBuf::from("/sys/fs/cgroup");
    assert_eq!(
        parse_mountinfo_v2(mountinfo_v2, "/"),
        [(mount.clone(), mount.clone())]
    );
    assert_eq!(
        parse_mountinfo_v2(mountinfo_v2, "/system.slice/a.service"),
        [(mount.clone(), mount.join("system.slice/a.service"))]
    );
    assert!(parse_mountinfo_v1_memory(mountinfo_v2, "/").is_empty());

    // cgroup v1 mounts a tmpfs at /sys/fs/cgroup; only the cgroup memory mount matches.
    let cgroup_v1 = "\
12:cpu,cpuacct:/kubepods/pod1/ctr1\n\
8:memory:/kubepods/pod1/ctr1\n\
0::/kubepods/pod1/ctr1\n";
    assert_eq!(
        parse_proc_cgroup_v1_memory(cgroup_v1),
        Some("/kubepods/pod1/ctr1")
    );
    let mountinfo_v1 = "\
30 22 0:26 / /sys/fs/cgroup ro,nosuid,nodev,noexec - tmpfs tmpfs ro,mode=755\n\
31 30 0:27 / /sys/fs/cgroup/cpu,cpuacct rw - cgroup cgroup rw,cpu,cpuacct\n\
32 30 0:28 / /sys/fs/cgroup/memory rw - cgroup cgroup rw,memory\n";
    assert!(parse_mountinfo_v2(mountinfo_v1, "/").is_empty());
    assert_eq!(
        parse_mountinfo_v1_memory(mountinfo_v1, "/"),
        [(mount.join("memory"), mount.join("memory"))]
    );

    assert_eq!(
        unescape_mountinfo("/sys/fs/cgroup/my\\040scope"),
        "/sys/fs/cgroup/my scope"
    );
    assert_eq!(
        join_cgroup_path(&mount, "/kubepods/pod1", "/kubepods/pod1/ctr2"),
        Some(mount.join("ctr2"))
    );
}

fn test_dir() -> PathBuf {
    std::env::temp_dir().join(format!(
        "workerd-mem-test-{}-{}",
        std::process::id(),
        u64::from_ne_bytes(crate::random_bytes())
    ))
}

#[test]
fn skips_unrelated_v2_mount_first() {
    let mountinfo = "\
29 22 0:25 /pod1 /other rw - cgroup2 cgroup2 rw\n\
30 22 0:25 /pod10 /pod rw - cgroup2 cgroup2 rw\n";
    assert_eq!(
        parse_mountinfo_v2(mountinfo, "/pod10/ctr"),
        [(PathBuf::from("/pod"), PathBuf::from("/pod/ctr"))]
    );
}

#[test]
fn checks_v2_parent_and_deduplicates_leaf_mounted_first() {
    let dir = test_dir();
    let leaf = dir.join("leaf");
    let pod = dir.join("pod");
    for path in [&leaf, &pod.join("ctr")] {
        std::fs::create_dir_all(path).unwrap();
        std::fs::write(path.join("memory.max"), "100").unwrap();
        std::fs::write(path.join("memory.current"), "10").unwrap();
    }
    std::fs::write(pod.join("memory.max"), "100").unwrap();
    std::fs::write(pod.join("memory.current"), "95").unwrap();
    let mountinfo = format!(
        "29 22 0:25 /pod/ctr {} rw - cgroup2 cgroup2 rw\n\
         30 22 0:25 /pod {} rw - cgroup2 cgroup2 rw\n",
        leaf.display(),
        pod.display()
    );
    let budgets = resolve_cgroup_budgets("0::/pod/ctr\n", &mountinfo);
    assert_eq!(budgets.len(), 2);
    assert_eq!(budgets[0].source, BudgetSource::CgroupV2(leaf));
    let (budget, _) = pressure(&budgets, None).unwrap();
    assert_eq!(budget.source, BudgetSource::CgroupV2(pod));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn checks_v2_ancestors_even_when_the_container_is_below_its_limit() {
    let dir = test_dir();
    let v2_root = dir.join("v2");
    let pod = v2_root.join("kubepods").join("pod1");
    let ctr = pod.join("ctr1");
    std::fs::create_dir_all(&ctr).unwrap();

    // Parent pod caps at 512 MiB; container leaf has no memory.current (controller not
    // delegated to leaf) and still resolves the parent's limit and working set.
    std::fs::write(v2_root.join("memory.max"), format!("{}\n", 2048 * MIB)).unwrap();
    std::fs::write(v2_root.join("memory.current"), format!("{}\n", 600 * MIB)).unwrap();
    std::fs::write(pod.join("memory.max"), format!("{}\n", 512 * MIB)).unwrap();
    std::fs::write(pod.join("memory.current"), format!("{}\n", 450 * MIB)).unwrap();
    std::fs::write(
        pod.join("memory.stat"),
        format!("inactive_file {}\n", 50 * MIB),
    )
    .unwrap();

    let mountinfo = format!(
        "29 22 0:25 / {} rw - cgroup2 cgroup2 rw\n",
        v2_root.display()
    );
    let cgroup = "0::/kubepods/pod1/ctr1\n";
    let budgets = resolve_cgroup_budgets(cgroup, &mountinfo);
    let budget = &budgets[0];
    assert_eq!(budget.bytes, 512 * MIB);
    assert_eq!(budget.source, BudgetSource::CgroupV2(pod.clone()));
    assert_eq!(sample(budget), Some(400 * MIB));
    assert!(pressure(&budgets, None).is_none());

    std::fs::write(ctr.join("memory.max"), (256 * MIB).to_string()).unwrap();
    std::fs::write(ctr.join("memory.current"), (100 * MIB).to_string()).unwrap();
    std::fs::write(pod.join("memory.current"), (530 * MIB).to_string()).unwrap();
    let budgets = resolve_cgroup_budgets(cgroup, &mountinfo);
    let (budget, used) = pressure(&budgets, None).unwrap();
    assert_eq!(budget.source, BudgetSource::CgroupV2(pod));
    assert_eq!(used, 480 * MIB);
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn reads_v1_ancestor_and_hierarchical_limits() {
    let dir = test_dir();
    let v1_root = dir.join("v1mem");
    let v1_pod = v1_root.join("kubepods");
    let v1_ctr = v1_pod.join("ctr1");
    std::fs::create_dir_all(&v1_ctr).unwrap();
    std::fs::write(
        v1_pod.join("memory.limit_in_bytes"),
        format!("{}\n", 300 * MIB),
    )
    .unwrap();
    std::fs::write(
        v1_pod.join("memory.usage_in_bytes"),
        format!("{}\n", 260 * MIB),
    )
    .unwrap();
    std::fs::write(
        v1_pod.join("memory.stat"),
        format!("total_inactive_file {}\n", 10 * MIB),
    )
    .unwrap();
    std::fs::write(
        v1_ctr.join("memory.limit_in_bytes"),
        "9223372036854771712\n",
    )
    .unwrap();
    std::fs::write(
        v1_ctr.join("memory.usage_in_bytes"),
        format!("{}\n", 120 * MIB),
    )
    .unwrap();
    std::fs::write(
        v1_ctr.join("memory.stat"),
        format!(
            "hierarchical_memory_limit {}\ntotal_inactive_file {}\n",
            300 * MIB,
            20 * MIB
        ),
    )
    .unwrap();
    let mountinfo_v1 = format!(
        "30 22 0:26 / {} ro - tmpfs tmpfs ro\n\
         31 30 0:28 /kubepods/ctr1 {} rw - cgroup cgroup rw,memory\n\
         32 30 0:28 / {} rw - cgroup cgroup rw,memory\n",
        dir.display(),
        v1_ctr.display(),
        v1_root.display()
    );
    let cgroup_v1 = "0::/\n8:memory:/kubepods/ctr1\n";
    let budgets = resolve_cgroup_budgets(cgroup_v1, &mountinfo_v1);
    assert_eq!(budgets.len(), 1);
    let v1_budget = &budgets[0];
    assert_eq!(v1_budget.bytes, 300 * MIB);
    assert_eq!(v1_budget.source, BudgetSource::CgroupV1(v1_pod));
    assert_eq!(sample(v1_budget), Some(250 * MIB));

    // When hierarchical_memory_limit is lower than any visible ancestor (bind-mounted
    // cgroup namespace), the leaf hierarchical limit wins.
    std::fs::write(
        v1_ctr.join("memory.stat"),
        format!(
            "hierarchical_memory_limit {}\ntotal_inactive_file {}\n",
            256 * MIB,
            20 * MIB
        ),
    )
    .unwrap();
    let v1_hier = resolve_cgroup_budgets(cgroup_v1, &mountinfo_v1)
        .into_iter()
        .min_by_key(|budget| budget.bytes)
        .unwrap();
    assert_eq!(v1_hier.bytes, 256 * MIB);
    assert_eq!(v1_hier.source, BudgetSource::CgroupV1(v1_ctr));
    assert_eq!(sample(&v1_hier), Some(100 * MIB));

    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn warns_at_ninety_percent_at_most_once_per_minute() {
    assert!(!should_warn(89, 100, None));
    assert!(!should_warn(90, 101, None));
    assert!(should_warn(90, 100, None));
    assert!(!should_warn(100, 100, Some(Duration::from_secs(59))));
    assert!(should_warn(95, 100, Some(Duration::from_secs(60))));
}
