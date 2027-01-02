// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import entrypoints from 'cloudflare-internal:workers';
import wrappedBinding from 'cloudflare-internal:wrapped-binding';
import { type Socket } from 'cloudflare-internal:sockets';

// Shared implementation of the Hyperdrive bindings. Each database scheme has its own wrapped binding
// module (`cloudflare-internal:hyperdrive-postgres-api` and `cloudflare-internal:hyperdrive-mysql-api`)
// so that the scheme, and therefore the port, is implied by the module name. The module name is
// preserved when a wrapped binding is serialized, so the binding's only inner binding is `fetcher`.

// A service binding to the Hyperdrive RPC worker. A random virtual host is mapped to it, so that
// `cloudflare:sockets` connect() calls to that host and the database port route through it.
interface HyperdriveFetcher {
  connect(address: string): Socket;
}

export interface HyperdriveEnv {
  fetcher: HyperdriveFetcher;
}

export type HyperdriveScheme = 'postgresql' | 'mysql';

const PORTS: Record<HyperdriveScheme, number> = {
  postgresql: 5432,
  mysql: 3306,
};

// 16 random bytes as 32 lowercase hex characters, which need no escaping in a connection string.
function randomHex(): string {
  return Array.from(crypto.getRandomValues(new Uint8Array(16)), (b) =>
    b.toString(16).padStart(2, '0')
  ).join('');
}

export class Hyperdrive extends wrappedBinding.WrappedBinding {
  readonly #fetcher: HyperdriveFetcher;
  readonly #port: number;
  readonly #scheme: HyperdriveScheme;
  readonly #host: string;
  #database: string | undefined;
  #user: string | undefined;
  #password: string | undefined;

  declare readonly database: string;
  declare readonly user: string;
  declare readonly password: string;
  declare readonly scheme: HyperdriveScheme;
  declare readonly connectionString: string;
  declare readonly host: string;
  declare readonly port: number;
  declare readonly connect: () => Socket;

  constructor(env: HyperdriveEnv, scheme: HyperdriveScheme) {
    super(env.fetcher);
    this.#fetcher = env.fetcher;
    this.#scheme = scheme;
    this.#port = PORTS[scheme];
    // Ignore the socket options a driver passes to connect() for this host, as the native
    // Hyperdrive binding does, so that replacing it with this one changes nothing for drivers.
    // Forwarded to the Hyperdrive RPC worker, `secureTransport: 'on'` would fail the connection.
    // A null prototype keeps the worker's changes to Object.prototype out of the options.
    const options = { __proto__: null, ignoreSocketOptions: true };
    const authority = entrypoints.mapVirtualHost(
      this.#fetcher,
      this.#port,
      options
    );
    this.#host = authority.slice(0, authority.lastIndexOf(':'));

    // Own, read-only properties, matching the shape of the native Hyperdrive binding.
    Object.defineProperties(this, {
      database: { enumerable: true, get: (): string => this.#getDatabase() },
      user: { enumerable: true, get: (): string => this.#getUser() },
      password: { enumerable: true, get: (): string => this.#getPassword() },
      scheme: { enumerable: true, get: (): HyperdriveScheme => this.#scheme },
      connectionString: {
        enumerable: true,
        get: (): string => this.#getConnectionString(),
      },
      host: { enumerable: true, get: (): string => this.#host },
      port: { enumerable: true, get: (): number => this.#port },
      connect: {
        value: (): Socket =>
          this.#fetcher.connect(`${this.#host}:${this.#port}`),
      },
    });
  }

  // The worker never sees the real database credentials; the Hyperdrive RPC worker holds them and
  // the binding exposes independent random placeholders instead. Each is generated once per binding,
  // on first access: bindings are constructed at global scope, where generating random values is
  // disallowed.
  #getDatabase(): string {
    return (this.#database ??= randomHex());
  }

  #getUser(): string {
    return (this.#user ??= randomHex());
  }

  #getPassword(): string {
    return (this.#password ??= randomHex());
  }

  #getConnectionString(): string {
    const sslOption =
      this.#scheme === 'postgresql' ? 'sslmode=disable' : 'ssl-mode=disabled';
    return `${this.#scheme}://${this.#getUser()}:${this.#getPassword()}@${this.#host}:${this.#port}/${this.#getDatabase()}?${sslOption}`;
  }
}
