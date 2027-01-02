// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

export interface SocketInfo {
  remoteAddress?: string | null;
  localAddress?: string | null;
}

export type Reader = ReadableStream;

export interface Writer extends WritableStream {
  close(): Promise<void>;
  write(data: string | ArrayBufferView): Promise<void>;
  closed: Promise<void>;
  releaseLock(): void;
}

export interface TlsOptions {
  expectedServerHostname?: string;
}

export interface Socket {
  opened: Promise<SocketInfo>;
  closed: Promise<void>;
  close(): Promise<void>;
  readable: Reader;
  writable: Writer;
  startTls(options?: TlsOptions): Socket;

  readonly upgraded: boolean;
  readonly secureTransport: 'on' | 'off' | 'starttls';
  readonly protocol?: 'tcp' | 'udp';
}

export interface UdpSocket extends Omit<Socket, 'readable' | 'writable'> {
  readable: ReadableStream<Uint8Array>;
  writable: WritableStream<ArrayBufferView | string>;
}

declare namespace sockets {
  // Keep the TCP overload last so ReturnType<typeof sockets.connect> resolves
  // to Socket (preserving Reader/Writer types for node:net and node:tls).
  function connect(
    input: string,
    options: {
      protocol: 'udp';
    }
  ): UdpSocket;
  function connect(
    input: string,
    options: {
      allowHalfOpen?: boolean | undefined;
      highWatermark?: number | undefined;
      secureTransport: 'on' | 'off' | 'starttls';
      protocol?: 'tcp' | undefined;
    }
  ): Socket;

  function getCallerDnsOverride(hostname: string): string | undefined;

  function getConnectFailureCode(
    socket: Socket | UdpSocket
  ): string | undefined;

  function getReadFailureCode(socket: unknown): string | undefined;

  function getWriteFailureCode(socket: unknown): string | undefined;

  function isOwnedByCurrentIoContext(socket: unknown): boolean;

  function closeDatagramFlow(socket: unknown): Promise<void>;
}
export default sockets;
