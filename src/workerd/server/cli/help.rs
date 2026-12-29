//! The help pages, written by hand, one per command. `workerd -h` is the page people and agents
//! read first: it should be enough to run, test, compile and cluster an application without
//! another call. Each command's page lists every one of its options, except that test and bench
//! refer to serve for the groups in [`SHARED`].
//!
//! Style: minimal. Sentence-case headings, lowercase `<placeholders>`, at most 80 columns. Option
//! and command descriptions start at column 37, short labels' at column 17, and fit one line.
//! `args-test.rs` checks the width, that no row wraps, that each page lists
//! its command's options, and that `workerd -h` names every visible command.
//!
//! A block whose first line is indented starts on the line of its opening quote: `\` at the end
//! of a line also skips the next line's leading spaces.

macro_rules! config_arg {
    () => {
        "A config is a project directory, cloudflare.config.json, wrangler.json,\n\
         wrangler.jsonc or a .capnp file. See workerd -h.\n"
    };
}

macro_rules! run_options {
    () => {
        "  -i, --inspector-addr <addr>        Accept DevTools connections
  -w, --watch                        Reload when files change
      --experimental                 Allow experimental features
      --verbose                      Log to stderr
      --data-dir <dir>               Keep state in dir, not in .cloudflare/state
  -d, --directory-path <name>=<dir>  Point disk service name at dir
  -e, --external-addr <name>=<addr>  Point external service name at addr
  -h, --help                         Print this help
"
    };
}

macro_rules! socket_options {
    () => {
        "  -s, --socket-addr <name>=<addr>    Serve on addr, as in -s http=*:8080
  -S, --socket-fd <name>=<fd>        Serve on an inherited fd (systemd)
      --env-file <path>              Read variables from a .env file
      --multithreaded[=on|off|auto]  Choose whether to use worker threads
"
    };
}

macro_rules! proxy_options {
    () => {
        "Outbound fetch():
  HTTP_PROXY and HTTPS_PROXY take http://host[:port] without credentials.
  HTTPS uses CONNECT. The proxy resolves names and must block non-public IPs.
  NO_PROXY lists domains or IPs with optional ports, CIDR ranges, or *.
  Use *.example.com for subdomains only. Separate entries with commas.
  These apply only to the default internet service.
"
    };
}

macro_rules! cluster_options {
    () => {
        "\
Worker threads:
  --multithreaded and --multithreaded=on enable multithreaded serving
  (scaling down to one loop on <2 CPUs or <512 MiB memory) and reject
  --inspector-addr, Python snapshot saving, and incompatible node services.
  --multithreaded=off always serves single-threaded.
  With --multithreaded=auto (the default), an experimental cluster with
  at least 2 CPUs and 512 MiB memory uses one worker thread per CPU (and
  per 256 MiB of cgroup memory), up to 64. Other configs serve
  single-threaded.
  Auto falls back to one thread on Windows, under ThreadSanitizer, with
  --inspector-addr, --watch, tracing, or Python snapshot saving, or for
  incompatible node services. Use --verbose for details.
  An incompatible deployment fails on its own. Dynamic local-inspector
  Workers (workerLoader), cross-thread ctx.restore(), and workerd:unsafe's
  abortAllDurableObjects(), deleteAllDurableObjects(), and
  evictAllDurableObjects() are not detected at startup; pass
  --multithreaded=off if an application needs them.

Cluster (experimental):
      --cluster-addr <addr>          Cluster address, joining if config has none
      --cluster-advertise <addr>     Address peers reach this instance at
  s3:// buckets read AWS_ENDPOINT_URL_S3, then AWS_ENDPOINT_URL, and
  AWS_REGION. Credentials come from AWS_ACCESS_KEY_ID, AWS_SECRET_ACCESS_KEY,
  AWS_SESSION_TOKEN and AWS_CREDENTIALS_FILE, or the credentials endpoint of
  EKS Pod Identity or ECS. Requests to a configured endpoint default to path
  style. AWS_VIRTUAL_HOSTED_STYLE_REQUEST=true selects virtual-hosted style
  (<bucket>.<host>), as some S3-compatible stores require; false always
  selects path style;
  gs:// buckets read GOOGLE_APPLICATION_CREDENTIALS;
  az:// buckets read AZURE_STORAGE_ACCOUNT, AZURE_STORAGE_KEY and
  AZURE_STORAGE_SERVICE_ENDPOINT, else AKS Workload Identity's
  AZURE_CLIENT_ID, AZURE_TENANT_ID and AZURE_FEDERATED_TOKEN_FILE.
  WORKERD_CLUSTER_KEY, or the file that WORKERD_CLUSTER_KEY_FILE names,
  overrides the config's cluster key, WORKERD_CLUSTER_BUCKET its bucket.
  On SIGTERM, after any shutdown delay, an instance hands its objects to
  its peers and exits within WORKERD_CLUSTER_STOP_TIMEOUT_MS, or else
  stopTimeoutMs (8 s by default). GET /ready on the cluster address
  answers OK once serving, until SIGTERM.
"
    };
}

