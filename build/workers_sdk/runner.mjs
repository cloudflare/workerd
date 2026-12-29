// Bazel action and test driver for @workers_sdk (install, build, test, and suite --check).
// Runs under @rules_nodejs via js_run_binary / wd_js_test with automatic scratch cleanup.
import { execFileSync, spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import { Writable } from "node:stream";
import { pipeline } from "node:stream/promises";
import zlib from "node:zlib";

const SUITES = {
  miniflare: {
    dir: "packages/miniflare",
    config: "vitest.config.mts",
    // Skip the two external-URL tests (example.com, Pyodide bundle) and the sourcemap check that
    // assumes SOURCEMAPS!=false on the embedded asset worker bundle.
    args: [
      "run",
      "-t",
      "^((?!(HTTPS fetches using browser CA certificates|python modules|omits Sentry from the embedded asset service Workers)).)*$",
    ],
    // Remote-bindings tests bundle templates from packages/remote-bindings by relative path.
    extraWs: ["packages/remote-bindings"],
  },
  wrangler: {
    dir: "packages/wrangler",
    config: "vitest.config.mts",
    args: ["run", "--reporter=default", "-t", "^((?!(ConfigController)).)*$"],
  },
  "wrangler-nodejs-e2e": {
    dir: "packages/wrangler",
    config: "e2e/vitest.config.mts",
    // Skip the two live DoH DNS tests (testDns, testDnsCaa) so tests need no network egress.
    args: ["run", "-c", "e2e/vitest.config.mts", "-t", "^((?!(testDns)).)*$"],
    listFilter: ["unenv-preset"],
  },
  "vite-plugin": {
    dir: "packages/vite-plugin-cloudflare",
    config: "vitest.config.ts",
    args: ["run"],
  },
  "vitest-plugin": {
    dir: "fixtures/vitest-plugin-examples",
    config: "vitest.config.ts",
    args: ["run"],
  },
};

const PS_SCRIPT = `\
const fs = require("node:fs");
const i = process.argv.indexOf("--ppid");
const ppid = i !== -1 ? process.argv[i + 1] : "";
if (!ppid) process.exit(1);
let found = false;
for (const entry of fs.readdirSync("/proc")) {
  if (!/^\\d+$/.test(entry)) continue;
  try {
    const stat = fs.readFileSync("/proc/" + entry + "/stat", "utf8");
    const rest = stat.slice(stat.lastIndexOf(") ") + 2).split(" ");
    if (rest[1] === ppid) {
      console.log(entry);
      found = true;
    }
  } catch {}
}
process.exit(found ? 0 : 1);
`;

function resolveOutput(p) {
  return path.resolve(process.env.JS_BINARY__EXECROOT || process.cwd(), p);
}

function resolveInput(p) {
  if (!p) return "";
  if (path.isAbsolute(p) && fs.existsSync(p)) return p;
  for (const base of [
    process.cwd(),
    process.env.JS_BINARY__EXECROOT,
    process.env.JS_BINARY__RUNFILES,
    process.env.TEST_SRCDIR,
  ]) {
    if (!base) continue;
    const candidate = path.resolve(base, p);
    if (fs.existsSync(candidate)) return candidate;
  }
  return path.resolve(p);
}

function resolveRealNode() {
  // aspect_rules_js's node_bin/node wrapper requires JS_BINARY__NODE_BINARY in env, which breaks
  // child processes spawned with a minimal env (e.g. miniflare's NODE_EXTRA_CA_CERTS test).
  const nodeBin = process.env.JS_BINARY__NODE_BINARY;
  if (nodeBin) {
    for (const base of [
      process.env.JS_BINARY__EXECROOT,
      process.env.JS_BINARY__RUNFILES
        ? path.resolve(process.env.JS_BINARY__RUNFILES, "..")
        : null,
    ]) {
      if (!base) continue;
      const candidate = path.resolve(base, nodeBin);
      if (fs.existsSync(candidate)) return fs.realpathSync(candidate);
    }
  }
  return fs.realpathSync(process.execPath);
}

function makeScratchDir(preferShm) {
  let parent = process.env.TEST_TMPDIR || os.tmpdir();
  if (preferShm && fs.existsSync("/dev/shm")) {
    try {
      const st = fs.statfsSync("/dev/shm");
      const shmFree = st.bavail * st.bsize;
      let cgAvail = Infinity;
      if (
        fs.existsSync("/sys/fs/cgroup/memory.max") &&
        fs.existsSync("/sys/fs/cgroup/memory.current")
      ) {
        const maxStr = fs.readFileSync("/sys/fs/cgroup/memory.max", "utf8").trim();
        if (maxStr !== "max") {
          const cur = Number(fs.readFileSync("/sys/fs/cgroup/memory.current", "utf8").trim());
          const statText = fs.readFileSync("/sys/fs/cgroup/memory.stat", "utf8");
          const inactMatch = /^inactive_file (\d+)/m.exec(statText);
          const inact = inactMatch ? Number(inactMatch[1]) : 0;
          cgAvail = Number(maxStr) - (cur - inact);
        }
      }
      if (shmFree > 2 * 1024 ** 3 && cgAvail > 3 * 1024 ** 3) {
        parent = "/dev/shm";
      }
    } catch {}
  }
  return fs.mkdtempSync(path.join(parent, "workers-sdk-"));
}

function copyWritable(src, dst) {
  execFileSync("cp", ["-RL", `${src}/.`, dst], { stdio: "inherit" });
  execFileSync("chmod", ["-R", "u+w", dst], { stdio: "inherit" });
}

async function tarPackZst(cwd, extraArgs, outPath) {
  const child = spawn("tar", [...extraArgs, "-cf", "-", "."], {
    cwd,
    stdio: ["ignore", "pipe", "inherit"],
  });
  const exitP = new Promise((res, rej) => {
    child.on("error", rej);
    child.on("close", (code, signal) =>
      code === 0 ? res() : rej(new Error(`tar pack failed (code=${code}, signal=${signal})`))
    );
  });
  const zst = zlib.createZstdCompress({
    params: { [zlib.constants.ZSTD_c_compressionLevel]: 3 },
  });
  await Promise.all([pipeline(child.stdout, zst, fs.createWriteStream(outPath)), exitP]);
}

async function tarUnpackZst(inPath, dstDir) {
  const child = spawn("tar", ["-x", "-C", dstDir], {
    stdio: ["pipe", "inherit", "inherit"],
  });
  const ac = new AbortController();
  const exitP = new Promise((res, rej) => {
    const fail = (err) => {
      rej(err);
      ac.abort(err);
    };
    child.on("error", fail);
    child.on("close", (code, signal) =>
      code === 0 ? res() : fail(new Error(`tar unpack failed (code=${code}, signal=${signal})`))
    );
  });

  // tar exits 0 as soon as it reads the two 512-byte end-of-archive zero blocks, without waiting
  // for EOF on stdin (or draining trailing zero padding). Feeding child.stdin through a Writable
  // that ignores post-close/EPIPE writes lets zstdDecompress finish verifying the archive frame
  // instead of tripping pipeline() with ERR_STREAM_PREMATURE_CLOSE.
  let stdinErr = null;
  let stdinClosed = false;
  child.stdin.on("error", (err) => {
    stdinClosed = true;
    if (err.code !== "EPIPE" && err.code !== "ERR_STREAM_DESTROYED") stdinErr = err;
  });
  child.stdin.on("close", () => {
    stdinClosed = true;
  });

  const toTar = new Writable({
    write(chunk, enc, cb) {
      if (stdinClosed) return cb(stdinErr);
      if (child.stdin.write(chunk, enc) || stdinClosed) return cb(stdinErr);
      const done = () => {
        child.stdin.off("drain", done);
        child.stdin.off("close", done);
        cb(stdinErr);
      };
      child.stdin.once("drain", done);
      child.stdin.once("close", done);
    },
    final(cb) {
      if (stdinClosed) return cb(stdinErr);
      const done = () => {
        child.stdin.off("finish", done);
        child.stdin.off("close", done);
        cb(stdinErr);
      };
      child.stdin.once("finish", done);
      child.stdin.once("close", done);
      child.stdin.end();
    },
    destroy(err, cb) {
      child.stdin.destroy();
      cb(err);
    },
  });

  try {
    await Promise.all([
      pipeline(fs.createReadStream(inPath), zlib.createZstdDecompress(), toTar, {
        signal: ac.signal,
      }),
      exitP,
    ]);
  } finally {
    child.stdin.destroy();
    await exitP.catch(() => {});
  }
}

function publishedWorkerdBins(pnpmDir) {
  const bins = [];
  if (!fs.existsSync(pnpmDir)) return bins;
  for (const entry of fs.readdirSync(pnpmDir)) {
    if (!entry.startsWith("@cloudflare+workerd-")) continue;
    const binDir = path.join(pnpmDir, entry, "node_modules", "@cloudflare");
    if (!fs.existsSync(binDir)) continue;
    for (const pkg of fs.readdirSync(binDir)) {
      const bin = path.join(binDir, pkg, "bin", "workerd");
      if (fs.existsSync(bin)) bins.push(bin);
    }
  }
  return bins;
}

// Build/lint/release tools and unused optional peer adapters never imported by the five test suites.
const SKIP_TEST_DEPS = new Set([
  "turbo",
  "oxlint",
  "oxfmt",
  "tsrs",
  "tsdown",
  "@tsrs/linux-x64-gnu",
  "@changesets/cli",
  "@changesets/changelog-github",
  "@changesets/parse",
  "@manypkg/cli",
  "@cloudflare/oxlint-config",
  "eslint-plugin-turbo",
  "@vue/compiler-sfc",
  "@microsoft/api-extractor",
  "@hey-api/openapi-ts",
  "@sentry/cli",
  "prisma",
  "@prisma/client",
  "@prisma/studio-core",
  "@prisma/dev",
  "@electric-sql/pglite",
]);

function stripFiles(dir, predicate) {
  if (!fs.existsSync(dir)) return;
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    if (entry.isSymbolicLink()) continue;
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      stripFiles(full, predicate);
    } else if (predicate(entry.name, full)) {
      fs.rmSync(full, { force: true });
    }
  }
}

