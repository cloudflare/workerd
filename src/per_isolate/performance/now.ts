// performance.now() and performance.timeOrigin (High Resolution Time), as a
// TypeScript facade over the native Performance object. The clock stays native:
// nativeOps('performance').performanceNow() reads the IoContext's Spectre-safe
// time, which is exactly what Date.now() returns, and keeps the perf-event
// accounting. See AGENTS.md in this directory for the contract and the
// divergences.

import type { RuntimeClassHelpers } from '../runtime-class';

const { ObjectDefineProperties, ObjectGetOwnPropertyDescriptor, uncurryThis } =
  primordials;

const { setNameAndLength } = require('runtime-class') as RuntimeClassHelpers;

// Both natives take the Performance as a signature-checked `this` (see "THE C++
// CONTRACT" in AGENTS.md).
const performanceOps = nativeOps('performance');
const performanceNow = uncurryThis(performanceOps.performanceNow);
const requirePerformance = uncurryThis(performanceOps.requirePerformance);

// Object-literal methods and accessors are, like JSG members, neither
// constructors nor carriers of a `prototype` property, and their length is 0,
// as JSG's is.
const members = {
  now(this: unknown): number {
    return performanceNow(this);
  },
  get timeOrigin(): number {
    requirePerformance(this);
    // Always 0, which makes now() equivalent to Date.now(); see
    // Performance::getTimeOrigin() in src/workerd/api/performance.h.
    return 0;
  },
};

const getTimeOrigin = (
  ObjectGetOwnPropertyDescriptor(members, 'timeOrigin') as PropertyDescriptor
).get as () => number;

// Defines `now` and `timeOrigin` on Performance.prototype as JSG defines a
// method and a readonly prototype property: every attribute true, and no
// setter. Defining them on the prototype reaches every route to a Performance:
// globalThis.performance, node:perf_hooks, and the class. The getter is
// anonymous, as a JSG getter is unless spec_compliant_property_attributes
// names it, which nameGetterIfFlagged() does in the post-snapshot phase.
function install(proto: object): void {
  setNameAndLength(getTimeOrigin, '', 0);
  ObjectDefineProperties(proto, {
    __proto__: null,
    now: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: members.now,
    },
    timeOrigin: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      get: getTimeOrigin,
      set: undefined,
    },
  });
}

// Names the timeOrigin getter "get timeOrigin" under
// spec_compliant_property_attributes, as JSG names its getters there. It reads
// the flags, so it may run only in the post-snapshot phase (main-post.ts).
function nameGetterIfFlagged(): void {
  if (
    nativeOps('bootstrap').getCompatFlags()[
      'spec_compliant_property_attributes'
    ] === true
  ) {
    setNameAndLength(getTimeOrigin, 'get timeOrigin', 0);
  }
}

export type PerformanceNowExports = {
  install: typeof install;
  nameGetterIfFlagged: typeof nameGetterIfFlagged;
};

module.exports = {
  install,
  nameGetterIfFlagged,
} satisfies PerformanceNowExports;
