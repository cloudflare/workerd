"""Bazel-managed minimal LLVM toolchain (clang-cl, lld-link, llvm-lib) for Windows.

Splits the toolchain into two repositories:
  - windows_llvm_archive: downloads hermetic-llvm's minimal Windows x64 MSVC archive
    (~46 MiB .tar.zst containing a single multicall bin/llvm.exe binary, tool symlinks,
    and Clang's built-in headers) and prunes it to the required binaries and Clang
    resource directory.
  - windows_llvm_toolchain: a thin host-configured repository that locates the host
    Visual Studio / Windows SDK headers and libraries via rules_cc's MSVC discovery
    and binds them to the downloaded LLVM binaries using rules_cc's Windows
    cc_toolchain_config. On non-Windows hosts this repository is a no-op and never
    fetches the Windows LLVM archive.
"""

load(
    "@rules_cc//cc/private/toolchain:lib_cc_configure.bzl",
    "escape_string",
    "split_escaped",
)
load(
    "@rules_cc//cc/private/toolchain:windows_cc_configure.bzl",
    "find_vc_path",
    "setup_vc_env_vars",
)

_WINDOWS_KEEP_BIN = {
    "clang-cl.exe": True,
    "lld-link.exe": True,
    "llvm-lib.exe": True,
    "llvm.exe": True,
}

def _windows_llvm_archive_impl(rctx):
    major = rctx.attr.llvm_version.split(".")[0]
    rctx.download_and_extract(
        url = rctx.attr.urls,
        sha256 = rctx.attr.sha256,
    )

    # Keep only bin/ (multicall llvm.exe + clang-cl/lld-link/llvm-lib symlinks) and
    # lib/clang/<major>/ (built-in headers and share/).
    for entry in rctx.path(".").readdir():
        if entry.basename not in ("bin", "lib"):
            rctx.delete(entry)

    bin_dir = rctx.path("bin")
    if not bin_dir.exists:
        fail("Expected bin/ directory in Windows LLVM archive")
    for entry in bin_dir.readdir():
        if entry.basename not in _WINDOWS_KEEP_BIN:
            rctx.delete(entry)
    for name in _WINDOWS_KEEP_BIN:
        if not bin_dir.get_child(name).exists:
            fail("Expected bin/" + name + " in Windows LLVM archive")

    lib_dir = rctx.path("lib")
    if not lib_dir.exists:
        fail("Expected lib/ directory in Windows LLVM archive")
    for entry in lib_dir.readdir():
        if entry.basename != "clang":
            rctx.delete(entry)

    clang_dir = lib_dir.get_child("clang", major)
    if not clang_dir.get_child("include").exists:
        fail("Expected lib/clang/" + major + "/include in Windows LLVM archive")

    rctx.file(
        "BUILD.bazel",
        """package(default_visibility = ["//visibility:public"])

exports_files([
    "bin/clang-cl.exe",
    "bin/lld-link.exe",
    "bin/llvm-lib.exe",
    "bin/llvm.exe",
    "lib/clang/{major}/include",
])

filegroup(
    name = "compiler_files",
    srcs = [
        "bin/clang-cl.exe",
        "bin/llvm.exe",
    ] + glob(
        [
            "lib/clang/{major}/include/**",
            "lib/clang/{major}/share/**",
        ],
        allow_empty = True,
    ),
)

filegroup(
    name = "linker_files",
    srcs = [
        "bin/lld-link.exe",
        "bin/llvm.exe",
    ] + glob(
        ["lib/clang/{major}/lib/windows/**"],
        allow_empty = True,
    ),
)

filegroup(
    name = "ar_files",
    srcs = [
        "bin/llvm-lib.exe",
        "bin/llvm.exe",
    ],
)

filegroup(
    name = "all_files",
    srcs = [
        ":ar_files",
        ":compiler_files",
        ":linker_files",
    ],
)
""".format(major = major),
    )

    # Not reproducible, so Bazel keeps the repository directly under external/ instead of behind
    # a per-fetch UUID in the repo contents cache: windows_llvm_toolchain embeds the repository's
    # path in tool_paths, INCLUDE, LIB, and cxx_builtin_include_directories, which must stay
    # deterministic across builds for remote cache hits.
    return rctx.repo_metadata(reproducible = False)

windows_llvm_archive = repository_rule(
    implementation = _windows_llvm_archive_impl,
    attrs = {
        "llvm_version": attr.string(mandatory = True),
        "sha256": attr.string(mandatory = True),
        "urls": attr.string_list(mandatory = True),
    },
)

