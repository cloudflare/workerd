// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Shared by more than one behavior module.

// A property descriptor's attributes as a short string: its kind ('data'
// or 'accessor'), then w, e and c for writable, enumerable and
// configurable.
export function attributes(descriptor) {
  return [
    'value' in descriptor ? 'data' : 'accessor',
    descriptor.writable ? 'w' : '',
    descriptor.enumerable ? 'e' : '',
    descriptor.configurable ? 'c' : '',
  ].join('');
}

// JSG's TypeError for a member called on a receiver of the wrong type.
export const illegalInvocation = {
  name: 'TypeError',
  message:
    'Illegal invocation: function called with incorrect `this` reference. ' +
    'See https://developers.cloudflare.com/workers/observability/errors/' +
    '#illegal-invocation-errors for details.',
};

// JSG's TypeError for an argument of the wrong type.
export function wrongArgument(method, index, type) {
  return {
    name: 'TypeError',
    message: `Failed to execute '${method}' on 'EventTarget': parameter ${index} is not of type '${type}'.`,
  };
}

// The TypeError dispatchEvent() throws for anything but an event of its own
// implementation.
export const notAnEvent = wrongArgument('dispatchEvent', 1, 'Event');

// Counts calls, recording each one's receiver and event.
export function recorder() {
  const calls = [];
  const listener = function (event) {
    calls.push({ receiver: this, event });
  };
  return { calls, listener };
}