// Removes build-only dependencies, unused published workerd binaries, source maps, docs, and
// non-ambient .d.ts files before per-suite tree-shaking packs each suite's dependency tarball.
function stripCommonBloat(w) {
  for (const rel of [
    "tools/node_modules",
    "packages/local-explorer-ui/node_modules",
    "packages/vite-plugin-cloudflare/playground",
  ]) {
    fs.rmSync(path.join(w, rel), { recursive: true, force: true });
  }

  // Truncate published workerd binaries (tests symlink them to the workerd binary under test;
  // keeping an empty file preserves require.resolve).
  const pnpmDir = path.join(w, "node_modules", ".pnpm");
  for (const bin of publishedWorkerdBins(pnpmDir)) {
    fs.truncateSync(bin, 0);
  }
  for (const entry of fs.readdirSync(pnpmDir, { withFileTypes: true })) {
    if (!entry.isDirectory() || entry.name === "node_modules") continue;
    const keepDts = entry.name.startsWith("@types+") || entry.name.startsWith("typescript@");
    stripFiles(
      path.join(pnpmDir, entry.name),
      (name) =>
        name.endsWith(".map") ||
        name.endsWith(".md") ||
        (!keepDts &&
          (name.endsWith(".d.ts") || name.endsWith(".d.mts") || name.endsWith(".d.cts")))
    );
  }
}

