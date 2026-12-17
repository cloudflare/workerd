# Configuration

Run `workerd serve` in your project directory. workerd checks
`.cloudflare/output/`, `cloudflare.config.json`, `wrangler.json`, and
`wrangler.jsonc` in that order. Without a build, workerd reports an error if
both `cloudflare.config.json` and `cloudflare.config.ts` exist. To select
the JSON file explicitly, run `workerd serve cloudflare.config.json`.
This also works when a build exists.

## JSON

Save both files from the [counter example](../examples/counter) in the same directory.

<!-- workerd-example: counter -->

`worker.exports` declares the `Counter` class and gives each counter its own
SQLite database. workerd resolves `worker.entrypoint` relative to the config
file and runs esbuild at startup. You can run this project without Node.js.

Install esbuild separately. workerd checks `WORKERD_ESBUILD`, then local
npm installs in the project or its parents, then `PATH`. On Windows x64,
workerd finds npm's native `esbuild.exe` automatically. Install any npm
dependencies before starting workerd.

workerd warns about unknown fields and ignores them. Unsupported binding
types and invalid values are errors.

Only bundle projects you trust. workerd can run the project's own esbuild,
even if a nearby Wrangler config sets `no_bundle`. esbuild runs with your
permissions and can read imports outside the project directory.

For static assets or a custom build, use [build output](#cloudflare-build-output).

## TypeScript

workerd reads `cloudflare.config.json` directly. The Cloudflare CLI
(`cf` 1.1.0) reads `cloudflare.config.ts` and uses Node.js to evaluate it.
Use a Node.js version supported by the CLI (`npm view cf@1 engines`).
For the same counter, keep `index.js` and replace `cloudflare.config.json`
with this file.

```ts title="cloudflare.config.ts"
import { defineConfig, exports } from "cf/config";
import * as entrypoint from "./index.js" with { type: "cf-worker" };

export default defineConfig({
  worker: {
    name: "counter",
    entrypoint,
    compatibilityDate: "2026-11-01",
    exports: {
      Counter: exports.durableObject({ storage: "sqlite" }),
    },
  },
});
```

In a new project, install the Cloudflare CLI and Wrangler.

```sh
npm init -y --init-type=module
npm install -D cf@1 wrangler
```

Build the Worker, then run it from the same directory.

```sh
npx cf build
workerd serve
```

## Cloudflare build output

`cf build` and the Cloudflare Vite plugin write the Worker and its config
to `.cloudflare/output/`. workerd serves the default Worker without Node.js
or esbuild. Rebuild and restart workerd after changes. `--watch` doesn't
follow a rebuild.

To run the build on another machine, copy only `.cloudflare/output/`,
keeping that path. Run `workerd serve` from the project root.

## Wrangler

If `workerd serve` requires a path, you can still run the
[counter example](../examples/counter). Keep `index.js` and save the
following file as `wrangler.json` in the same directory.

```json title="wrangler.json"
{
  "name": "counter",
  "main": "index.js",
  "compatibility_date": "2026-11-01",
  "no_bundle": true,
  "exports": {
    "Counter": { "type": "durable-object", "storage": "sqlite" }
  }
}
```

Run `workerd serve wrangler.json` to select the file explicitly. This
also works on newer releases when a build or `cloudflare.config.json`
exists.

workerd bundles `main` with esbuild unless you set `"no_bundle": true`.
It doesn't read `wrangler.toml`. See
[supported Wrangler fields](cloudflare-compat.md#wrangler-configuration).

## Cap'n Proto

Use workerd's native format to connect several Workers, configure TLS, or
choose which sockets serve which Workers. Save this file beside `index.js`
in the [hello example](agent-setup.md#run-a-hello-world-worker).

```text title="config.capnp"
using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [(name = "hello", worker = .hello)],
  sockets = [
    (name = "http", address = "localhost:8787", http = (), service = "hello"),
  ],
);

const hello :Workerd.Worker = (
  modules = [(name = "index.js", esModule = embed "index.js")],
  compatibilityDate = "2026-11-01",
);
```

```sh
workerd serve config.capnp
```

The `http` socket sends requests to the `hello` service. `embed` reads
the module relative to `config.capnp`. workerd includes the
[configuration schema](https://github.com/cloudflare/workerd/blob/main/src/workerd/server/workerd.capnp).
