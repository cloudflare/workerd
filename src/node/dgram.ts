// Copyright (c) 2017-2022 Cloudflare, Inc.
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

import { validateObject, validateFunction } from 'node-internal:validators';
import { Buffer } from 'node-internal:internal_buffer';
import { EventEmitter } from 'node-internal:events';
import {
  Socket as RealSocket,
  createSocket as realCreateSocket,
} from 'node-internal:internal_dgram';

import type {
  SocketOptions,
  SocketType,
  RemoteInfo,
  Socket as DgramSocket,
} from 'node:dgram';

const udpEgressEnabled = !!Cloudflare.compatibilityFlags['udp_egress'];

type SocketClassType = typeof DgramSocket;

function StubSocket(
  this: SocketClassType,
  type?: SocketType | SocketOptions,
  callback?: (msg: Buffer, rinfo: RemoteInfo) => void
): SocketClassType {
  EventEmitter.call(this as unknown as EventEmitter);
  if (typeof type === 'string') {
    type = { type };
  }
  validateObject(type, 'type');
  if (callback !== undefined) {
    validateFunction(callback, 'callback');
  }
  return this;
}
Object.setPrototypeOf(StubSocket.prototype, EventEmitter.prototype);
Object.setPrototypeOf(StubSocket, EventEmitter);

function stubCreateSocket(
  type?: SocketType | SocketOptions,
  callback?: (msg: Buffer, rinfo: RemoteInfo) => void
): SocketClassType {
  // eslint-disable-next-line @typescript-eslint/no-explicit-any, @typescript-eslint/no-unsafe-call
  return new (StubSocket as any)(type, callback) as SocketClassType;
}

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.bind = function (
  this: SocketClassType,
  _1: unknown,
  _2: unknown,
  _3: unknown
): SocketClassType {
  return this;
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.connect = function (
  _1: unknown,
  _2: unknown,
  _3: unknown
): void {
  // no-op
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.disconnect = function (): void {
  // no-op
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.sendto = function (
  _1: unknown,
  _2: unknown,
  _3: unknown,
  _4: unknown,
  _5: unknown,
  _6: unknown
): void {
  // no-op
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.send = function (
  _1: unknown,
  _2: unknown,
  _3: unknown,
  _4: unknown,
  _5: unknown,
  _6: unknown
): void {
  // no-op
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.close = function (
  this: SocketClassType,
  _1: unknown
): SocketClassType {
  return this;
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype[Symbol.asyncDispose] = async function (): Promise<void> {
  // no-op
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.address = function (): object {
  return {};
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.remoteAddress = function (): object {
  return {};
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.setBroadcast = function (_: unknown): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.setTTL = function (_: unknown): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.setMulticastTTL = function (_: unknown): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.setMulticastLoopback = function (_: unknown): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.setMulticastInterface = function (_: unknown): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.addMembership = function (
  _1: unknown,
  _2: unknown
): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.dropMembership = function (
  _1: unknown,
  _2: unknown
): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.addSourceSpecificMembership = function (
  _1: unknown,
  _2: unknown,
  _3: unknown
): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.dropSourceSpecificMembership = function (
  _1: unknown,
  _2: unknown,
  _3: unknown
): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.ref = function (this: SocketClassType): SocketClassType {
  return this;
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.unref = function (this: SocketClassType): SocketClassType {
  return this;
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.setRecvBufferSize = function (_: number): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.setSendBufferSize = function (_: number): void {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.getRecvBufferSize = function (): number {
  return 0;
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.getSendBufferSize = function (): number {
  return 0;
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.getSendQueueSize = function (): number {
  return 0;
};

// eslint-disable-next-line @typescript-eslint/no-unsafe-member-access
StubSocket.prototype.getSendQueueCount = function (): number {
  return 0;
};

export const Socket = udpEgressEnabled ? RealSocket : StubSocket;
export const createSocket = udpEgressEnabled
  ? realCreateSocket
  : stubCreateSocket;

export default {
  createSocket,
  Socket,
};