function runtimeDepNames(pkgDir) {
  const pkgJson = path.join(pkgDir, "package.json");
  if (!fs.existsSync(pkgJson)) return null;
  const pkg = JSON.parse(fs.readFileSync(pkgJson, "utf8"));
  // Private bundled packages (e.g. workers-shared) declare no `dependencies` and put all imports
  // in `devDependencies`; only filter to runtime deps when the package separates them.
  if (!pkg.dependencies || Object.keys(pkg.dependencies).length === 0) return null;
  return new Set([
    ...Object.keys(pkg.dependencies),
    ...Object.keys(pkg.optionalDependencies || {}),
    ...Object.keys(pkg.peerDependencies || {}),
  ]);
}

// Computes the exact workspace packages and .pnpm store entries reachable from `suite.dir`
// (following only runtime dependencies of transitive workspace packages) and packs a compressed
// suite-scoped dependency tarball via `tar --exclude-from`, leaving `w` untouched.
async function packSuiteDepsZst(w, suiteName, suite, outPath, tmp) {
  const pnpmDir = path.join(w, "node_modules", ".pnpm");
  const pnpmPrefix = pnpmDir + path.sep;
  const wsRoots = new Map();
  for (const parent of ["packages", "fixtures"]) {
    const base = path.join(w, parent);
    if (!fs.existsSync(base)) continue;
    for (const pkg of fs.readdirSync(base)) {
      wsRoots.set(path.join(base, pkg), `${parent}/${pkg}`);
    }
  }

  const reachableWs = new Set();
  const reachablePnpm = new Set();
  const wsQueue = [suite.dir, ...(suite.extraWs || [])];
  const pnpmQueue = [];

  const classifyLink = (linkPath, pkgName) => {
    const resolved = path.resolve(path.dirname(linkPath), fs.readlinkSync(linkPath));
    if (resolved.startsWith(pnpmPrefix)) {
      // Never pull the published @cloudflare/vitest-plugin (which brings published wrangler and
      // miniflare copies); vitest-plugin tests resolve the workspace package instead.
      if (pkgName === "@cloudflare/vitest-plugin") return;
      const pkg = resolved.slice(pnpmPrefix.length).split(path.sep)[0];
      if (pkg && pkg !== "node_modules" && !reachablePnpm.has(pkg)) pnpmQueue.push(pkg);
      return;
    }
    for (const [absRoot, relRoot] of wsRoots) {
      if (resolved === absRoot || resolved.startsWith(absRoot + path.sep)) {
        if (!reachableWs.has(relRoot)) wsQueue.push(relRoot);
        return;
      }
    }
  };

  const scanNodeModules = (nmDir, allowedNames = null) => {
    if (!fs.existsSync(nmDir)) return;
    for (const entry of fs.readdirSync(nmDir, { withFileTypes: true })) {
      if (entry.name === ".pnpm" || entry.name === ".bin") continue;
      const full = path.join(nmDir, entry.name);
      if (entry.isSymbolicLink()) {
        if (SKIP_TEST_DEPS.has(entry.name)) continue;
        if (allowedNames && !allowedNames.has(entry.name)) continue;
        classifyLink(full, entry.name);
      } else if (entry.isDirectory() && entry.name.startsWith("@")) {
        for (const sub of fs.readdirSync(full, { withFileTypes: true })) {
          if (!sub.isSymbolicLink()) continue;
          const pkgName = `${entry.name}/${sub.name}`;
          if (SKIP_TEST_DEPS.has(pkgName)) continue;
          if (allowedNames && !allowedNames.has(pkgName)) continue;
          classifyLink(path.join(full, sub.name), pkgName);
        }
      }
    }
  };

  const walkNestedNodeModules = (dir, runtimeOnly) => {
    const allowed = runtimeOnly ? runtimeDepNames(dir) : null;
    for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
      const full = path.join(dir, entry.name);
      if (entry.name === "node_modules") {
        scanNodeModules(full, allowed);
      } else if (entry.isDirectory() && !entry.isSymbolicLink()) {
        walkNestedNodeModules(full, runtimeOnly);
      }
    }
  };

  // Root node_modules holds shared test runners (vitest, esbuild, tree-kill, typescript).
  scanNodeModules(path.join(w, "node_modules"));

  while (wsQueue.length || pnpmQueue.length) {
    while (wsQueue.length) {
      const rel = wsQueue.pop();
      if (reachableWs.has(rel)) continue;
      reachableWs.add(rel);
      const abs = path.join(w, rel);
      // Keep devDependencies only for the suite under test; transitive workspace packages only need
      // their runtime dependencies.
      if (fs.existsSync(abs)) walkNestedNodeModules(abs, rel !== suite.dir);
    }
    while (pnpmQueue.length) {
      const pkg = pnpmQueue.pop();
      if (reachablePnpm.has(pkg)) continue;
      reachablePnpm.add(pkg);
      scanNodeModules(path.join(pnpmDir, pkg, "node_modules"));
    }
  }

  const excludes = [];
  for (const relRoot of wsRoots.values()) {
    if (!reachableWs.has(relRoot)) excludes.push(`./${relRoot}`);
  }
  for (const entry of fs.readdirSync(pnpmDir)) {
    if (entry === "node_modules" || entry === "lock.yaml") continue;
    if (!reachablePnpm.has(entry)) excludes.push(`./node_modules/.pnpm/${entry}`);
  }

  const excludeFile = path.join(tmp, `exclude-${suiteName}`);
  fs.writeFileSync(excludeFile, excludes.join("\n") + "\n");
  await tarPackZst(
    w,
    ["--no-wildcards", "--anchored", `--exclude-from=${excludeFile}`],
    outPath
  );
  const sizeMb = Math.round(fs.statSync(outPath).size / 1024 / 1024);
  console.log(
    `${suiteName}-deps.tar.zst: ${sizeMb} MB (${reachableWs.size} workspace pkgs, ${reachablePnpm.size} .pnpm pkgs)`
  );
}