macro_rules! memory_options {
    () => {
        "\
Memory:
  Worker.limits.memoryMb and workerLoader.limits.memoryMb set a per-isolate
  limit of up to 3584 MiB. At 0 (the default), V8 can terminate the entire
  process if it runs out of memory. WORKERD_ISOLATE_MEMORY_MB sets the
  default only for Workers and loader bindings without a limits block.
  On Linux, serve warns at 90% of a finite cgroup limit (working set).
"
    };
}

macro_rules! stopping {
    () => {
        "\
Stopping:
  On SIGTERM the server drains: it stops accepting connections, lets
  the open ones finish, and exits. WORKERD_SHUTDOWN_DELAY_MS, or else
  shutdownDelayMs in the config, keeps it serving that many
  milliseconds first, for load balancers that go on sending connections
  for a while; a second SIGTERM drains at once. The supervisor's grace
  period must cover the delay and the drain, in a cluster the delay
  plus stopTimeoutMs. A cluster instance's GET /ready answers 503 from
  the first SIGTERM on. SIGTERM also closes DevTools sessions, which
  resumes a Worker paused in the debugger.
"
    };
}

macro_rules! cluster_setup {
    () => {
        "\
Cluster setup:
  Start each instance with the same key and bucket. Join a project to
  the cluster with --cluster-addr. --data-dir holds its Durable Objects
  and those of the bucket's deployments.

    $ export WORKERD_CLUSTER_KEY=<secret>      # openssl rand -hex 32
    $ export WORKERD_CLUSTER_BUCKET=s3://bucket/prefix
    $ workerd serve --experimental \\
        --cluster-addr 10.0.0.1:7000 --data-dir /var/lib/workerd

  key is at least 32 bytes, the same everywhere. --cluster-addr is where
  this instance listens for peers, on a private network; behind NAT,
  --cluster-advertise is where they reach it. A .capnp config sets
  these in cluster = (...) instead.

  To serve more Workers on every instance, publish them to the bucket,
  then restart the instances:

    $ workerd deploy --experimental . --bucket s3://bucket/prefix
"
    };
}

macro_rules! tool_options {
    () => {
        "\
Tools:
      --control-fd <fd>              Write each socket's port to fd (JSON)
      --debug-port <addr>            Full-access debug RPC, for Miniflare
"
    };
}

macro_rules! trace_options {
    () => {
        "\
Tracing:
      --async-trace <path>           Write async activity to path (JSONL)
      --async-trace-stacks <n>       Keep n (1-64) stack frames; slow
      --async-trace-promises         Also trace promises; slow
      --perfetto-trace <path>=<cats> Write a Perfetto trace, in Perfetto builds
"
    };
}

macro_rules! python_options {
    () => {
        "\
Python:
  --pyodide-bundle-disk-cache-dir <dir> caches downloads;
  --python-snapshot-dir <dir>, --python-save-snapshot,
  --python-save-baseline-snapshot and --python-load-snapshot <path>
  manage snapshots. Saving snapshots cannot be used with --multithreaded
  unless --loops=1.
"
    };
}

