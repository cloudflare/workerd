// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

export interface FetchHandler {
  fetch: (request: Request, env?: unknown, ctx?: unknown) => Promise<Response>;
}

export interface InboundSocket {
  readonly protocol?: 'tcp' | 'udp';
  opened: Promise<{
    remoteAddress?: string | null;
    localAddress?: string | null;
  }>;
  readable: ReadableStream<Uint8Array>;
  writable: WritableStream<Uint8Array>;
  close(): Promise<void>;
}

export interface ConnectHandler {
  connect: (
    socket: InboundSocket,
    env?: unknown,
    ctx?: unknown
  ) => Promise<void>;
}

export type PortHandler = FetchHandler | ConnectHandler;

export const HOST_ADDRESS: string;
export const GATEWAY_ADDRESS: string;

export class PortTable {
  ephemeral(): number;
  declare(port: number, address?: string): void;
  hasDeclared(): boolean;
  declaredAddresses(): ReadonlySet<string>;
  isDeclared(port: number): boolean;
  unclaimedDeclared(): number;
  tryBind(port: number, reusePort?: boolean): boolean;
  release(port: number): void;
  register(owner: object, port: number): void;
  unregister(owner: object): void;
  setHandler(port: number, handler: PortHandler): void;
  clearHandler(port: number, handler: PortHandler): void;
  getHandler(port: number): PortHandler | undefined;
}

export const tcpPorts: PortTable;
export const udpPorts: PortTable;