function linkWorkersTypes(workspace, typesDir) {
  const dst = path.join(workspace, ".types");
  if (typesDir) {
    copyWritable(typesDir, dst);
    fs.writeFileSync(
      path.join(dst, "package.json"),
      JSON.stringify({ name: "@cloudflare/workers-types" })
    );
  }
  const replaceLink = (linkPath) => {
    fs.rmSync(linkPath, { recursive: true, force: true });
    fs.symlinkSync(path.relative(path.dirname(linkPath), dst), linkPath);
  };
  const rootScope = path.join(workspace, "node_modules", "@cloudflare");
  fs.mkdirSync(rootScope, { recursive: true });
  replaceLink(path.join(rootScope, "workers-types"));
  const linkInDir = (dir) => {
    for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
      if (entry.isSymbolicLink() || !entry.isDirectory()) continue;
      const full = path.join(dir, entry.name);
      if (entry.name === "node_modules") {
        const target = path.join(full, "@cloudflare", "workers-types");
        if (fs.existsSync(target) || fs.lstatSync(target, { throwIfNoEntry: false })) {
          replaceLink(target);
        }
      } else {
        linkInDir(full);
      }
    }
  };
  for (const parent of ["packages", "fixtures"]) {
    const base = path.join(workspace, parent);
    if (fs.existsSync(base)) linkInDir(base);
  }
}

