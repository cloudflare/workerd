'use strict';

// What the runtime uses to make and abort signals under the TS_ABORT_SIGNAL
// autogate (api/js-abort-signal.c++): a frozen table, which C++ finds with
// tryGetBootstrapExport(), and whose functions it calls with an undefined
// receiver. events/install.ts loads it.
//
// C++ passes only what it vouches for, but a function still checks its
// arguments, so that a bug fails loudly.

import type { CommonHelpers } from '../webstreams/common';
import type { AbortInternalsExports } from './abort-internals';
import type { AbortSignalExports } from './abort-signal';

const { ObjectFreeze, TypeError: TypeErrorCtor } = primordials;

const { kNullProtoObject } = require('webstreams/common') as CommonHelpers;
const { signalInternals } =
  require('abort/abort-internals') as AbortInternalsExports;
const { cppInternals } = require('abort/abort-signal') as AbortSignalExports;
const { isSignal, getFlag, NEVER_ABORTS } = signalInternals;

function requireSignal(value: unknown, name: string): object {
  if (!isSignal(value)) {
    throw new TypeErrorCtor(`${name}() expects an AbortSignal`);
  }
  return value as object;
}

const cppExports = ObjectFreeze({
  __proto__: kNullProtoObject,

  // AbortSignal.prototype as the bootstrap built it, from which V8's
  // deserializer makes a signal without running JavaScript. A data property,
  // so that reading it runs none either.
  signalPrototype: cppInternals.signalPrototype,

  // A signal with `flag`, AbortSignal::Flag's value, that has not aborted.
  createSignal(flag: unknown): object {
    if (flag !== 0 && flag !== 1 && flag !== 2) {
      throw new TypeErrorCtor('createSignal() expects an AbortSignal flag');
    }
    return cppInternals.createSignal(flag);
  },

  // Aborts `signal` with `reason`, even undefined, or with a new AbortError
  // when there is no second argument. Does nothing if the signal has aborted.
  triggerAbort(signal: unknown, reason?: unknown): void {
    const target = requireSignal(signal, 'triggerAbort');
    if (getFlag(target) === NEVER_ABORTS) {
      throw new TypeErrorCtor('triggerAbort() expects a signal that can abort');
    }
    cppInternals.signalAbort(
      target,
      reason,
      arguments.length > 1,
      cppExports.triggerAbort
    );
  },

  // The getters of the own `reason` and `aborted` accessors that
  // createSignal() gives a signal without
  // workers_api_getters_setters_on_prototype, with which C++ gives them to a
  // signal it makes without running JavaScript. Data properties, as
  // signalPrototype is.
  reasonGetter: cppInternals.getInstanceReason,
  abortedGetter: cppInternals.getInstanceAborted,
});

module.exports = cppExports;
