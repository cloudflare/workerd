// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

import inner, {
  type UdpSocket as PlatformSocket,
} from 'cloudflare-internal:sockets';
import {
  udpPorts,
  HOST_ADDRESS,
  GATEWAY_ADDRESS,
  type ConnectHandler,
  type InboundSocket,
} from 'cloudflare-internal:http';
import { EventEmitter, addAbortListener } from 'node-internal:events';
import { default as processImpl } from 'node-internal:process';
import { Buffer } from 'node-internal:internal_buffer';
import {
  getDefaultLookup,
  isDefaultLookupOverridden,
} from 'node-internal:internal_dns';
import {
  ConnectException,
  SocketErrnoException,
  ERR_BUFFER_OUT_OF_BOUNDS,
  ERR_INVALID_ARG_TYPE,
  ERR_INVALID_ARG_VALUE,
  ERR_INVALID_FD_TYPE,
  ERR_IP_BLOCKED,
  ERR_METHOD_NOT_IMPLEMENTED,
  ERR_MISSING_ARGS,
  ERR_SOCKET_ALREADY_BOUND,
  ERR_SOCKET_BAD_BUFFER_SIZE,
  ERR_SOCKET_BUFFER_SIZE,
  ERR_SOCKET_DGRAM_IS_CONNECTED,
  ERR_SOCKET_DGRAM_NOT_CONNECTED,
  ERR_SOCKET_DGRAM_NOT_RUNNING,
  ERR_SOCKET_BAD_TYPE,
  GetAddrInfoException,
} from 'node-internal:internal_errors';
import { BlockList } from 'node-internal:internal_net';
import { isIP } from 'node-internal:internal_net_ip';
import { nextTick } from 'node-internal:internal_process';
import { isArrayBufferView } from 'node-internal:internal_types';
import { default as urlUtil } from 'node-internal:url';
import {
  validateAbortSignal,
  validateFunction,
  validateNumber,
  validateObject,
  validatePort,
  validateString,
  validateUint32,
} from 'node-internal:validators';

import type {
  BindOptions,
  RemoteInfo,
  SocketOptions as DgramSocketOptions,
  SocketType,
} from 'node:dgram';
import type { AddressInfo } from 'node:net';

const BIND_STATE_UNBOUND = 0;
const BIND_STATE_BINDING = 1;
const BIND_STATE_BOUND = 2;

const CONNECT_STATE_DISCONNECTED = 0;
const CONNECT_STATE_CONNECTING = 1;
const CONNECT_STATE_CONNECTED = 2;

const DEFAULT_IPV4_ADDR = '0.0.0.0';
const DEFAULT_IPV6_ADDR = '::';
const LOOPBACK_IPV4 = '127.0.0.1';
const LOOPBACK_IPV6 = '::1';

// Default virtual SO_RCVBUF / SO_SNDBUF sizes (matching typical Linux defaults).
const DEFAULT_BUFFER_SIZE = 212992;

// Maximum UDP payload sizes (65535 minus IP + UDP headers for IPv4; 65535 minus
// the 8-byte UDP header for IPv6). Pre-checked on inbound flows so oversized
// replies fail with EMSGSIZE without erroring the inbound WritableStream.
const MAX_UDP_PAYLOAD_IPV4 = 65507;
const MAX_UDP_PAYLOAD_IPV6 = 65527;

// Cap concurrent cached outbound flows on an unconnected socket so long-lived
// sockets sending to many distinct destinations stay bounded.
const MAX_OUTBOUND_FLOWS = 128;

interface DiagnosticsChannelModule {
  channel(name: string): { publish(message: unknown): void };
  hasSubscribers(name: string): boolean;
}

function isDiagnosticsChannelModule(
  mod: unknown
): mod is DiagnosticsChannelModule {
  return (
    typeof mod === 'object' &&
    mod !== null &&
    'channel' in mod &&
    typeof mod.channel === 'function' &&
    'hasSubscribers' in mod &&
    typeof mod.hasSubscribers === 'function'
  );
}

let cachedDiagnosticsChannel: DiagnosticsChannelModule | null | undefined;

function publishUdpSocket(socket: Socket): void {
  if (cachedDiagnosticsChannel === undefined) {
    const mod: unknown = processImpl.getBuiltinModule(
      'node:diagnostics_channel'
    );
    cachedDiagnosticsChannel = isDiagnosticsChannelModule(mod) ? mod : null;
  }
  if (
    cachedDiagnosticsChannel !== null &&
    cachedDiagnosticsChannel.hasSubscribers('udp.socket')
  ) {
    cachedDiagnosticsChannel.channel('udp.socket').publish({ socket });
  }
}

type LookupCallback = (
  err: Error | null,
  address?: string,
  family?: number
) => void;

type LookupFunction = (
  hostname: string,
  options: number | { family: number; hints?: number },
  callback: LookupCallback
) => void;

type SendCallback = (error: Error | null, bytes?: number) => void;
type ConnectCallback = (err?: Error) => void;

function isSendCallback(value: unknown): value is SendCallback {
  return typeof value === 'function';
}

export interface ExtendedSocketOptions extends Omit<
  DgramSocketOptions,
  'lookup' | 'receiveBlockList' | 'sendBlockList'
> {
  lookup?: LookupFunction | undefined;
  reusePort?: boolean | undefined;
  receiveBlockList?: BlockList | undefined;
  sendBlockList?: BlockList | undefined;
}

interface OutboundFlow {
  key: string;
  handle: PlatformSocket;
  writer: WritableStreamDefaultWriter<ArrayBufferView | string>;
  peerAddress: string;
  peerFamily: 'IPv4' | 'IPv6';
  peerPort: number;
  // 0 for unconnected flows; the #connectEpoch value for connected flows.
  connectEpoch: number;
  pendingWrites: number;
  closing: boolean;
}

interface InboundFlow {
  key: string;
  handle: InboundSocket;
  writer: WritableStreamDefaultWriter<Uint8Array>;
  peerAddress: string;
  peerFamily: 'IPv4' | 'IPv6';
  peerPort: number;
  signalClose: () => void;
  closed: boolean;
}

function safeCloseHandle(handle: { close(): Promise<void> }): Promise<void> {
  try {
    return handle.close().catch(() => {});
  } catch {
    return Promise.resolve();
  }
}

function hasNonAscii(s: string): boolean {
  for (let i = 0; i < s.length; i++) {
    if (s.charCodeAt(i) >= 0x80) return true;
  }
  return false;
}