function parseFlags(argv) {
  const flags = { files: [], outs: [] };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--file") {
      flags.files.push(argv[++i]);
    } else if (a === "--out") {
      flags.outs.push(argv[++i]);
    } else if (a.startsWith("--")) {
      flags[a.slice(2)] = argv[++i];
    }
  }
  return flags;
}

function runChild(cmd, args, opts) {
  return new Promise((resolve, reject) => {
    const child = spawn(cmd, args, opts);
    const onSignal = (sig) => {
      try {
        child.kill(sig);
      } catch {}
    };
    process.on("SIGTERM", onSignal);
    process.on("SIGINT", onSignal);
    child.on("error", (err) => {
      process.off("SIGTERM", onSignal);
      process.off("SIGINT", onSignal);
      reject(err);
    });
    child.on("close", (code, signal) => {
      process.off("SIGTERM", onSignal);
      process.off("SIGINT", onSignal);
      resolve(code ?? (signal ? 128 : 1));
    });
  });
}

// Serves the package tarballs that npm_tarballs.bzl downloaded to pnpm, in place of npm's registry.
// With a frozen lockfile, pnpm requests nothing else.
async function serveNpmRegistry(packagesList) {
  const root = path.join(path.dirname(packagesList), "registry");
  const tarballs = new Set(fs.readFileSync(packagesList, "utf8").split("\n").filter(Boolean));
  const server = http.createServer((req, res) => {
    const tarball = decodeURIComponent(req.url.slice(1));
    if (!tarballs.has(tarball)) {
      console.error(`npm registry: not found: ${req.method} ${req.url}`);
      res.writeHead(404).end();
      return;
    }
    const file = path.join(root, tarball);
    res.writeHead(200, { "content-length": fs.statSync(file).size });
    pipeline(fs.createReadStream(file), res).catch((err) => {
      console.error(`npm registry: ${req.url}: ${err}`);
    });
  });
  await new Promise((resolve, reject) => {
    server.on("error", reject);
    server.listen(0, "127.0.0.1", resolve);
  });
  return server;
}

