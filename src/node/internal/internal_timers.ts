// Copyright (c) 2017-2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Adapted from Node.js. Copyright Joyent, Inc. and other Node contributors.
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

import { default as timersUtil } from 'node-internal:timers';
import processImpl from 'node-internal:process';
import type * as Validators from 'node-internal:validators';
import type * as InternalProcess from 'node-internal:internal_process';

// This module is loaded for every worker with enable_nodejs_global_timers, so it avoids a
// static import of node-internal:validators, whose module graph is large. The validators are
// loaded only to build the error for an invalid callback.
let validators: typeof Validators | undefined;
function validateCallback(
  value: unknown
): asserts value is (...args: unknown[]) => unknown {
  if (typeof value !== 'function') {
    // Allowed specifiers are allowlisted in src/workerd/api/node/process.c++.
    validators ??= processImpl.getInternalModule(
      'node-internal:validators'
    ) as typeof Validators;
    const loaded: typeof Validators = validators;
    loaded.validateFunction(value, 'callback');
  }
}

// The largest delay Node.js honours; a larger one, or Infinity, fires after 1 ms.
const TIMEOUT_MAX = 2 ** 31 - 1;

let internalProcess: typeof InternalProcess | undefined;
function emitTimeoutOverflowWarning(after: number): void {
  // Only the newer process version compat adds process.emitWarning support. The module is
  // loaded here rather than imported for the same reason as validators above.
  if (!Cloudflare.compatibilityFlags['enable_nodejs_process_v2']) return;
  // Allowed specifiers are allowlisted in src/workerd/api/node/process.c++.
  internalProcess ??= processImpl.getInternalModule(
    'node-internal:internal_process'
  ) as typeof InternalProcess;
  internalProcess.emitWarning(
    `${after} does not fit into a 32-bit signed integer.\n` +
      'Timeout duration was set to 1.',
    'TimeoutOverflowWarning'
  );
}

// Capture original global timer functions at module load time, before they might be
// overridden by the enable_nodejs_global_timers compat flag. This avoids circular
// dependency issues when our setTimeout/setInterval return Timeout objects.
// Cast to number-returning functions since we know we're capturing the original
// implementations before any override.
const originalSetTimeout = globalThis.setTimeout.bind(globalThis) as (
  callback: (...args: unknown[]) => unknown,
  ms?: number,
  ...args: unknown[]
) => number;
const originalSetInterval = globalThis.setInterval.bind(globalThis) as (
  callback: (...args: unknown[]) => unknown,
  ms?: number,
  ...args: unknown[]
) => number;
const originalClearTimeout = globalThis.clearTimeout.bind(globalThis) as (
  id?: number
) => void;
const originalClearInterval = globalThis.clearInterval.bind(globalThis) as (
  id?: number
) => void;

let clearTimeoutImpl: (obj: Timeout) => void;

export class Timeout {
  #timer: number;
  #callback: (...args: unknown[]) => unknown;
  #after: number;
  #args: unknown[];
  #isRepeat: boolean;
  #isRefed: boolean;

  constructor(
    callback: (...args: unknown[]) => unknown,
    after: number = 1,
    args: unknown[] = [],
    isRepeat: boolean = false,
    isRefed: boolean = false
  ) {
    this.#callback = callback;
    // Left it as multiply by 1 due to make the behavior as similar to Node.js
    // as possible.
    this.#after = after * 1;
    if (this.#after > TIMEOUT_MAX) {
      emitTimeoutOverflowWarning(this.#after);
      this.#after = 1;
    }
    this.#args = args;
    this.#isRepeat = isRepeat;
    this.#isRefed = isRefed;
    this.#timer = this.#constructTimer();
  }

  #constructTimer(): number {
    this.#timer = this.#isRepeat
      ? originalSetInterval(this.#callback, this.#after, ...this.#args)
      : originalSetTimeout(this.#callback, this.#after, ...this.#args);
    return this.#timer;
  }

  #clearTimeout(): void {
    if (this.#isRepeat) {
      originalClearInterval(this.#timer);
    } else {
      originalClearTimeout(this.#timer);
    }
  }

  refresh(): this {
    this.#clearTimeout();
    this.#constructTimer();
    return this;
  }

  unref(): this {
    // Intentionally left as no-op.
    this.#isRefed = false;
    return this;
  }

  ref(): this {
    // Intentionally left as no-op.
    this.#isRefed = true;
    return this;
  }

  hasRef(): boolean {
    return this.#isRefed;
  }

  close(): this {
    this.#clearTimeout();
    return this;
  }

  [Symbol.dispose](): void {
    this.#clearTimeout();
  }

  [Symbol.toPrimitive](): number {
    return this.#timer;
  }

  static {
    clearTimeoutImpl = (obj: Timeout): void => {
      obj.#clearTimeout();
    };
  }
}

export function setTimeout<TArgs extends unknown[]>(
  callback: (...args: TArgs) => unknown,
  delay?: number,
  ...args: TArgs
): Timeout {
  validateCallback(callback);

  return new Timeout(
    callback,
    delay,
    args,
    /* isRepeat */ false,
    /* isRefed */ true
  );
}

export function clearTimeout(
  timer: Timeout | string | number | undefined
): void {
  if (timer instanceof Timeout) {
    clearTimeoutImpl(timer);
  } else if (typeof timer === 'number') {
    originalClearTimeout(timer);
  }
}

export function setImmediate(
  ...args: Parameters<typeof timersUtil.setImmediate>
): ReturnType<typeof timersUtil.setImmediate> {
  return timersUtil.setImmediate(...args);
}

export function clearImmediate(
  ...args: Parameters<typeof timersUtil.clearImmediate>
): void {
  timersUtil.clearImmediate(...args);
}

export function setInterval<TArgs extends unknown[]>(
  callback: (...args: TArgs) => void,
  repeat?: number,
  ...args: TArgs
): Timeout {
  validateCallback(callback);
  return new Timeout(
    callback,
    repeat,
    args,
    /* isRepeat */ true,
    /* isRefed */ true
  );
}

export function clearInterval(
  timer: Timeout | string | number | undefined
): void {
  if (timer instanceof Timeout) {
    clearTimeoutImpl(timer);
  } else if (typeof timer === 'number') {
    originalClearInterval(timer);
  }
}

/**
 * @deprecated Please use timeout.refresh() instead.
 */
export function active(timer: Timeout | string | number | undefined): void {
  if (timer instanceof Timeout) {
    timer.refresh();
  }
}

/**
 * @deprecated Please use clearTimeout instead.
 */
export function unenroll(timer: unknown): void {
  if (timer instanceof Timeout) {
    clearTimeoutImpl(timer);
  } else if (typeof timer === 'number') {
    originalClearTimeout(timer);
  }
}

/**
 * @deprecated Please use setTimeout instead.
 */
export function enroll(_item: unknown, _msecs: number): void {
  throw new Error('Not implemented. Please use setTimeout() instead.');
}