def _lookup_env_var(env, name, default = None):
    for key, value in env.items():
        if key.lower() == name.lower():
            return value
    return default

def _get_copts_env(rctx, name):
    val = _lookup_env_var(rctx.os.environ, name, "")
    if not val:
        return []
    return [escape_string(opt) for opt in split_escaped(val, ":")]

def _windows_llvm_toolchain_impl(rctx):
    if not rctx.os.name.startswith("windows"):
        rctx.file("BUILD.bazel", "# Unused on non-Windows hosts.\n")
        return rctx.repo_metadata(reproducible = False)

    vc_path = find_vc_path(rctx)
    if not vc_path:
        fail(
            "Visual C++ build tools not found. " +
            "Install Visual Studio Build Tools or set BAZEL_VC.",
        )

    vc_env = setup_vc_env_vars(rctx, vc_path, escape = False)
    tmp_dir = _lookup_env_var(rctx.os.environ, "TMP") or _lookup_env_var(rctx.os.environ, "TEMP") or "C:\\Windows\\Temp"
    tmp_dir = tmp_dir.replace("/", "\\").rstrip("\\")

    llvm_root_path = rctx.path(rctx.attr.llvm_repo).dirname
    llvm_root = str(llvm_root_path)
    if llvm_root.startswith("\\\\?\\") or llvm_root.startswith("//?/"):
        llvm_root = llvm_root[4:]
    llvm_root_fwd = llvm_root.replace("\\", "/")
    llvm_root_win = llvm_root.replace("/", "\\")

    major = rctx.attr.llvm_version.split(".")[0]
    clang_cl_path = llvm_root_fwd + "/bin/clang-cl.exe"
    lld_link_path = llvm_root_fwd + "/bin/lld-link.exe"
    llvm_lib_path = llvm_root_fwd + "/bin/llvm-lib.exe"
    clang_include_path = llvm_root_win + "\\lib\\clang\\" + major + "\\include"

    include_dirs = [p for p in vc_env["INCLUDE"].split(";") if p] + [clang_include_path]
    env_include = vc_env["INCLUDE"] + ";" + clang_include_path
    env_lib = vc_env["LIB"]
    if llvm_root_path.get_child("lib", "clang", major, "lib", "windows").exists:
        env_lib = env_lib + ";" + llvm_root_win + "\\lib\\clang\\" + major + "\\lib\\windows"
    env_path = vc_env["PATH"]

    rctx.file("wrapper/bin/msvc_nop.bat", "@exit /b 0\r\n", executable = True)

    if _lookup_env_var(rctx.os.environ, "BAZEL_IGNORE_SYSTEM_HEADERS_VERSIONS", "0") == "1":
        builtin_paths_content = "Ignored via BAZEL_IGNORE_SYSTEM_HEADERS_VERSIONS=1\n"
    else:
        builtin_paths_content = "\n".join(include_dirs) + "\n"
    rctx.file("builtin_include_directory_paths_clangcl", builtin_paths_content)

    llvm_repo_prefix = str(rctx.attr.llvm_repo).rsplit(":", 1)[0]
    win32_winnt = _lookup_env_var(rctx.os.environ, "BAZEL_WIN32_WINNT", "/D_WIN32_WINNT=0x0601")

    rctx.file(
        "BUILD.bazel",
        """load("@rules_cc//cc/private/toolchain:windows_cc_toolchain_config.bzl", "cc_toolchain_config")
load("@rules_cc//cc/toolchains:cc_toolchain.bzl", "cc_toolchain")

package(default_visibility = ["//visibility:public"])

filegroup(
    name = "empty",
    srcs = [],
)

filegroup(
    name = "clangcl_compiler_files",
    srcs = [
        ":builtin_include_directory_paths_clangcl",
        "{llvm_repo_prefix}:compiler_files",
    ],
)

filegroup(
    name = "clangcl_all_files",
    srcs = [
        ":builtin_include_directory_paths_clangcl",
        "{llvm_repo_prefix}:all_files",
    ],
)

cc_toolchain(
    name = "cc-compiler-x64_windows-clang-cl",
    all_files = ":clangcl_all_files",
    ar_files = "{llvm_repo_prefix}:ar_files",
    as_files = ":clangcl_compiler_files",
    compiler_files = ":clangcl_compiler_files",
    dwp_files = ":empty",
    linker_files = "{llvm_repo_prefix}:linker_files",
    objcopy_files = ":empty",
    strip_files = ":empty",
    supports_param_files = 1,
    toolchain_config = ":clang_cl_x64",
    toolchain_identifier = "clang_cl_x64",
)

cc_toolchain_config(
    name = "clang_cl_x64",
    abi_libc_version = "local",
    abi_version = "local",
    all_compile_flags = {all_compile_flags},
    archiver_flags = ["/MACHINE:X64"],
    compiler = "clang-cl",
    conly_flags = {conly_flags},
    cpu = "x64_windows",
    cxx_builtin_include_directories = {cxx_builtin_include_directories},
    cxx_flags = {cxx_flags},
    dbg_mode_debug_flag = "/DEBUG",
    default_link_flags = ["/MACHINE:X64"],
    fastbuild_mode_debug_flag = "/DEBUG",
    host_system_name = "local",
    link_flags = {link_flags},
    msvc_cl_path = {clang_cl_path},
    msvc_env_include = {env_include},
    msvc_env_lib = {env_lib},
    msvc_env_path = {env_path},
    msvc_env_tmp = {tmp_dir},
    msvc_lib_path = {llvm_lib_path},
    msvc_link_path = {lld_link_path},
    msvc_ml_path = {clang_cl_path},
    supports_parse_showincludes = True,
    target_libc = "ucrt",
    target_system_name = "local",
    tool_paths = {{
        "ar": {llvm_lib_path},
        "cpp": {clang_cl_path},
        "gcc": {clang_cl_path},
        "gcov": "wrapper/bin/msvc_nop.bat",
        "ld": {lld_link_path},
        "ml": {clang_cl_path},
        "nm": "wrapper/bin/msvc_nop.bat",
        "objcopy": "wrapper/bin/msvc_nop.bat",
        "objdump": "wrapper/bin/msvc_nop.bat",
        "strip": "wrapper/bin/msvc_nop.bat",
    }},
    toolchain_identifier = "clang_cl_x64",
    win32_winnt_flag = {win32_winnt},
)

toolchain(
    name = "cc-toolchain-x64_windows-clang-cl",
    exec_compatible_with = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
        "@rules_cc//cc/private/toolchain:clang-cl",
    ],
    target_compatible_with = [
        "@platforms//cpu:x86_64",
        "@platforms//os:windows",
    ],
    toolchain = ":cc-compiler-x64_windows-clang-cl",
    toolchain_type = "@bazel_tools//tools/cpp:toolchain_type",
)
""".format(
            llvm_repo_prefix = llvm_repo_prefix,
            all_compile_flags = repr(_get_copts_env(rctx, "BAZEL_COPTS")),
            conly_flags = repr(_get_copts_env(rctx, "BAZEL_CONLYOPTS")),
            cxx_flags = repr(_get_copts_env(rctx, "BAZEL_CXXOPTS")),
            link_flags = repr(_get_copts_env(rctx, "BAZEL_LINKOPTS")),
            cxx_builtin_include_directories = repr([escape_string(d) for d in include_dirs]),
            clang_cl_path = repr(escape_string(clang_cl_path)),
            lld_link_path = repr(escape_string(lld_link_path)),
            llvm_lib_path = repr(escape_string(llvm_lib_path)),
            env_include = repr(escape_string(env_include)),
            env_lib = repr(escape_string(env_lib)),
            env_path = repr(escape_string(env_path)),
            tmp_dir = repr(escape_string(tmp_dir)),
            win32_winnt = repr(escape_string(win32_winnt)),
        ),
    )
    return rctx.repo_metadata(reproducible = False)

windows_llvm_toolchain = repository_rule(
    implementation = _windows_llvm_toolchain_impl,
    attrs = {
        "llvm_repo": attr.label(mandatory = True),
        "llvm_version": attr.string(mandatory = True),
    },
    configure = True,
    local = True,
    environ = [
        "BAZEL_CONLYOPTS",
        "BAZEL_COPTS",
        "BAZEL_CXXOPTS",
        "BAZEL_IGNORE_SYSTEM_HEADERS_VERSIONS",
        "BAZEL_LINKOPTS",
        "BAZEL_VC",
        "BAZEL_VC_FULL_VERSION",
        "BAZEL_VS",
        "BAZEL_WIN32_WINNT",
        "BAZEL_WINSDK_FULL_VERSION",
        "CC_CONFIGURE_DEBUG",
        "PROGRAMFILES",
        "PROGRAMFILES(X86)",
        "SYSTEMROOT",
        "TEMP",
        "TMP",
        "VS90COMNTOOLS",
        "VS100COMNTOOLS",
        "VS110COMNTOOLS",
        "VS120COMNTOOLS",
        "VS140COMNTOOLS",
        "VS150COMNTOOLS",
        "VS160COMNTOOLS",
    ],
)