const mode = process.argv[2];
const flags = parseFlags(process.argv.slice(3));
const realNode = resolveRealNode();
const startMs = Date.now();
const tmp = makeScratchDir(mode === "test");

try {
  const w = path.join(tmp, "w");
  const binDir = path.join(tmp, "bin");
  const home = path.join(tmp, "home");
  const cache = path.join(tmp, "cache");
  fs.mkdirSync(w, { recursive: true });
  fs.mkdirSync(binDir, { recursive: true });
  fs.mkdirSync(home, { recursive: true });
  fs.mkdirSync(cache, { recursive: true });
  fs.symlinkSync(realNode, path.join(binDir, "node"));

  const pathDirs = [binDir];
  if (flags.pnpm) {
    fs.symlinkSync(resolveInput(flags.pnpm), path.join(binDir, "pnpm"));
  }
  if (process.env.WORKERS_SDK_GIT) {
    pathDirs.push(path.dirname(resolveInput(process.env.WORKERS_SDK_GIT)));
  }
  if (process.env.WORKERS_SDK_NEEDS_PS === "1") {
    fs.writeFileSync(path.join(binDir, "ps"), `#!/usr/bin/env node\n${PS_SCRIPT}`, {
      mode: 0o755,
    });
  }

  const baseEnv = {
    ...process.env,
    PATH: [...pathDirs, process.env.PATH || ""].join(path.delimiter),
    HOME: home,
    XDG_CACHE_HOME: cache,
    CI: "true",
    SOURCEMAPS: "false",
    TURBO_TELEMETRY_DISABLED: "1",
    PLAYWRIGHT_SKIP_BROWSER_DOWNLOAD: "1",
    VITE_CONFIG_NATIVE_IGNORE_WARNING: "true",
    pnpm_config_verify_deps_before_run: "false",
    pnpm_config_manage_package_manager_versions: "false",
  };
  delete baseEnv.JS_BINARY__NODE_BINARY;
  delete baseEnv.PWD;

  if (mode === "install") {
    const srcDir = path.dirname(resolveInput(flags["pkg-json"]));
    copyWritable(srcDir, w);
    // Skip the install script of kerberos, which downloads from GitHub: it's an optional peer that no
    // test uses.
    const workspaceYaml = path.join(w, "pnpm-workspace.yaml");
    const settings = fs.readFileSync(workspaceYaml, "utf8");
    const patched = settings.replace(/^  kerberos: true$/m, "  kerberos: false");
    if (patched === settings) throw new Error("pnpm-workspace.yaml no longer allows kerberos's build");
    fs.writeFileSync(workspaceYaml, patched);
    const registry = await serveNpmRegistry(resolveInput(flags["npm-packages"]));
    const installStatus = await runChild(
      "pnpm",
      [
        "install",
        "--frozen-lockfile",
        "--store-dir",
        path.join(tmp, "store"),
        "--filter",
        ".",
        "--filter",
        "miniflare...",
        "--filter",
        "wrangler...",
        "--filter",
        "@cloudflare/vite-plugin...",
        "--filter",
        "{fixtures/vitest-plugin-examples/**}...",
        "--filter",
        "@cloudflare/remote-bindings",
      ],
      {
        cwd: w,
        env: {
          ...baseEnv,
          pnpm_config_registry: `http://127.0.0.1:${registry.address().port}/`,
          // The registry has only packages, no publish dates.
          pnpm_config_minimum_release_age: "0",
        },
        stdio: "inherit",
      }
    );
    registry.close();
    if (installStatus !== 0) throw new Error(`pnpm install failed (status ${installStatus})`);
    const outByName = new Map(
      flags.outs.map((spec) => {
        const eq = spec.indexOf("=");
        return [spec.slice(0, eq), resolveOutput(spec.slice(eq + 1))];
      })
    );
    // Pack full build-time node_modules first, then strip build-only bloat and pack per-suite
    // test dependency tarballs in parallel.
    const installOut = outByName.get("install");
    await tarPackZst(w, [], installOut);
    console.log(
      `install.tar.zst: ${Math.round(fs.statSync(installOut).size / 1024 / 1024)} MB`
    );
    stripCommonBloat(w);
    await Promise.all(
      [...outByName.entries()]
        .filter(([name]) => name !== "install")
        .map(([suiteName, outPath]) => {
          const suite = SUITES[suiteName];
          if (!suite) throw new Error(`unknown suite ${suiteName}`);
          return packSuiteDepsZst(w, suiteName, suite, outPath, tmp);
        })
    );
    console.log(`install took ${Math.round((Date.now() - startMs) / 1000)}s`);
  } else if (mode === "build") {
    const srcDir = path.dirname(resolveInput(flags["pkg-json"]));
    const out = resolveOutput(flags.outs[0]);
    await tarUnpackZst(resolveInput(flags.install), w);
    copyWritable(srcDir, w);
    linkWorkersTypes(w, resolveInput(flags.types));
    execFileSync(
      "pnpm",
      [
        "turbo",
        "build",
        "--filter=miniflare",
        "--filter=wrangler",
        "--filter=@cloudflare/vite-plugin",
        "--filter=./fixtures/vitest-plugin-examples",
      ],
      { cwd: w, env: baseEnv, stdio: "inherit" }
    );
    for (const rel of [".turbo", "packages/vite-plugin-cloudflare/playground"]) {
      fs.rmSync(path.join(w, rel), { recursive: true, force: true });
    }
    for (const parent of ["packages", "fixtures"]) {
      const base = path.join(w, parent);
      if (!fs.existsSync(base)) continue;
      for (const pkg of fs.readdirSync(base)) {
        const pkgDir = path.join(base, pkg);
        fs.rmSync(path.join(pkgDir, ".turbo"), { recursive: true, force: true });
        fs.rmSync(path.join(pkgDir, "CHANGELOG.md"), { force: true });
      }
    }
    // Exclude node_modules so this tiny layer only carries workspace sources, dist/, and .types.
    await tarPackZst(w, ["--exclude=node_modules"], out);
    const sizeMb = Math.round(fs.statSync(out).size / 1024 / 1024);
    console.log(`build took ${Math.round((Date.now() - startMs) / 1000)}s (build.tar.zst: ${sizeMb} MB)`);
  } else if (mode === "test") {
    const suite = SUITES[flags.suite];
    if (!suite) throw new Error(`unknown suite ${flags.suite}`);
    await tarUnpackZst(resolveInput(flags.deps), w);
    await tarUnpackZst(resolveInput(flags.build), w);
    linkWorkersTypes(w);
    const workerdPath = resolveInput(flags.workerd);
    // Point every published @cloudflare/workerd-* binary placeholder at the workerd binary under
    // test so even tests that spawn Node with a scrubbed env (dropping MINIFLARE_WORKERD_PATH) run
    // the freshly built binary.
    for (const bin of publishedWorkerdBins(path.join(w, "node_modules", ".pnpm"))) {
      fs.rmSync(bin, { force: true });
      fs.symlinkSync(workerdPath, bin);
    }

    const pkgDir = path.join(w, suite.dir);
    const vitest = fs.existsSync(path.join(pkgDir, "node_modules/vitest/vitest.mjs"))
      ? path.join(pkgDir, "node_modules/vitest/vitest.mjs")
      : path.join(w, "node_modules/vitest/vitest.mjs");
    const env = {
      ...baseEnv,
      MINIFLARE_WORKERD_PATH: workerdPath,
      PATH: [
        path.join(pkgDir, "node_modules/.bin"),
        path.join(w, "node_modules/.bin"),
        baseEnv.PATH,
      ].join(path.delimiter),
    };

    if (flags.check) {
      const outJson = path.join(tmp, "files.json");
      execFileSync(
        realNode,
        [
          vitest,
          "list",
          "--filesOnly",
          `--json=${outJson}`,
          "-c",
          suite.config,
          ...(suite.listFilter || []),
        ],
        { cwd: pkgDir, env, stdio: "inherit" }
      );
      const listed = JSON.parse(fs.readFileSync(outJson, "utf8")).map((t) =>
        path.relative(pkgDir, t.file)
      );
      const tests = fs
        .readFileSync(resolveInput(flags.check), "utf8")
        .split("\n")
        .filter(Boolean);
      const runs = (t, f) => (t.endsWith("/") ? f.startsWith(t) : f === t);
      const untested = [...new Set(listed.filter((f) => !tests.some((t) => runs(t, f))))];
      const empty = tests.filter((t) => !listed.some((f) => runs(t, f)));
      if (untested.length) console.log("Files with no test:\n  " + untested.join("\n  "));
      if (empty.length) console.log("Tests matching no file:\n  " + empty.join("\n  "));
      console.log(`${listed.length} files, ${tests.length} tests`);
      process.exitCode = untested.length || empty.length ? 1 : 0;
    } else {
      if (process.env.TEST_TOTAL_SHARDS) {
        if (process.env.TEST_SHARD_STATUS_FILE) {
          fs.writeFileSync(process.env.TEST_SHARD_STATUS_FILE, "");
        }
        const cfgPath = path.join(pkgDir, suite.config);
        const ext = path.extname(cfgPath);
        const origPath = `${cfgPath.slice(0, -ext.length)}.bazel${ext}`;
        fs.renameSync(cfgPath, origPath);
        const localRunner = path.join(pkgDir, "bazel-shard-runner.mjs");
        fs.copyFileSync(resolveInput(process.env.WORKERS_SDK_SHARD_RUNNER), localRunner);
        fs.writeFileSync(
          cfgPath,
          `import c from "./${path.basename(origPath)}";\nexport default { ...c, test: { ...c.test, runner: ${JSON.stringify(localRunner)} } };\n`
        );
      }
      const setupSec = ((Date.now() - startMs) / 1000).toFixed(1);
      const shardNote = process.env.TEST_SHARD_INDEX
        ? `shard ${Number(process.env.TEST_SHARD_INDEX) + 1}/${process.env.TEST_TOTAL_SHARDS} `
        : "";
      console.log(`Set up in ${setupSec}s; ${shardNote}in ${tmp}`);
      process.exitCode = await runChild(realNode, [vitest, ...suite.args, ...flags.files], {
        cwd: pkgDir,
        env,
        stdio: "inherit",
      });
    }
  } else {
    throw new Error(`unknown mode ${mode}`);
  }
} finally {
  try {
    execFileSync("rm", ["-rf", tmp]);
  } catch {
    try {
      fs.rmSync(tmp, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
    } catch {}
  }
}