function toASCIIHost(host: string): string {
  if (!hasNonAscii(host) || /[/?#\\:%]/.test(host)) return host;
  return urlUtil.domainToASCII(host) || host;
}

function canonicalizeIpAddress(ip: string): string {
  const bare = ip.startsWith('[') && ip.endsWith(']') ? ip.slice(1, -1) : ip;
  return urlUtil.canonicalizeIp(bare) || bare.toLowerCase();
}

function isDeclaredBindAddress(ip: string): boolean {
  const canonical = canonicalizeIpAddress(ip);
  for (const declared of udpPorts.declaredAddresses()) {
    if (canonicalizeIpAddress(declared) === canonical) {
      return true;
    }
  }
  return false;
}

function formatTarget(host: string, port: number, family: 4 | 6): string {
  const ascii = toASCIIHost(host);
  if (family === 6 && isIP(ascii) === 6) {
    return `[${canonicalizeIpAddress(ascii)}]:${port}`;
  }
  return `${ascii}:${port}`;
}

function parseAuthority(
  authority: string | null | undefined
): { address: string; family: 'IPv4' | 'IPv6'; port: number } | null {
  if (typeof authority !== 'string') return null;
  const match = /^\[?([^\]]*?)\]?:(\d+)$/.exec(authority);
  if (match === null) return null;
  const rawAddress = match[1] ?? '';
  const address = rawAddress === '*' ? DEFAULT_IPV4_ADDR : rawAddress;
  const port = Number(match[2]);
  const ipVersion = isIP(address);
  return {
    address,
    family: ipVersion === 6 ? 'IPv6' : 'IPv4',
    port,
  };
}

function isInt32(value: unknown): value is number {
  return typeof value === 'number' && value === (value | 0);
}

function toUint32(value: unknown): number {
  return (typeof value === 'number' ? value : Number(value)) >>> 0;
}

function sliceBuffer(
  buffer: unknown,
  offset: unknown,
  length: unknown
): Uint8Array {
  let view: ArrayBufferView;
  if (typeof buffer === 'string') {
    view = Buffer.from(buffer);
  } else if (!isArrayBufferView(buffer)) {
    throw new ERR_INVALID_ARG_TYPE(
      'buffer',
      ['Buffer', 'TypedArray', 'DataView', 'string'],
      buffer
    );
  } else {
    view = buffer;
  }

  const off = toUint32(offset);
  const len = toUint32(length);

  if (off > view.byteLength) {
    throw new ERR_BUFFER_OUT_OF_BOUNDS('offset');
  }
  if (off + len > view.byteLength) {
    throw new ERR_BUFFER_OUT_OF_BOUNDS('length');
  }

  return new Uint8Array(view.buffer, view.byteOffset + off, len);
}

function fixBufferList(list: unknown[]): Uint8Array[] | null {
  const newList: Uint8Array[] = [];
  for (const el of list) {
    if (typeof el === 'string') {
      newList.push(Buffer.from(el));
    } else if (isArrayBufferView(el)) {
      newList.push(new Uint8Array(el.buffer, el.byteOffset, el.byteLength));
    } else {
      return null;
    }
  }
  return newList;
}

function concatDatagram(list: Uint8Array[]): Uint8Array {
  if (list.length === 0) {
    return new Uint8Array(0);
  }
  if (list.length === 1) {
    const [first] = list;
    return first ?? new Uint8Array(0);
  }
  return Buffer.concat(list);
}

function checkBlockList(
  blockList: BlockList | undefined,
  address: string
): boolean {
  if (blockList === undefined) return false;
  const ipVer = isIP(address);
  // Fail closed if a non-IP hostname ever reaches a configured BlockList.
  if (ipVer === 0) return true;
  return blockList.check(address, ipVer === 6 ? 'ipv6' : 'ipv4');
}

function isLocalBindAddress(ip: string, family: 4 | 6): boolean {
  if (family === 4) {
    return ip === DEFAULT_IPV4_ADDR || ip.startsWith('127.');
  }
  const lower = ip.toLowerCase();
  if (
    lower === DEFAULT_IPV6_ADDR ||
    lower === LOOPBACK_IPV6 ||
    lower === '::ffff:0.0.0.0' ||
    lower.startsWith('::ffff:127.')
  ) {
    return true;
  }
  // Accept expanded all-zero or loopback IPv6 literals.
  const parts = lower.split(':');
  if (parts.length === 8) {
    const allZero = parts.every((p) => /^0{1,4}$/.test(p));
    if (allZero) return true;
    const loopback =
      parts.slice(0, 7).every((p) => /^0{1,4}$/.test(p)) &&
      /^0{0,3}1$/.test(parts[7] ?? '');
    if (loopback) return true;
  }
  return false;
}

function isPayloadTooLargeError(err: unknown): boolean {
  return (
    err instanceof RangeError && err.message.startsWith('UDP payload exceeds')
  );
}

function mapPlatformError(
  handle: PlatformSocket | undefined,
  syscall: 'connect' | 'send',
  address: string,
  port: number,
  err: unknown
): Error {
  if (isPayloadTooLargeError(err)) {
    return new SocketErrnoException('EMSGSIZE', 'send', address, port);
  }
  const code =
    handle !== undefined ? inner.getConnectFailureCode(handle) : undefined;
  if (code !== undefined) {
    if (code === 'ENOTFOUND' || code.startsWith('EAI_')) {
      return new GetAddrInfoException(code, address);
    }
    if (syscall === 'connect') {
      return new ConnectException(code, address, port);
    }
    return new SocketErrnoException(code, 'send', address, port);
  }
  if (
    isIP(address) === 0 &&
    err instanceof TypeError &&
    err.message.startsWith('Specified address')
  ) {
    return new GetAddrInfoException('ENOTFOUND', address);
  }
  return err instanceof Error ? err : new Error(String(err));
}

export class Socket extends EventEmitter {
  type: SocketType;

  #family: 4 | 6;
  #familyName: 'IPv4' | 'IPv6';
  #lookup: LookupFunction | undefined;
  #reusePort: boolean;
  #ipv6Only: boolean;
  #recvBufferSizeOption: number | undefined;
  #sendBufferSizeOption: number | undefined;
  #recvBufferSize: number = DEFAULT_BUFFER_SIZE;
  #sendBufferSize: number = DEFAULT_BUFFER_SIZE;
  #receiveBlockList: BlockList | undefined;
  #sendBlockList: BlockList | undefined;
  #abortDisposable: { [Symbol.dispose](): void } | undefined;

  #closed = false;
  #closeQueued = false;
  #bindState: number = BIND_STATE_UNBOUND;
  #connectState: number = CONNECT_STATE_DISCONNECTED;
  #queue: Array<() => void> | undefined;
  #boundAddress: AddressInfo | null = null;
  #boundPortReserved = false;
  #handlerRegistered = false;

  #connectedFlow: OutboundFlow | null = null;
  #connectedPeer: AddressInfo | null = null;
  #connectEpoch = 0;

  #outboundFlows = new Map<string, OutboundFlow>();
  #inboundFlows = new Map<string, InboundFlow>();
  #activeInboundFlows = new Set<InboundFlow>();
  #sendQueueSize = 0;
  #sendQueueCount = 0;

  #inboundHandler: ConnectHandler = {
    connect: (socket: InboundSocket): Promise<void> =>
      this.#onInboundFlow(socket),
  };

  constructor(
    type?: SocketType | ExtendedSocketOptions | null,
    listener?: (msg: Buffer, rinfo: RemoteInfo) => void
  ) {
    super();

    let options: ExtendedSocketOptions | undefined;
    let resolvedType: unknown = type;
    if (type !== null && typeof type === 'object') {
      options = type;
      resolvedType = options.type;
      if (options.lookup !== undefined) {
        validateFunction(options.lookup, 'lookup');
      }
      if (options.recvBufferSize) {
        validateUint32(options.recvBufferSize, 'options.recvBufferSize');
      }
      if (options.sendBufferSize) {
        validateUint32(options.sendBufferSize, 'options.sendBufferSize');
      }
      if (options.receiveBlockList) {
        if (!BlockList.isBlockList(options.receiveBlockList)) {
          throw new ERR_INVALID_ARG_TYPE(
            'options.receiveBlockList',
            'net.BlockList',
            options.receiveBlockList
          );
        }
      }
      if (options.sendBlockList) {
        if (!BlockList.isBlockList(options.sendBlockList)) {
          throw new ERR_INVALID_ARG_TYPE(
            'options.sendBlockList',
            'net.BlockList',
            options.sendBlockList
          );
        }
      }
    }

    if (resolvedType !== 'udp4' && resolvedType !== 'udp6') {
      throw new ERR_SOCKET_BAD_TYPE();
    }

    this.type = resolvedType;
    this.#family = resolvedType === 'udp6' ? 6 : 4;
    this.#familyName = resolvedType === 'udp6' ? 'IPv6' : 'IPv4';
    this.#lookup = options?.lookup;
    this.#reusePort = Boolean(options?.reusePort || options?.reuseAddr);
    this.#ipv6Only = Boolean(options?.ipv6Only);
    this.#recvBufferSizeOption = options?.recvBufferSize;
    this.#sendBufferSizeOption = options?.sendBufferSize;
    this.#receiveBlockList = options?.receiveBlockList;
    this.#sendBlockList = options?.sendBlockList;

    if (typeof listener === 'function') {
      this.on('message', listener);
    }

    if (options?.signal !== undefined) {
      const { signal } = options;
      validateAbortSignal(signal, 'options.signal');
      const onAborted = (): void => {
        if (!this.#isSocketClosed()) {
          this.close();
        }
      };
      if (signal.aborted) {
        onAborted();
      } else {
        this.#abortDisposable = addAbortListener(signal, onAborted);
        this.once('close', () => {
          this.#abortDisposable?.[Symbol.dispose]();
          this.#abortDisposable = undefined;
        });
      }
    }

    publishUdpSocket(this);
  }

  #healthCheck(): void {
    if (this.#closed) {
      throw new ERR_SOCKET_DGRAM_NOT_RUNNING();
    }
  }

  #enqueue(fn: () => void): void {
    if (this.#queue === undefined) {
      this.#queue = [];
    }
    this.#queue.push(fn);
  }

  #drainQueue(): void {
    const queue = this.#queue;
    this.#queue = undefined;
    this.#closeQueued = false;
    if (queue !== undefined) {
      for (const fn of queue) {
        fn();
      }
    }
  }

  #resolveAddress(
    address: string | undefined,
    defaultAddress: string,
    forBind: boolean,
    callback: (err: Error | null, host: string) => void
  ): void {
    const target = address || defaultAddress;
    if (this.#lookup !== undefined) {
      this.#lookup(target, this.#family, (err, ip) => {
        if (err) {
          callback(err, '');
          return;
        }
        callback(null, ip ?? target);
      });
      return;
    }

    const lookupOverridden = isDefaultLookupOverridden();
    if (!lookupOverridden && target.toLowerCase() === 'localhost') {
      const loopback = this.#family === 6 ? LOOPBACK_IPV6 : LOOPBACK_IPV4;
      nextTick(callback, null, loopback);
      return;
    }

    const ipVer = isIP(target);
    if (!lookupOverridden && ipVer !== 0) {
      nextTick(callback, null, target);
      return;
    }

    // When a BlockList is configured without a custom lookup, resolve via
    // node:dns (DoH) before opening the flow so hostnames cannot bypass the
    // blocklist; cloudflare-internal:sockets does not expose the transport's
    // resolver to JS. Deployments resolving private or split-horizon names
    // alongside a BlockList should pass a custom `lookup` option.
    const needsDnsForBlockList =
      !forBind &&
      (this.#sendBlockList !== undefined ||
        this.#receiveBlockList !== undefined);
    if (forBind || needsDnsForBlockList || lookupOverridden) {
      getDefaultLookup()(target, this.#family, (err, ip) => {
        if (err) {
          callback(err, '');
          return;
        }
        callback(null, typeof ip === 'string' ? ip : target);
      });
      return;
    }

    // For outbound connect/send without a custom lookup or blocklist, defer
    // hostname resolution to the platform socket (matching node:net).
    nextTick(callback, null, target);
  }

  #isSocketClosed(): boolean {
    return this.#closed;
  }

  #isSelfConnected(): boolean {
    if (
      this.#connectState !== CONNECT_STATE_CONNECTED ||
      this.#boundAddress === null ||
      this.#connectedPeer === null ||
      this.#boundAddress.port !== this.#connectedPeer.port
    ) {
      return false;
    }
    const bound = this.#boundAddress.address;
    const peer = this.#connectedPeer.address;
    if (bound === peer) return true;
    if (this.#family === 4) {
      return bound === DEFAULT_IPV4_ADDR && peer === LOOPBACK_IPV4;
    }
    return (
      bound === DEFAULT_IPV6_ADDR &&
      (peer === LOOPBACK_IPV6 || peer === `::ffff:${LOOPBACK_IPV4}`)
    );
  }

  #bindInternal(
    portArg: number | BindOptions | (() => void) | null | undefined,
    addressArg: string | (() => void) | null | undefined,
    callbackArg: (() => void) | null | undefined,
    implicit: boolean
  ): this {
    this.#healthCheck();

    if (this.#bindState !== BIND_STATE_UNBOUND) {
      throw new ERR_SOCKET_ALREADY_BOUND();
    }

    let port: number | undefined;
    let address: string | null | undefined;

    if (portArg !== null && typeof portArg === 'object') {
      const opts = portArg;
      if (isInt32(opts.fd) && opts.fd > 0) {
        throw new ERR_INVALID_FD_TYPE('UNKNOWN');
      }
      address = opts.address || '';
      port = opts.port;
    } else if (typeof portArg !== 'function') {
      address = typeof addressArg === 'function' ? '' : addressArg;
      port = portArg ?? undefined;
    }

    if (address !== undefined && address !== null) {
      validateString(address, 'hostname');
    }

    this.#bindState = BIND_STATE_BINDING;

    const cb =
      typeof callbackArg === 'function'
        ? callbackArg
        : typeof addressArg === 'function'
          ? addressArg
          : typeof portArg === 'function'
            ? portArg
            : undefined;

    if (cb !== undefined) {
      const removeListeners = (): void => {
        this.removeListener('error', removeListeners);
        this.removeListener('listening', onListening);
      };
      const onListening = (): void => {
        removeListeners();
        cb.call(this);
      };
      this.on('error', removeListeners);
      this.on('listening', onListening);
    }

    const defaultAddr =
      this.#family === 6 ? DEFAULT_IPV6_ADDR : DEFAULT_IPV4_ADDR;

    const numericPort =
      port !== undefined
        ? typeof port === 'number'
          ? port
          : Number(port)
        : NaN;
    const requestedPort = Number.isFinite(numericPort)
      ? numericPort & 0xffff
      : 0;

    this.#resolveAddress(address ?? undefined, defaultAddr, true, (err, ip) => {
      if (this.#isSocketClosed()) return;

      const failBind = (bindErr: Error): void => {
        const shouldClose = this.#closeQueued;
        this.#closeQueued = false;
        this.#bindState = BIND_STATE_UNBOUND;
        this.#queue = undefined;
        try {
          this.emit('error', bindErr);
        } finally {
          if (shouldClose && !this.#isSocketClosed()) {
            this.close();
          }
        }
      };

      if (err) {
        failBind(err);
        return;
      }

      const ipVer = isIP(ip);
      if (ipVer !== 0 && ipVer !== this.#family) {
        failBind(new SocketErrnoException('EINVAL', 'bind', ip));
        return;
      }
      if (
        ipVer === this.#family &&
        !isLocalBindAddress(ip, this.#family) &&
        !isDeclaredBindAddress(ip)
      ) {
        failBind(new SocketErrnoException('EADDRNOTAVAIL', 'bind', ip));
        return;
      }

      const bindErr = this.#completeBind(ip, requestedPort, implicit);
      if (bindErr !== null) {
        failBind(bindErr);
        return;
      }

      this.#drainQueue();

      if (!this.#isSocketClosed()) {
        this.emit('listening');
      }
    });

    return this;
  }

  #completeBind(
    ip: string,
    requestedPort: number,
    implicit: boolean
  ): Error | null {
    let boundPort: number;
    let reserved = false;
    if (implicit) {
      // Implicitly bound egress sockets take an ephemeral port label without
      // reserving a table entry or registering a strong handler, so requests
      // that never call close() cannot leak ports or pin sockets in memory.
      const ephemeral = udpPorts.ephemeral();
      if (ephemeral === 0) {
        return new SocketErrnoException('EADDRINUSE', 'bind', ip, 0);
      }
      boundPort = ephemeral;
    } else if (requestedPort > 0) {
      if (!udpPorts.tryBind(requestedPort, this.#reusePort)) {
        return new SocketErrnoException(
          'EADDRINUSE',
          'bind',
          ip,
          requestedPort
        );
      }
      boundPort = requestedPort;
      reserved = true;
    } else if (udpPorts.hasDeclared()) {
      const declared = udpPorts.unclaimedDeclared();
      if (declared > 0 && udpPorts.tryBind(declared, this.#reusePort)) {
        boundPort = declared;
        reserved = true;
      } else {
        const ephemeral = udpPorts.ephemeral();
        if (ephemeral === 0 || !udpPorts.tryBind(ephemeral, this.#reusePort)) {
          return new SocketErrnoException('EADDRINUSE', 'bind', ip, 0);
        }
        boundPort = ephemeral;
        reserved = true;
      }
    } else {
      const ephemeral = udpPorts.ephemeral();
      if (ephemeral === 0 || !udpPorts.tryBind(ephemeral, this.#reusePort)) {
        return new SocketErrnoException('EADDRINUSE', 'bind', ip, 0);
      }
      boundPort = ephemeral;
      reserved = true;
    }

    const canonicalIp = isIP(ip) === 6 ? canonicalizeIpAddress(ip) : ip;
    this.#boundAddress = {
      address: canonicalIp,
      family: this.#familyName,
      port: boundPort,
    };
    this.#boundPortReserved = reserved;
    if (reserved) {
      udpPorts.register(this, boundPort);
      // Only declared inbound listener ports receive platform connect() events;
      // skipping setHandler on non-declared ports lets unclosed sockets be GC'd.
      if (udpPorts.isDeclared(boundPort)) {
        udpPorts.setHandler(boundPort, this.#inboundHandler);
        this.#handlerRegistered = true;
      }
    }

    this.#bindState = BIND_STATE_BOUND;

    if (this.#recvBufferSizeOption !== undefined) {
      this.#recvBufferSize = this.#recvBufferSizeOption;
    }
    if (this.#sendBufferSizeOption !== undefined) {
      this.#sendBufferSize = this.#sendBufferSizeOption;
    }

    return null;
  }

  #assignConnectedLocalAddress(resolvedHost: string): void {
    // Match connect(2): connecting a wildcard-bound socket assigns a
    // concrete local address.
    if (
      this.#boundAddress !== null &&
      (this.#boundAddress.address === DEFAULT_IPV4_ADDR ||
        this.#boundAddress.address === DEFAULT_IPV6_ADDR)
    ) {
      const isLoopback =
        resolvedHost === LOOPBACK_IPV4 || resolvedHost === LOOPBACK_IPV6;
      this.#boundAddress = {
        ...this.#boundAddress,
        address: isLoopback
          ? resolvedHost
          : this.#family === 6
            ? `::ffff:${HOST_ADDRESS}`
            : HOST_ADDRESS,
      };
    }
  }

  bind(
    port?: number | BindOptions | (() => void) | null,
    address?: string | (() => void),
    callback?: () => void
  ): this {
    return this.#bindInternal(port, address, callback, false);
  }

  bindSync(options: BindOptions = {}): AddressInfo {
    this.#healthCheck();

    if (this.#bindState !== BIND_STATE_UNBOUND) {
      throw new ERR_SOCKET_ALREADY_BOUND();
    }

    validateObject(options, 'options');

    if (isInt32(options.fd) && options.fd > 0) {
      throw new ERR_INVALID_FD_TYPE('UNKNOWN');
    }

    const requestedPort =
      options.port === undefined
        ? 0
        : validatePort(options.port, 'options.port', true);

    const defaultAddr =
      this.#family === 6 ? DEFAULT_IPV6_ADDR : DEFAULT_IPV4_ADDR;

    const { address } = options;
    let ip: string;
    if (address === undefined || address === '') {
      ip = defaultAddr;
    } else {
      validateString(address, 'options.address');
      const ipVer = isIP(address);
      if (ipVer === 0) {
        throw new ERR_INVALID_ARG_VALUE(
          'options.address',
          address,
          'must be a numeric IP address; bindSync does not perform DNS resolution'
        );
      }
      if (ipVer !== this.#family) {
        throw new SocketErrnoException('EINVAL', 'bind', address);
      }
      ip = address;
    }

    if (!isLocalBindAddress(ip, this.#family) && !isDeclaredBindAddress(ip)) {
      throw new SocketErrnoException('EADDRNOTAVAIL', 'bind', ip);
    }

    const bindErr = this.#completeBind(ip, requestedPort, false);
    if (bindErr !== null) {
      throw bindErr;
    }

    this.#drainQueue();

    nextTick(() => {
      if (!this.#isSocketClosed()) {
        this.emit('listening');
      }
    });

    return this.address();
  }

  connectSync(port: number, address?: string): void {
    this.#healthCheck();

    const validPort = validatePort(port, 'Port', false);
    const resolvedAddress = address ?? '';
    validateString(resolvedAddress, 'address');

    if (this.#connectState !== CONNECT_STATE_DISCONNECTED) {
      throw new ERR_SOCKET_DGRAM_IS_CONNECTED();
    }

    if (this.#bindState === BIND_STATE_BINDING) {
      throw new ERR_SOCKET_ALREADY_BOUND();
    }

    const defaultAddr = this.#family === 6 ? LOOPBACK_IPV6 : LOOPBACK_IPV4;
    const targetAddr = resolvedAddress === '' ? defaultAddr : resolvedAddress;
    const ipVer = isIP(targetAddr);
    if (ipVer === 0) {
      throw new ERR_INVALID_ARG_VALUE(
        'address',
        resolvedAddress,
        'must be a numeric IP address; connectSync does not perform DNS resolution'
      );
    }
    if (ipVer !== this.#family) {
      throw new SocketErrnoException(
        'EINVAL',
        'connect',
        targetAddr,
        validPort
      );
    }
    if (checkBlockList(this.#sendBlockList, targetAddr)) {
      throw new ERR_IP_BLOCKED(targetAddr);
    }

    if (this.#bindState === BIND_STATE_UNBOUND) {
      const defaultBindAddr =
        this.#family === 6 ? DEFAULT_IPV6_ADDR : DEFAULT_IPV4_ADDR;
      const bindErr = this.#completeBind(defaultBindAddr, 0, true);
      if (bindErr !== null) {
        throw bindErr;
      }
      nextTick(() => {
        if (!this.#isSocketClosed()) {
          this.emit('listening');
        }
      });
    }

    const epoch = ++this.#connectEpoch;
    const canonicalTarget =
      ipVer === 6 ? canonicalizeIpAddress(targetAddr) : targetAddr;
    const target = formatTarget(canonicalTarget, validPort, this.#family);
    const inbound = this.#inboundFlows.get(target);
    if (inbound === undefined || inbound.closed) {
      try {
        this.#openOutboundFlow(target, canonicalTarget, validPort, true);
      } catch (e) {
        throw mapPlatformError(
          undefined,
          'connect',
          canonicalTarget,
          validPort,
          e
        );
      }
    }

    this.#connectedPeer = {
      address: canonicalTarget,
      family: this.#familyName,
      port: validPort,
    };
    this.#connectState = CONNECT_STATE_CONNECTED;
    this.#assignConnectedLocalAddress(canonicalTarget);

    nextTick(() => {
      if (!this.#isSocketClosed() && this.#connectEpoch === epoch) {
        this.emit('connect');
      }
    });
  }

  connect(
    port: number,
    address?: string | ConnectCallback,
    callback?: ConnectCallback
  ): void {
    const validPort = validatePort(port, 'Port', false);
    let resolvedAddress: string;
    let cb: ConnectCallback | undefined = callback;
    if (typeof address === 'function') {
      cb = address;
      resolvedAddress = '';
    } else if (address === undefined) {
      resolvedAddress = '';
    } else {
      resolvedAddress = address;
    }

    validateString(resolvedAddress, 'address');

    if (this.#connectState !== CONNECT_STATE_DISCONNECTED) {
      throw new ERR_SOCKET_DGRAM_IS_CONNECTED();
    }

    this.#healthCheck();

    this.#connectState = CONNECT_STATE_CONNECTING;

    if (this.#bindState === BIND_STATE_UNBOUND) {
      this.#bindInternal({ port: 0, exclusive: true }, undefined, null, true);
    }

    if (this.#bindState !== BIND_STATE_BOUND) {
      this.#enqueue(() => {
        this.#doConnect(validPort, resolvedAddress, cb);
      });
      return;
    }

    this.#doConnect(validPort, resolvedAddress, cb);
  }

  #doConnect(
    port: number,
    address: string,
    callback: ConnectCallback | undefined
  ): void {
    if (this.#closed) return;

    const epoch = ++this.#connectEpoch;
    const defaultAddr = this.#family === 6 ? LOOPBACK_IPV6 : LOOPBACK_IPV4;

    const failConnect = (err: Error): void => {
      if (this.#connectEpoch !== epoch) return;
      this.#connectState = CONNECT_STATE_DISCONNECTED;
      if (callback !== undefined) {
        callback(err);
      } else {
        this.emit('error', err);
      }
    };

    this.#resolveAddress(address, defaultAddr, false, (err, resolvedHost) => {
      if (this.#isSocketClosed() || this.#connectEpoch !== epoch) return;

      if (err) {
        failConnect(err);
        return;
      }

      const ipVer = isIP(resolvedHost);
      if (ipVer !== 0 && ipVer !== this.#family) {
        failConnect(
          new SocketErrnoException('EINVAL', 'connect', resolvedHost, port)
        );
        return;
      }

      if (checkBlockList(this.#sendBlockList, resolvedHost)) {
        failConnect(new ERR_IP_BLOCKED(resolvedHost));
        return;
      }

      const canonicalHost =
        ipVer === 6 ? canonicalizeIpAddress(resolvedHost) : resolvedHost;
      const target = formatTarget(canonicalHost, port, this.#family);
      const inbound = this.#inboundFlows.get(target);
      if (inbound !== undefined && !inbound.closed) {
        this.#connectedPeer = {
          address: canonicalHost,
          family: this.#familyName,
          port,
        };
        this.#connectState = CONNECT_STATE_CONNECTED;
        this.#assignConnectedLocalAddress(canonicalHost);
        this.emit('connect');
        if (callback !== undefined) {
          callback();
        }
        return;
      }

      let handle: PlatformSocket;
      try {
        handle = inner.connect(target, { protocol: 'udp' });
      } catch (e) {
        failConnect(
          mapPlatformError(undefined, 'connect', canonicalHost, port, e)
        );
        return;
      }

      handle.opened.then(
        () => {
          if (this.#isSocketClosed() || this.#connectEpoch !== epoch) {
            void safeCloseHandle(handle);
            return;
          }

          const writer = handle.writable.getWriter();
          const flow: OutboundFlow = {
            key: target,
            handle,
            writer,
            peerAddress: canonicalHost,
            peerFamily: this.#familyName,
            peerPort: port,
            connectEpoch: epoch,
            pendingWrites: 0,
            closing: false,
          };

          this.#connectedFlow = flow;
          this.#connectedPeer = {
            address: canonicalHost,
            family: this.#familyName,
            port,
          };
          this.#connectState = CONNECT_STATE_CONNECTED;
          this.#assignConnectedLocalAddress(canonicalHost);

          this.#startOutboundReadLoop(flow);
          this.emit('connect');
          if (callback !== undefined) {
            callback();
          }
        },
        (openErr: unknown) => {
          void safeCloseHandle(handle);
          if (this.#isSocketClosed() || this.#connectEpoch !== epoch) return;
          failConnect(
            mapPlatformError(handle, 'connect', resolvedHost, port, openErr)
          );
        }
      );
    });
  }

  disconnect(): void {
    if (this.#connectState !== CONNECT_STATE_CONNECTED) {
      throw new ERR_SOCKET_DGRAM_NOT_CONNECTED();
    }

    this.#connectEpoch++;
    this.#connectState = CONNECT_STATE_DISCONNECTED;
    this.#connectedPeer = null;
    const flow = this.#connectedFlow;
    this.#connectedFlow = null;
    if (flow !== null) {
      void this.#closeOutboundFlow(flow);
    }
  }

  send(
    buffer: unknown,
    offset?: unknown,
    length?: unknown,
    port?: unknown,
    address?: unknown,
    callback?: unknown
  ): void {
    const connected = this.#connectState === CONNECT_STATE_CONNECTED;
    let data: unknown = buffer;
    let resolvedPort: unknown = port;
    let resolvedAddress: unknown = address;
    let resolvedCallback: unknown = callback;

    if (!connected) {
      if (
        resolvedAddress ||
        (resolvedPort && typeof resolvedPort !== 'function')
      ) {
        data = sliceBuffer(buffer, offset, length);
      } else {
        resolvedCallback = resolvedPort;
        resolvedPort = offset;
        resolvedAddress = length;
      }
    } else {
      if (typeof length === 'number') {
        data = sliceBuffer(buffer, offset, length);
        if (typeof resolvedPort === 'function') {
          resolvedCallback = resolvedPort;
          resolvedPort = null;
        }
      } else {
        resolvedCallback = offset;
      }

      if (resolvedPort || resolvedAddress) {
        throw new ERR_SOCKET_DGRAM_IS_CONNECTED();
      }
    }

    let list: Uint8Array[];
    if (!Array.isArray(data)) {
      if (typeof data === 'string') {
        list = [Buffer.from(data)];
      } else if (!isArrayBufferView(data)) {
        throw new ERR_INVALID_ARG_TYPE(
          'buffer',
          ['Buffer', 'TypedArray', 'DataView', 'string'],
          data
        );
      } else {
        list = [new Uint8Array(data.buffer, data.byteOffset, data.byteLength)];
      }
    } else {
      const fixed = fixBufferList(data);
      if (fixed === null) {
        throw new ERR_INVALID_ARG_TYPE(
          'buffer list arguments',
          ['Buffer', 'TypedArray', 'DataView', 'string'],
          data
        );
      }
      list = fixed;
    }

    let validPort = 0;
    if (!connected) {
      validPort = validatePort(resolvedPort, 'Port', false);
    }

    let cb: SendCallback | undefined = isSendCallback(resolvedCallback)
      ? resolvedCallback
      : undefined;

    let destAddr: string | undefined;
    if (isSendCallback(resolvedAddress)) {
      cb = resolvedAddress;
    } else if (resolvedAddress != null) {
      validateString(resolvedAddress, 'address');
      destAddr = resolvedAddress;
    }

    this.#healthCheck();

    if (this.#bindState === BIND_STATE_UNBOUND) {
      this.#bindInternal({ port: 0, exclusive: true }, undefined, null, true);
    }

    const packet = concatDatagram(list);

    if (this.#bindState !== BIND_STATE_BOUND) {
      this.#enqueue(() => {
        if (this.#isSocketClosed()) return;
        if (this.#connectState === CONNECT_STATE_CONNECTED) {
          this.#doSendConnected(packet, cb);
        } else {
          this.#resolveAndSendUnconnected(packet, validPort, destAddr, cb);
        }
      });
      return;
    }

    if (connected) {
      this.#doSendConnected(packet, cb);
    } else {
      this.#resolveAndSendUnconnected(packet, validPort, destAddr, cb);
    }
  }

  sendto(
    buffer: unknown,
    offset: number,
    length: number,
    port: number,
    address: string,
    callback?: SendCallback
  ): void {
    validateNumber(offset, 'offset');
    validateNumber(length, 'length');
    validateNumber(port, 'port');
    validateString(address, 'address');

    this.send(buffer, offset, length, port, address, callback);
  }

  #reportSendError(err: Error, callback: SendCallback | undefined): void {
    if (callback !== undefined) {
      callback(err);
    } else {
      this.emit('error', err);
    }
  }

  #openOutboundFlow(
    key: string,
    peerAddress: string,
    peerPort: number,
    isConnectedFlow: boolean
  ): OutboundFlow {
    if (!isConnectedFlow) {
      this.#evictIdleOutboundFlowIfNeeded();
    }
    const handle = inner.connect(key, { protocol: 'udp' });
    const flow: OutboundFlow = {
      key,
      handle,
      writer: handle.writable.getWriter(),
      peerAddress,
      peerFamily: this.#familyName,
      peerPort,
      connectEpoch: isConnectedFlow ? this.#connectEpoch : 0,
      pendingWrites: 0,
      closing: false,
    };
    if (isConnectedFlow) {
      this.#connectedFlow = flow;
    } else {
      this.#outboundFlows.set(key, flow);
    }
    this.#startOutboundReadLoop(flow);
    return flow;
  }

  #doSendConnected(
    packet: Uint8Array,
    callback: SendCallback | undefined
  ): void {
    const peer = this.#connectedPeer;
    if (peer === null || this.#closed) return;

    if (checkBlockList(this.#sendBlockList, peer.address)) {
      const blockedErr = new ERR_IP_BLOCKED(peer.address);
      nextTick(() => {
        this.#failSend(blockedErr, callback);
      });
      return;
    }

    const target = formatTarget(peer.address, peer.port, this.#family);
    // If this socket has an active inbound UDP flow from the connected peer,
    // reply on that flow so the packet leaves from our listening port.
    const inbound = this.#inboundFlows.get(target);
    if (inbound !== undefined && !inbound.closed) {
      this.#writeToInboundFlow(inbound, packet, callback);
      return;
    }

    let flow = this.#connectedFlow;
    let reused = true;
    if (
      flow === null ||
      flow.closing ||
      !inner.isOwnedByCurrentIoContext(flow.handle)
    ) {
      reused = false;
      // Re-open the underlying connected flow if a previous write error (such
      // as EMSGSIZE) errored the platform WritableStream or the cached flow
      // belongs to another request's IoContext.
      try {
        flow = this.#openOutboundFlow(target, peer.address, peer.port, true);
      } catch (e) {
        const mapped = mapPlatformError(
          undefined,
          'send',
          peer.address,
          peer.port,
          e
        );
        nextTick(() => {
          this.#reportSendError(mapped, callback);
        });
        return;
      }
    }

    this.#writeToOutboundFlow(
      flow,
      packet,
      callback,
      true,
      reused,
      this.#connectEpoch
    );
  }

  #resolveAndSendUnconnected(
    packet: Uint8Array,
    port: number,
    address: string | undefined,
    callback: SendCallback | undefined
  ): void {
    const defaultAddr = this.#family === 6 ? LOOPBACK_IPV6 : LOOPBACK_IPV4;

    this.#resolveAddress(address, defaultAddr, false, (err, resolvedHost) => {
      if (this.#isSocketClosed()) return;

      if (err) {
        this.#reportSendError(err, callback);
        return;
      }

      const ipVer = isIP(resolvedHost);
      if (ipVer !== 0 && ipVer !== this.#family) {
        this.#reportSendError(
          new SocketErrnoException('EINVAL', 'send', resolvedHost, port),
          callback
        );
        return;
      }

      if (checkBlockList(this.#sendBlockList, resolvedHost)) {
        this.#reportSendError(new ERR_IP_BLOCKED(resolvedHost), callback);
        return;
      }

      const key = formatTarget(resolvedHost, port, this.#family);

      // If this socket received an inbound UDP flow from this peer, reply on
      // that flow so the peer receives the packet from our listening port.
      const inbound = this.#inboundFlows.get(key);
      if (inbound !== undefined && !inbound.closed) {
        this.#writeToInboundFlow(inbound, packet, callback);
        return;
      }

      let flow = this.#outboundFlows.get(key);
      let reused = true;
      if (
        flow === undefined ||
        flow.closing ||
        !inner.isOwnedByCurrentIoContext(flow.handle)
      ) {
        reused = false;
        try {
          flow = this.#openOutboundFlow(key, resolvedHost, port, false);
        } catch (e) {
          this.#reportSendError(
            mapPlatformError(undefined, 'send', resolvedHost, port, e),
            callback
          );
          return;
        }
      } else {
        // Refresh LRU order.
        this.#outboundFlows.delete(key);
        this.#outboundFlows.set(key, flow);
      }

      this.#writeToOutboundFlow(flow, packet, callback, false, reused, 0);
    });
  }

  #evictIdleOutboundFlowIfNeeded(): void {
    if (this.#outboundFlows.size < MAX_OUTBOUND_FLOWS) return;
    // First drop cache entries owned by other IoContexts (finished requests,
    // or overlapping requests whose read loops remain alive independently)
    // without marking them closing.
    for (const [key, candidate] of this.#outboundFlows) {
      if (!inner.isOwnedByCurrentIoContext(candidate.handle)) {
        this.#outboundFlows.delete(key);
        if (this.#outboundFlows.size < MAX_OUTBOUND_FLOWS) return;
      }
    }
    for (const [key, candidate] of this.#outboundFlows) {
      if (candidate.pendingWrites === 0) {
        this.#outboundFlows.delete(key);
        void this.#closeOutboundFlow(candidate);
        if (this.#outboundFlows.size < MAX_OUTBOUND_FLOWS) return;
      }
    }
  }

  #failSend(err: Error, callback: SendCallback | undefined): void {
    if (!this.#isSocketClosed()) {
      this.#reportSendError(err, callback);
    } else if (callback !== undefined) {
      callback(err);
    }
  }

  #trackedWrite(
    writer: WritableStreamDefaultWriter<ArrayBufferView | string>,
    packet: Uint8Array,
    onSettled: () => void,
    onFulfilled: (byteLength: number) => void,
    onRejected: (err: unknown) => void
  ): void {
    const byteLength = packet.byteLength;
    this.#sendQueueSize += byteLength;
    this.#sendQueueCount += 1;

    let writePromise: Promise<void>;
    try {
      writePromise = writer.write(packet);
    } catch (syncErr) {
      writePromise = Promise.reject(
        syncErr instanceof Error ? syncErr : new Error(String(syncErr))
      );
    }

    writePromise.then(
      () => {
        this.#sendQueueSize -= byteLength;
        this.#sendQueueCount -= 1;
        onSettled();
        onFulfilled(byteLength);
      },
      (writeErr: unknown) => {
        this.#sendQueueSize -= byteLength;
        this.#sendQueueCount -= 1;
        onSettled();
        onRejected(writeErr);
      }
    );
  }

  #writeToOutboundFlow(
    flow: OutboundFlow,
    packet: Uint8Array,
    callback: SendCallback | undefined,
    isConnectedFlow: boolean,
    canRetry: boolean,
    connectEpoch: number
  ): void {
    flow.pendingWrites += 1;
    this.#trackedWrite(
      flow.writer,
      packet,
      () => {
        flow.pendingWrites -= 1;
      },
      (byteLength) => {
        if (callback !== undefined) {
          callback(null, byteLength);
        }
      },
      (writeErr: unknown) => {
        // A rejected write errors the platform WritableStream, so discard this
        // flow; future sends on this dgram.Socket will open a fresh one.
        if (isConnectedFlow) {
          if (this.#connectedFlow === flow) {
            this.#connectedFlow = null;
          }
        } else if (this.#outboundFlows.get(flow.key) === flow) {
          this.#outboundFlows.delete(flow.key);
        }
        void this.#closeOutboundFlow(flow);

        // If a reused cached flow failed (for example because it was opened in
        // an earlier request's IoContext or its transport closed while idle),
        // reopen it in the current request and retry once.
        if (
          canRetry &&
          !isPayloadTooLargeError(writeErr) &&
          !this.#isSocketClosed() &&
          (!isConnectedFlow ||
            (this.#connectState === CONNECT_STATE_CONNECTED &&
              this.#connectEpoch === connectEpoch))
        ) {
          // Reuse a live replacement flow if a concurrent rejection already
          // reopened this slot, avoiding duplicate flows and source ports.
          const existing = isConnectedFlow
            ? this.#connectedFlow
            : this.#outboundFlows.get(flow.key);
          let fresh: OutboundFlow;
          if (
            existing !== null &&
            existing !== undefined &&
            existing !== flow &&
            !existing.closing &&
            inner.isOwnedByCurrentIoContext(existing.handle)
          ) {
            fresh = existing;
          } else {
            try {
              fresh = this.#openOutboundFlow(
                flow.key,
                flow.peerAddress,
                flow.peerPort,
                isConnectedFlow
              );
            } catch (reopenErr) {
              this.#reportSendError(
                mapPlatformError(
                  undefined,
                  'send',
                  flow.peerAddress,
                  flow.peerPort,
                  reopenErr
                ),
                callback
              );
              return;
            }
          }
          this.#writeToOutboundFlow(
            fresh,
            packet,
            callback,
            isConnectedFlow,
            false,
            connectEpoch
          );
          return;
        }

        const mapped = mapPlatformError(
          flow.handle,
          'send',
          flow.peerAddress,
          flow.peerPort,
          writeErr
        );
        this.#failSend(mapped, callback);
      }
    );
  }

  #writeToInboundFlow(
    flow: InboundFlow,
    packet: Uint8Array,
    callback: SendCallback | undefined
  ): void {
    // Choose the payload limit by the peer's wire IP version so dual-stack
    // udp6 sockets replying to IPv4-mapped peers enforce the IPv4 limit.
    const isIpv4Peer =
      flow.peerFamily === 'IPv4' ||
      flow.peerAddress.toLowerCase().startsWith('::ffff:');
    const maxPayload = isIpv4Peer ? MAX_UDP_PAYLOAD_IPV4 : MAX_UDP_PAYLOAD_IPV6;
    if (packet.byteLength > maxPayload) {
      const err = new SocketErrnoException(
        'EMSGSIZE',
        'send',
        flow.peerAddress,
        flow.peerPort
      );
      nextTick(() => {
        this.#failSend(err, callback);
      });
      return;
    }

    // Refuse cross-request writes before touching flow.writer so another
    // request cannot error this flow's WritableStream or bypass its own
    // IoContext (e.g., a Durable Object output gate).
    if (!inner.isOwnedByCurrentIoContext(flow.handle)) {
      const crossCtxErr = new Error(
        'Cannot perform I/O on behalf of a different request. I/O objects ' +
          '(such as streams, request/response bodies, and others) created in ' +
          "the context of one request cannot be accessed from a different request's handler."
      );
      nextTick(() => {
        this.#failSend(crossCtxErr, callback);
      });
      return;
    }

    this.#trackedWrite(
      flow.writer,
      packet,
      () => {},
      (byteLength) => {
        if (callback !== undefined) {
          callback(null, byteLength);
        }
      },
      (writeErr: unknown) => {
        const mapped = mapPlatformError(
          undefined,
          'send',
          flow.peerAddress,
          flow.peerPort,
          writeErr
        );
        // A rejected write errors the platform WritableStream, so stop routing
        // replies to this writer; keep the inbound read loop alive in
        // #activeInboundFlows so incoming datagrams are not disrupted.
        if (this.#inboundFlows.get(flow.key) === flow) {
          this.#inboundFlows.delete(flow.key);
        }
        this.#failSend(mapped, callback);
      }
    );
  }

  #dispatchMessage(msg: Buffer, rinfo: RemoteInfo): void {
    try {
      this.emit('message', msg, rinfo);
    } catch (err) {
      // Surface listener errors as uncaught exceptions without killing the read pump.
      queueMicrotask(() => {
        throw err;
      });
    }
  }

  #startOutboundReadLoop(flow: OutboundFlow): void {
    const reader = flow.handle.readable.getReader();

    const pump = async (): Promise<void> => {
      try {
        for (;;) {
          let readResult: ReadableStreamReadResult<Uint8Array>;
          try {
            readResult = await reader.read();
          } catch {
            // Closing or setup failure cancels/errors the reader; setup errors are
            // surfaced through connect()/send().
            break;
          }
          if (readResult.done || flow.closing || this.#isSocketClosed()) break;
          if (flow.connectEpoch !== 0) {
            // Accept replies on any flow from the current connect epoch
            // matching #connectedPeer (e.g. overlapping requests on a shared
            // connected socket), and stop once disconnected or reconnected.
            if (
              this.#connectState !== CONNECT_STATE_CONNECTED ||
              flow.connectEpoch !== this.#connectEpoch ||
              this.#connectedPeer === null ||
              this.#connectedPeer.address !== flow.peerAddress ||
              this.#connectedPeer.port !== flow.peerPort
            ) {
              break;
            }
          } else if (this.#connectState === CONNECT_STATE_CONNECTED) {
            // While connected, drop datagrams from cached unconnected flows
            // without tearing down their read loops so they remain usable
            // after disconnect().
            continue;
          }
          if (checkBlockList(this.#receiveBlockList, flow.peerAddress)) {
            continue;
          }
          const value = readResult.value;
          const msg = Buffer.from(
            value.buffer,
            value.byteOffset,
            value.byteLength
          );
          const rinfo: RemoteInfo = {
            address: flow.peerAddress,
            family: flow.peerFamily,
            port: flow.peerPort,
            size: msg.byteLength,
          };
          this.#dispatchMessage(msg, rinfo);
        }
      } finally {
        if (this.#connectedFlow === flow) {
          this.#connectedFlow = null;
        } else if (this.#outboundFlows.get(flow.key) === flow) {
          this.#outboundFlows.delete(flow.key);
        }
        try {
          reader.releaseLock();
        } catch {
          // Ignore release failures during teardown.
        }
      }
    };

    void pump();
  }

  async #onInboundFlow(handle: InboundSocket): Promise<void> {
    const info = await handle.opened;
    if (this.#isSocketClosed() || this.#bindState !== BIND_STATE_BOUND) {
      await safeCloseHandle(handle);
      return;
    }

    const parsed = parseAuthority(info.remoteAddress);
    let peerAddress = parsed?.address ?? GATEWAY_ADDRESS;
    let peerFamily: 'IPv4' | 'IPv6' = parsed?.family ?? 'IPv4';
    const peerPort = parsed?.port ?? udpPorts.ephemeral();

    // Dual-stack wildcard listeners (`*:port` / `[::]:port`) report IPv4 peers
    // as IPv4-mapped IPv6 addresses (`::ffff:a.b.c.d`); unwrap them before
    // checking socket family so udp4 servers accept IPv4 peers and udp6 servers
    // apply ipv6Only consistently.
    if (
      peerFamily === 'IPv6' &&
      peerAddress.toLowerCase().startsWith('::ffff:')
    ) {
      const v4 = peerAddress.slice(7);
      if (isIP(v4) === 4) {
        peerAddress = v4;
        peerFamily = 'IPv4';
      }
    }

    if (this.#family === 6 && peerFamily === 'IPv4') {
      if (this.#ipv6Only) {
        await safeCloseHandle(handle);
        return;
      }
      peerAddress = `::ffff:${peerAddress}`;
      peerFamily = 'IPv6';
    } else if (this.#family === 4 && peerFamily === 'IPv6') {
      await safeCloseHandle(handle);
      return;
    }

    if (peerFamily === 'IPv6') {
      peerAddress = canonicalizeIpAddress(peerAddress);
    }

    const key = formatTarget(peerAddress, peerPort, this.#family);
    const writer = handle.writable.getWriter();
    const reader = handle.readable.getReader();

    let wakeReader: (() => void) | null = null;
    const flow: InboundFlow = {
      key,
      handle,
      writer,
      peerAddress,
      peerFamily,
      peerPort,
      signalClose: (): void => {
        flow.closed = true;
        const wake = wakeReader;
        wakeReader = null;
        wake?.();
      },
      closed: false,
    };

    this.#activeInboundFlows.add(flow);
    this.#inboundFlows.set(key, flow);

    const kClosedSentinel: unique symbol = Symbol('closed');
    try {
      for (;;) {
        let result:
          ReadableStreamReadResult<Uint8Array> | typeof kClosedSentinel;
        try {
          result = await new Promise<
            ReadableStreamReadResult<Uint8Array> | typeof kClosedSentinel
          >((resolve, reject) => {
            if (flow.closed || this.#isSocketClosed()) {
              resolve(kClosedSentinel);
              return;
            }
            wakeReader = (): void => {
              resolve(kClosedSentinel);
            };
            reader.read().then(
              (r) => {
                wakeReader = null;
                resolve(r);
              },
              (e: unknown) => {
                wakeReader = null;
                reject(e instanceof Error ? e : new Error(String(e)));
              }
            );
          });
        } catch {
          // Flow closed or aborted.
          break;
        }
        if (
          result === kClosedSentinel ||
          flow.closed ||
          this.#isSocketClosed()
        ) {
          break;
        }
        if (result.done) {
          break;
        }
        let effectivePort = peerPort;
        if (this.#connectState === CONNECT_STATE_CONNECTED) {
          const isSelfLoopback =
            this.#isSelfConnected() &&
            this.#connectedPeer?.address === peerAddress;
          if (isSelfLoopback) {
            effectivePort = this.#boundAddress?.port ?? peerPort;
          } else if (
            this.#connectedPeer?.address !== peerAddress ||
            this.#connectedPeer.port !== peerPort
          ) {
            continue;
          }
        }
        if (checkBlockList(this.#receiveBlockList, peerAddress)) {
          continue;
        }
        const value = result.value;
        const msg = Buffer.from(
          value.buffer,
          value.byteOffset,
          value.byteLength
        );
        const rinfo: RemoteInfo = {
          address: peerAddress,
          family: peerFamily,
          port: effectivePort,
          size: msg.byteLength,
        };
        this.#dispatchMessage(msg, rinfo);
      }
    } finally {
      wakeReader = null;
      flow.closed = true;
      this.#activeInboundFlows.delete(flow);
      if (this.#inboundFlows.get(key) === flow) {
        this.#inboundFlows.delete(key);
      }
      if (inner.isOwnedByCurrentIoContext(handle)) {
        try {
          await reader.cancel();
        } catch {
          // Ignore.
        }
        try {
          reader.releaseLock();
        } catch {
          // Ignore.
        }
        try {
          writer.releaseLock();
        } catch {
          // Ignore.
        }
        await safeCloseHandle(handle);
      }
    }
  }

  #closeOutboundFlow(flow: OutboundFlow): Promise<void> {
    if (flow.closing) return Promise.resolve();
    flow.closing = true;
    if (!inner.isOwnedByCurrentIoContext(flow.handle)) {
      return Promise.resolve();
    }
    try {
      flow.writer.releaseLock();
    } catch {
      // Ignore if a write is in flight; handle.close() drains queued writes.
    }
    return safeCloseHandle(flow.handle);
  }

  close(callback?: () => void): this {
    if (typeof callback === 'function') {
      this.on('close', callback);
    }

    if (this.#queue !== undefined) {
      this.#closeQueued = true;
      this.#queue.push(() => {
        if (!this.#isSocketClosed()) {
          this.close();
        }
      });
      return this;
    }

    this.#healthCheck();
    this.#closed = true;
    this.#connectEpoch++;
    this.#connectState = CONNECT_STATE_DISCONNECTED;
    this.#connectedPeer = null;

    if (this.#boundPortReserved && this.#boundAddress !== null) {
      if (this.#handlerRegistered) {
        udpPorts.clearHandler(this.#boundAddress.port, this.#inboundHandler);
        this.#handlerRegistered = false;
      }
      udpPorts.unregister(this);
      udpPorts.release(this.#boundAddress.port);
      this.#boundPortReserved = false;
    }
    this.#boundAddress = null;
    this.#bindState = BIND_STATE_UNBOUND;

    const closePromises: Promise<void>[] = [];
    if (this.#connectedFlow !== null) {
      closePromises.push(this.#closeOutboundFlow(this.#connectedFlow));
      this.#connectedFlow = null;
    }
    for (const flow of this.#outboundFlows.values()) {
      closePromises.push(this.#closeOutboundFlow(flow));
    }
    this.#outboundFlows.clear();

    const inboundFlows = [...this.#activeInboundFlows];
    this.#activeInboundFlows.clear();
    this.#inboundFlows.clear();

    if (closePromises.length === 0) {
      for (const flow of inboundFlows) {
        flow.signalClose();
      }
      nextTick(() => {
        this.emit('close');
      });
    } else {
      void Promise.allSettled(closePromises).then(() => {
        for (const flow of inboundFlows) {
          flow.signalClose();
        }
        this.emit('close');
      });
    }

    return this;
  }

  async [Symbol.asyncDispose](): Promise<void> {
    if (this.#closed) {
      return;
    }
    // eslint-disable-next-line @typescript-eslint/no-invalid-void-type
    const { promise, resolve } = Promise.withResolvers<void>();
    this.close(() => {
      resolve();
    });
    await promise;
  }

  address(): AddressInfo {
    this.#healthCheck();
    if (this.#boundAddress === null) {
      throw new SocketErrnoException('EBADF', 'getsockname');
    }
    return { ...this.#boundAddress };
  }

  remoteAddress(): AddressInfo {
    this.#healthCheck();
    if (
      this.#connectState !== CONNECT_STATE_CONNECTED ||
      this.#connectedPeer === null
    ) {
      throw new ERR_SOCKET_DGRAM_NOT_CONNECTED();
    }
    return { ...this.#connectedPeer };
  }

  #checkBufferSize(size: unknown, syscall: string): number {
    this.#healthCheck();
    if (
      typeof size !== 'number' ||
      !Number.isInteger(size) ||
      size < 0 ||
      size > 0xffffffff
    ) {
      throw new ERR_SOCKET_BAD_BUFFER_SIZE();
    }
    if (this.#bindState !== BIND_STATE_BOUND) {
      throw new ERR_SOCKET_BUFFER_SIZE(syscall, 'EBADF');
    }
    return size >>> 0;
  }

  setRecvBufferSize(size: number): void {
    const validated = this.#checkBufferSize(size, 'uv_recv_buffer_size');
    if (validated > 0) {
      this.#recvBufferSize = validated;
    }
  }

  setSendBufferSize(size: number): void {
    const validated = this.#checkBufferSize(size, 'uv_send_buffer_size');
    if (validated > 0) {
      this.#sendBufferSize = validated;
    }
  }

  getRecvBufferSize(): number {
    this.#checkBufferSize(0, 'uv_recv_buffer_size');
    return this.#recvBufferSize;
  }

  getSendBufferSize(): number {
    this.#checkBufferSize(0, 'uv_send_buffer_size');
    return this.#sendBufferSize;
  }

  getSendQueueSize(): number {
    this.#healthCheck();
    return this.#sendQueueSize;
  }

  getSendQueueCount(): number {
    this.#healthCheck();
    return this.#sendQueueCount;
  }

  setBroadcast(_flag: boolean): void {
    this.#healthCheck();
    if (this.#bindState !== BIND_STATE_BOUND) {
      throw new SocketErrnoException('EBADF', 'setBroadcast');
    }
  }

  setTTL(ttl: number): number {
    validateNumber(ttl, 'ttl');
    this.#healthCheck();
    if (this.#bindState !== BIND_STATE_BOUND) {
      throw new SocketErrnoException('EBADF', 'setTTL');
    }
    if (ttl < 1 || ttl > 255) {
      throw new SocketErrnoException('EINVAL', 'setTTL');
    }
    return ttl;
  }

  setMulticastTTL(ttl: number): number {
    validateNumber(ttl, 'ttl');
    this.#healthCheck();
    if (this.#bindState !== BIND_STATE_BOUND) {
      throw new SocketErrnoException('EBADF', 'setMulticastTTL');
    }
    if (ttl < 0 || ttl > 255) {
      throw new SocketErrnoException('EINVAL', 'setMulticastTTL');
    }
    return ttl;
  }

  setMulticastLoopback(flag: boolean): boolean {
    this.#healthCheck();
    if (this.#bindState !== BIND_STATE_BOUND) {
      throw new SocketErrnoException('EBADF', 'setMulticastLoopback');
    }
    return flag;
  }

  setMulticastInterface(interfaceAddress: string): void {
    this.#healthCheck();
    validateString(interfaceAddress, 'interfaceAddress');
    if (this.#bindState !== BIND_STATE_BOUND) {
      throw new SocketErrnoException('EBADF', 'setMulticastInterface');
    }
    throw new ERR_METHOD_NOT_IMPLEMENTED('setMulticastInterface');
  }

  addMembership(multicastAddress: string, _interfaceAddress?: string): void {
    this.#healthCheck();
    if (!multicastAddress) {
      throw new ERR_MISSING_ARGS('multicastAddress');
    }
    throw new ERR_METHOD_NOT_IMPLEMENTED('addMembership');
  }

  dropMembership(multicastAddress: string, _interfaceAddress?: string): void {
    this.#healthCheck();
    if (!multicastAddress) {
      throw new ERR_MISSING_ARGS('multicastAddress');
    }
    throw new ERR_METHOD_NOT_IMPLEMENTED('dropMembership');
  }

  addSourceSpecificMembership(
    sourceAddress: string,
    groupAddress: string,
    _interfaceAddress?: string
  ): void {
    this.#healthCheck();
    validateString(sourceAddress, 'sourceAddress');
    validateString(groupAddress, 'groupAddress');
    throw new ERR_METHOD_NOT_IMPLEMENTED('addSourceSpecificMembership');
  }

  dropSourceSpecificMembership(
    sourceAddress: string,
    groupAddress: string,
    _interfaceAddress?: string
  ): void {
    this.#healthCheck();
    validateString(sourceAddress, 'sourceAddress');
    validateString(groupAddress, 'groupAddress');
    throw new ERR_METHOD_NOT_IMPLEMENTED('dropSourceSpecificMembership');
  }

  ref(): this {
    return this;
  }

  unref(): this {
    return this;
  }
}

export function createSocket(
  type: SocketType | ExtendedSocketOptions | null,
  listener?: (msg: Buffer, rinfo: RemoteInfo) => void
): Socket {
  return new Socket(type, listener);
}
