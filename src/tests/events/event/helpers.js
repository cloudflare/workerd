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

// JSG's TypeError for a constructor called without `new`.
export function calledWithoutNew(name) {
  return {
    name: 'TypeError',
    message:
      `Failed to construct '${name}': Please use the 'new' operator, ` +
      'this object constructor cannot be called as a function.',
  };
}

// Event's attributes, in the order JSG registers them, which is the order
// of Event.prototype's own keys.
export const kAttributes = [
  'type',
  'eventPhase',
  'composed',
  'bubbles',
  'cancelable',
  'defaultPrevented',
  'returnValue',
  'currentTarget',
  'target',
  'srcElement',
  'timeStamp',
  'isTrusted',
  'cancelBubble',
];