macro_rules! project_options {
    () => {
        "\
Projects:
  In order: .cloudflare/output, cloudflare.config.json, wrangler.json,
  wrangler.jsonc. Name a file to override discovery. For cloudflare.config.ts,
  run cf build first. Restart after a build; --watch doesn't follow it.
  esbuild bundles worker.entrypoint or Wrangler's main unless Wrangler's
  no_bundle is set. With assets, main may be omitted to serve files only.
  Only bundle trusted projects. workerd can run the project's own esbuild.
  State: .cloudflare/state/workerd/v1/ or --data-dir.
  Declare secrets with { type: \"secret\" } in worker.env (cloudflare.config.json)
  or env (build output), or with secrets.required (Wrangler). Each reads
  the matching environment variable. Missing secrets stop serve, warn in
  test, bench and repl, and are skipped in compile. --env-file adds variables to
  workerd's environment (nonempty variables win); for wrangler.json without
  secrets, non-WORKERD_* keys also bind over vars (with secrets, only over
  existing vars).
  With --experimental:
  - kv_namespaces and d1_databases each run in one Durable Object. In a
    cluster, a KV read can be up to its cacheTtl (60 s) stale.
  - r2_buckets store each object in the store; give a cluster's bucket a
    lifecycle rule that aborts incomplete multipart uploads (on Azure,
    one that deletes old upload records under <prefix>/uploads/).
  - caches store entries on disk; without --experimental they throw.
  - secrets_store_secrets read <NAME> from the environment at startup
    (upper-cased, non-alphanumerics as _, e.g. api-key -> API_KEY) and
    never write values to disk; Workers can only call get().
  - ratelimits count in memory per instance (per worker thread under
    --multithreaded, so limits are approximate) and reset on restart.
  - secrets_store_secrets and ratelimits use JS RPC and need
    compatibility_date >= 2024-04-03 (or the rpc flag); secrets before
    2024-03-26 also need fetcher_no_get_put_delete.
"
    };
}

macro_rules! capnp_options {
    () => {
        "\
Cap'n Proto configs:
  <config> can also be a .capnp file, workerd's native format; <const>,
  where a command takes one, names the config constant in it.
  -b, --binary                       <config> is an encoded config; - is stdin
  -I, --import-path <dir>            Search dir for imports that start /
"
    };
}

macro_rules! shared_note {
    () => {
        "Tracing, Python and Cap'n Proto options: as for serve.\n"
    };
}

/// The option groups that test and bench refer to serve for.
#[cfg(test)]
pub const SHARED: &str = concat!(trace_options!(), python_options!(), capnp_options!());
#[cfg(test)]
pub const SHARED_NOTE: &str = shared_note!();

pub const MAIN: &str = "\
workerd runs Cloudflare Workers on your own machines: JavaScript,
TypeScript, Wasm and Python, on one machine or many.
Durable Objects, Dynamic Workers, KV, Queues, D1, R2, Workflows, Cron
Triggers, static assets, Cache API, Secrets Store and rate limits are
built in.

Usage:
  workerd serve [config]             Serve the Worker (default: .)
  workerd test <config> [filter]     Run its test handlers
  workerd bench <config> [filter]    Run its bench handlers
  workerd compile <config> > app     Build a self-contained binary
  workerd repl [config]              Evaluate JavaScript (experimental)
  workerd <command> -h               Its options, as in workerd serve -h

Quick start:
  index.js       export default { fetch: () => new Response(\"hello\") };
  cloudflare.config.json
    { \"worker\": { \"name\": \"hello\", \"entrypoint\": \"index.js\",
                  \"compatibilityDate\": \"2026-11-01\" } }

  $ workerd serve --watch            # http://localhost:8787

Cluster (experimental):
  Machines that share an object store bucket serve as one: each Durable
  Object runs on one machine, and any machine routes to it. The cluster
  key and the bucket grant full control and peer traffic is unencrypted,
  so keep peers on a private network. Setup: workerd serve --help.

Config:
  A project directory uses .cloudflare/output/v1/workers/default, then
  cloudflare.config.json, wrangler.json or wrangler.jsonc, in that order.
  Name a file to override discovery. Wrangler fields:
    $schema, name, main, compatibility_date, compatibility_flags, vars,
    secrets, durable_objects, exports, migrations, worker_loaders, no_bundle
    with --experimental: kv_namespaces, r2_buckets, triggers, queues,
    workflows, d1_databases, secrets_store_secrets, ratelimits, assets
  Deploy-only fields are ignored with a warning. Other unknown fields
  are errors. Caches work on disk with --experimental.
  esbuild (WORKERD_ESBUILD, node_modules or PATH) bundles
  worker.entrypoint or Wrangler's main unless Wrangler sets no_bundle.
  Only bundle trusted projects. workerd can run the project's own esbuild.
  State: .cloudflare/state/workerd/v1/ or --data-dir. A .capnp config
  also works. Details: workerd serve -h.

Options:
  -s, --socket-addr <name>=<addr>    Serve on addr, as in -s http=*:8080
  -i, --inspector-addr <addr>        Accept DevTools connections
  -w, --watch                        Reload when files change
      --experimental                 Allow experimental features
      --verbose                      Log to stderr
  -h, --help                         Print this help
  -V, --version                      Print the compat date and V8 version

workerd is not a hardened sandbox; run untrusted code in a VM.

Docs:
  workerd        https://github.com/cloudflare/workerd
  Workers APIs   https://developers.cloudflare.com/workers/runtime-apis/
  Bugs           https://github.com/cloudflare/workerd/issues
";

pub const SERVE: &str = concat!(
    "\
workerd serve: serve the Workers in [config] (default: current directory).

Usage:
  workerd serve [options] [config] [const]

",
    config_arg!(),
    "\nOptions:\n",
    socket_options!(),
    run_options!(),
    "\n",
    proxy_options!(),
    "\n",
    cluster_options!(),
    "\n",
    tool_options!(),
    "\n",
    trace_options!(),
    "\n",
    python_options!(),
    "\n",
    project_options!(),
    "\n",
    capnp_options!(),
    "\n",
    memory_options!(),
    "\n",
    stopping!(),
    "\n",
    cluster_setup!(),
);

pub const TEST: &str = concat!(
    "\
workerd test: run the test handlers of the Workers in <config>.

Usage:
  workerd test [options] <config> [filter]

A test is an exported handler with a test method. It passes unless it
throws. Export several under different names for several tests:

  export default {
    async test(ctrl, env, ctx) {
      if (1 + 1 != 2) throw new Error(\"math is broken\");
    },
  };

",
    config_arg!(),
    "\
[filter] selects tests by glob; each part defaults to *:
  <service>[:<entrypoint>]           For example api, or api:test*
  <const>:<service>:<entrypoint>     For a .capnp config

Options:
      --compat-date <date>           Set every Worker's compat date
      --predictable                  Fix random data and timestamps
      --no-verbose                   Don't log uncaught exceptions
      --all-autogates                Enable every autogate
      --gc-stress                    GC at each awaitIo; very slow
  -s, --socket-addr <name>=<addr>    Serve on addr, as in -s http=*:8080
",
    run_options!(),
    "\n",
    shared_note!(),
);

pub const BENCH: &str = concat!(
    "\
workerd bench: run the bench handlers of the Workers in <config>.

Usage:
  workerd bench [options] <config> [filter]

A bench handler registers cases, each timed after it returns:

  export default {
    bench(b, env, ctx) {
      const enc = new TextEncoder();
      b.run(\"encode\", () => b.blackBox(enc.encode(\"hi\")));
      b.run(\"fetch\", () => env.SVC.fetch(\"http://x/\"), { minTime: \"2s\" });
    },
  };

Each Worker's cold start is timed too, as the cases startup:isolate,
startup:script, startup:worker and startup:total. Results go to stdout as
a table.

",
    config_arg!(),
    "\
[filter] is test's filter, optionally followed by /<case>, a glob over
case names: <service>[:<entrypoint>][/<case>].

Options:
      --compat-date <date>           Date/latest for all; else newest if unset
      --format text|json             A table, or JSON with raw samples
      --output <path>                Write results to path
      --quick                        Check benchmarks run; don't measure
      --no-startup                   Don't time cold starts
      --trace                        Also run tail workers
      --no-verbose                   Don't log uncaught exceptions
      --all-autogates                Enable every autogate
",
    run_options!(),
    "\n",
    shared_note!(),
);

pub const COMPILE: &str = concat!(
    "\
workerd compile: build a self-contained binary from <config>.

Usage:
  workerd compile [options] <config> [const] > app

Writes to stdout a copy of this workerd with <config> and all its code
and data inside. The binary needs no other files:

  $ workerd compile . > app && chmod +x app && ./app --experimental

It takes serve's options (./app --help). Use --experimental for a compiled
project's cache service. The binary reads declared secrets at startup and
binds null for missing values.

",
    config_arg!(),
    "
Options:
      --config-only                  Write only the encoded config (serve -b)
  -b, --binary                       <config> is an encoded config; - is stdin
  -I, --import-path <dir>            Search dir for imports that start /
      --verbose                      Log to stderr
  -h, --help                         Print this help
",
);

pub const DEPLOY: &str = "\
workerd deploy: publish a Worker to a cluster's bucket (experimental).

Usage:
  workerd deploy --experimental [project] --bucket <url>

Uploads [project] to the cluster's bucket as a named deployment and makes
that version current in the bucket's catalog. Every instance of the
cluster serves it beside its own config from its next start, so
restart the instances. Publishing an earlier version rolls back. Prints
the deployment version and catalog revision.

[project], . by default, is a project directory or its JSON config,
bundled as for serve. Its Worker becomes
a service named after the deployment. Its Durable Objects are stored in
each instance's disk service `do-storage`, keyed by deployment name and
class, so deploying under another name starts with empty objects.

Options:
      --bucket <url>                 s3://, gs:// or az://bucket[/prefix]
      --name <name>                  Deployment name; default: the config's
      --endpoint <url>               s3:// endpoint; same defaults as serve
      --region <region>              s3:// region; AWS_REGION, or us-east-1
      --experimental                 Required
      --verbose                      Log to stderr
  -h, --help                         Print this help
  Credentials and bucket environment variables are read as for serve
  (including AWS_VIRTUAL_HOSTED_STYLE_REQUEST).

Cap'n Proto configs:
  [project] can be a .capnp config that holds only services, with --name;
  <const> names its constant.
  -b, --binary                       [project] is an encoded config; - is stdin
  -I, --import-path <dir>            Search dir for imports that start /
";

pub const REPL: &str = "\
workerd repl: evaluate JavaScript in a Worker (experimental).

Usage:
  workerd repl --experimental [options] [config] [const]

On a terminal, or with -i, reads an input at a time and prints its
result. Otherwise stdin is one script, run once stdin ends. Its result
isn't printed, and a timer it doesn't await may never fire.
The workerd global loads configs, as serve does, and calls their
services and sockets; type .help in the REPL for more. [config], a
project or config file as for serve, is loaded
into the global s first; the script doesn't run if it fails to load.
[const] names the constant of a .capnp config.

The exit status is 1 if an input or the script failed: it threw, the
promise it awaited rejected, it timed out, it is no command, or it was
left unfinished. It is 1 too if a timer callback threw, a waitUntil()
task rejected, or a rejection went unhandled.

On a terminal, the lines typed are saved in ~/.workerd_repl_history;
WORKERD_REPL_HISTORY names another file, or, set to the empty string,
turns saving off.

This is a tool for developing workerd, and may change or go away in
any release.

Options:
      --compat-date <date>           The REPL's compat date; default: today
      --compat-flag <flag>           Enable a compat flag; repeat for more
      --autogate <name>              Enable an autogate; repeat for more
      --v8-flag <flag>               Pass a flag to V8; repeat for more
      --input-timeout <seconds>      Stop awaiting an input after this long
  -i, --interactive                  Read stdin an input at a time
      --experimental                 Required
      --verbose                      Log to stderr
  -h, --help                         Print this help
  nodejs_compat is on unless a --compat-flag turns it or
  nodejs_compat_v2 on or off, and so is
  unhandled_rejection_after_microtask_checkpoint unless one turns it on
  or off. Autogates are named in kebab-case, as in
  --autogate=ts-web-streams. Every config the REPL loads runs with these
  autogates and V8 flags, not its own autogates and v8Flags.
  --input-timeout stops awaiting as Ctrl+C does, and the input fails;
  JavaScript that runs without awaiting, such as a loop, runs on.
";

pub const COMPILED: &str = concat!(
    "\
This is a workerd binary with an application compiled in, by workerd
compile. Run it to serve the application.

Usage:
  app [options]

Options:
",
    socket_options!(),
    run_options!(),
    "  -V, --version                      Print the compat date and V8 version\n\n",
    proxy_options!(),
    "\n",
    cluster_options!(),
    "\n",
    tool_options!(),
    "\n",
    trace_options!(),
    "\n",
    python_options!(),
    "\n",
    memory_options!(),
    "\n",
    stopping!(),
);

pub const FUZZILLI: &str = concat!(
    "\
workerd fuzzilli: run the REPRL loop for the Fuzzilli fuzzer.

Usage:
  workerd fuzzilli [options] <config>

",
    config_arg!(),
    "\nOptions:\n",
    run_options!(),
    "\n",
    trace_options!(),
    "\n",
    python_options!(),
    "\n",
    capnp_options!(),
);
