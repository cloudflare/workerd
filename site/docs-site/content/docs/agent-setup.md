# Agent setup

These instructions are for a coding agent. They install workerd on this
machine and run a first application.

Run each command yourself. Ask the user only where a step tells you to.

1. Check the machine
2. Install workerd and esbuild
3. Run a hello-world Worker
4. Run a Durable Object with storage
5. Run the user's project, if there is one
6. Tell the user what you did

---

## Check the machine

1. **Operating system.** Run `uname -sm`. On Windows, check the processor
   architecture. The `workerd` npm package supplies binaries for Linux
   x86-64, Linux ARM64, macOS, and Windows x86-64. On any other platform,
   stop. Tell the user that the npm package has no binary for it.
2. **Working directory.** Run the examples in a new, empty directory.
   Return to the user's project afterward.
3. **Port 8787.** workerd listens on `localhost:8787`. Make sure that no
   other process, for example `wrangler dev`, listens on this port. If the
   port is in use, add `-s http=localhost:8788`, or another free port, to
   each `workerd serve` command below. Use the same port in each `curl`
   command.

---

## Install workerd and esbuild

```sh
npm install -g workerd esbuild
workerd --version
```

Check that `workerd serve -h` lists `cloudflare.config.json`. If it doesn't,
report the installed version and skip the JSON hello example. Use the
[older CLI instructions](configuration.md#wrangler) for the counter.

---

## Run a hello-world Worker

Save the [hello example](../examples/hello) in `hello/`. Its `fetch` handler
returns a text response.

<!-- workerd-example: hello -->

Start workerd as a background process. It runs until you stop it.

```sh
workerd serve ./hello
```

Send a request to it:

```sh
curl http://localhost:8787/
```

The response is `Hello from workerd!`. Stop workerd to free the port.

---

## Run a Durable Object with storage

A Durable Object is a single-threaded actor with its own SQLite database. On
one machine, workerd keeps the database across restarts, in
`.cloudflare/state/workerd/v1` beside the configuration.

Save the [counter example](../examples/counter) in `counter/`. The Worker gives each
URL path its own counter. It reaches the class through `ctx.exports.Counter`,
so it needs no binding.

<!-- workerd-example: counter -->

Start workerd in the background. Then send the same request two times:

```sh
workerd serve ./counter
curl localhost:8787/alice
curl localhost:8787/alice
```

The responses have `"count":1` and `"count":2`. Stop workerd and start it
again. The next request returns `"count":3` because the state survived
the restart. Stop workerd before running the user's project.

The `exports` map in the configuration declares each Durable Object class.
`"storage": "sqlite"` gives the class a SQLite database. `ctx.exports`
needs a compatibility date of `2025-11-17` or later.

---

## Run the user's project

If the user has no project, skip this section.

workerd is not a hardened sandbox. Do not run untrusted code outside a
virtual machine or another secure sandbox.

Check the [configuration](configuration.md) before starting workerd:

- To run source, use `workerd serve cloudflare.config.json` in the project
  directory. This selects the source even when a build exists. Only bundle
  trusted projects. workerd can run the project's own esbuild, and imports
  can read files outside the project.
- For `cloudflare.config.ts`, use Node.js to run the project's build command,
  then run `workerd serve` from the directory containing `.cloudflare/output/`.
  Build output takes precedence over source files. Restart after each build.
- For Wrangler, name the file explicitly if a build or `cloudflare.config.json`
  also exists. Otherwise, run `workerd serve`.
  Check `workerd -h` for supported keys and add `--experimental` if needed.
  Unless `no_bundle` is true, workerd needs esbuild for `main`.
- For `config.capnp`, run `workerd serve config.capnp`.
- For `wrangler.toml`, ask before converting it to `wrangler.jsonc`.

Report unsupported fields or services. Ask before changing a configuration.

workerd does not read `.dev.vars` or `.env` automatically; pass
`--env-file <path>` to load variables from a file. Declared secrets
(`{ "type": "secret" }` in `worker.env` or `env` in build output, or
`secrets.required` in Wrangler) read the matching environment
variable at startup and stop `serve` if unset. To rebuild and restart
workerd on a change, add `--watch`. Add `.cloudflare/state/` to `.gitignore`.

workerd does not migrate stored state. After a configuration change, an
error that looks unrelated can come from old state in
`.cloudflare/state/workerd/v1`. Tell the user that a delete removes local
data, and delete the directory only if they agree.

If workerd refuses to start because `.wrangler/state/workerd` exists, that
directory holds an older workerd's state. Run the move command in the error,
or pass `--data-dir` to keep using it. Do not delete it.

---

Report the workerd version, the hello response, whether the count survived
a restart, and which project you ran.

---

## Next steps

Each service page, listed at `https://workerd.dev/docs/index.md#services`,
has an example and the differences from Cloudflare.

Do not start a cluster unless the user asks for one. To run several
instances as a cluster on one object store bucket, read
`https://workerd.dev/docs/index.md` from "Run a cluster" on. Then read
`https://workerd.dev/docs/cluster/index.md`.

For the supported APIs and services, read
`https://workerd.dev/docs/cloudflare-compat/index.md`. For the operational
limits, read `https://workerd.dev/docs/limitations/index.md`.

You can read these instructions again at
`https://workerd.dev/docs/agent-setup/prompt.md`.
